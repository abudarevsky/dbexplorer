#include "dbexplorer/database/sqlite_database.hpp"

#include <sqlite3.h>

#include <functional>
#include <utility>

#include "dbexplorer/database/database_error.hpp"
#include "dbexplorer/database/result_set.hpp"
#include "dbexplorer/database/row_cursor.hpp"
#include "dbexplorer/database/sql_value.hpp"

namespace dbexplorer::database {

namespace {

// RAII wrapper around a prepared statement: finalises on every exit path.
class Statement {
 public:
  Statement() = default;
  explicit Statement(sqlite3_stmt* stmt) : stmt_(stmt) {}
  Statement(const Statement&) = delete;
  Statement& operator=(const Statement&) = delete;
  Statement(Statement&& other) noexcept : stmt_(std::exchange(other.stmt_, nullptr)) {}
  Statement& operator=(Statement&& other) noexcept {
    if (this != &other) {
      reset();
      stmt_ = std::exchange(other.stmt_, nullptr);
    }
    return *this;
  }
  ~Statement() { reset(); }

  [[nodiscard]] sqlite3_stmt* get() const noexcept { return stmt_; }

  void reset() noexcept {
    if (stmt_ != nullptr) {
      sqlite3_finalize(stmt_);
      stmt_ = nullptr;
    }
  }

 private:
  sqlite3_stmt* stmt_ = nullptr;
};

// True when nothing but whitespace remains, so a trailing `;` (or a trailing
// comment) does not look like a second statement.
bool only_whitespace(std::string_view text) noexcept {
  for (const char c : text) {
    if (c != ' ' && c != '\t' && c != '\n' && c != '\r' && c != '\f' && c != '\v') {
      return false;
    }
  }
  return true;
}

// Skips leading whitespace and `--` / `/* */` comments, then reports what is
// left. Used to decide whether unconsumed SQL follows the statement.
std::string_view strip_leading_sql_comments(std::string_view text) noexcept {
  std::size_t i = 0;
  while (i < text.size()) {
    const char c = text[i];
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
      ++i;
    } else if (c == '-' && i + 1 < text.size() && text[i + 1] == '-') {
      while (i < text.size() && text[i] != '\n') ++i;
    } else if (c == '/' && i + 1 < text.size() && text[i + 1] == '*') {
      i += 2;
      while (i + 1 < text.size() && !(text[i] == '*' && text[i + 1] == '/')) ++i;
      i = (i + 1 < text.size()) ? i + 2 : text.size();
    } else {
      break;
    }
  }
  return text.substr(i);
}

// A statement is empty when it holds nothing but whitespace and comments; the
// single-statement API treats that as a validation error rather than a no-op.
bool is_blank_statement(const std::string& sql) {
  return strip_leading_sql_comments(sql).empty();
}

[[noreturn]] void throw_sql_error(sqlite3* handle, const std::string& sql, int error_code);

// Binds one SqlValue, reporting the bind result instead of ignoring it.
void bind_value(sqlite3_stmt* stmt, int index, const SqlValue& value) {
  int rc = SQLITE_OK;
  switch (value.type()) {
    case SqlType::Null:
      rc = sqlite3_bind_null(stmt, index);
      break;
    case SqlType::Integer:
      rc = sqlite3_bind_int64(stmt, index, std::get<std::int64_t>(value.storage()));
      break;
    case SqlType::Real:
      rc = sqlite3_bind_double(stmt, index, std::get<double>(value.storage()));
      break;
    case SqlType::Text: {
      const auto& text = std::get<std::string>(value.storage());
      rc = sqlite3_bind_text(stmt, index, text.data(), static_cast<int>(text.size()),
                             SQLITE_TRANSIENT);
      break;
    }
    case SqlType::Blob: {
      const auto& blob = std::get<std::vector<std::uint8_t>>(value.storage());
      // SQLite maps a NULL payload pointer to SQL NULL, so an empty BLOB needs
      // a real (zero length) pointer to stay a BLOB.
      static const std::uint8_t kEmptyByte = 0;
      const std::uint8_t* payload =
          blob.empty() ? &kEmptyByte : blob.data();
      rc = sqlite3_bind_blob(stmt, index, payload, static_cast<int>(blob.size()),
                             SQLITE_TRANSIENT);
      break;
    }
  }
  if (rc != SQLITE_OK) {
    const char* message = sqlite3_errmsg(sqlite3_db_handle(stmt));
    throw DatabaseError(std::string{"Cannot bind parameter "} + std::to_string(index) +
                            ": " + (message != nullptr ? message : "bind failed"),
                        rc);
  }
}

SqlValue column_value(sqlite3_stmt* stmt, int index) {
  switch (sqlite3_column_type(stmt, index)) {
    case SQLITE_INTEGER:
      return SqlValue{sqlite3_column_int64(stmt, index)};
    case SQLITE_FLOAT:
      return SqlValue{sqlite3_column_double(stmt, index)};
    case SQLITE_BLOB: {
      const auto* data = static_cast<const std::uint8_t*>(sqlite3_column_blob(stmt, index));
      const int size = sqlite3_column_bytes(stmt, index);
      std::vector<std::uint8_t> blob;
      if (data != nullptr && size > 0) {
        blob.assign(data, data + size);
      }
      // An empty BLOB stays a BLOB: the storage class is what distinguishes it
      // from NULL and from empty text.
      return SqlValue{std::move(blob)};
    }
    case SQLITE_TEXT: {
      // The explicit length keeps embedded NUL bytes and non-ASCII text intact.
      const int size = sqlite3_column_bytes(stmt, index);
      const unsigned char* text = sqlite3_column_text(stmt, index);
      if (text == nullptr || size <= 0) return SqlValue{std::string{}};
      return SqlValue{std::string{reinterpret_cast<const char*>(text),
                                  static_cast<std::size_t>(size)}};
    }
    case SQLITE_NULL:
    default:
      return SqlValue{};
  }
}

[[noreturn]] void throw_sql_error(sqlite3* handle, const std::string& sql, int error_code) {
  const char* message = sqlite3_errmsg(handle);
  std::string text = (message != nullptr) ? message : "unknown SQLite error";
  std::string prefix = "SQL " + sql.substr(0, 60);
  if (sql.size() > 60) prefix += "...";
  throw DatabaseError(prefix + ": " + text, error_code);
}

}  // namespace

void SqliteDatabase::HandleDeleter::operator()(sqlite3* handle) const noexcept {
  if (handle != nullptr) sqlite3_close_v2(handle);
}

SqliteDatabase::SqliteDatabase() = default;

SqliteDatabase::~SqliteDatabase() {
  // The unique_ptr deleter is the single owner that closes the handle.
  close();
}

SqliteDatabase::SqliteDatabase(SqliteDatabase&& other) noexcept
    : Database(std::move(other)), handle_(std::exchange(other.handle_, nullptr)) {
  // The moved-from object must not try to close the transferred handle.
  set_open(other.is_open());
  other.set_open(false);
  other.path_.clear();
}

SqliteDatabase& SqliteDatabase::operator=(SqliteDatabase&& other) noexcept {
  if (this != &other) {
    close();
    handle_ = std::exchange(other.handle_, nullptr);
    Database::operator=(std::move(other));
    other.set_open(false);
    other.path_.clear();
  }
  return *this;
}

void SqliteDatabase::open(const std::filesystem::path& path, bool read_only) {
  close();

  sqlite3* handle = nullptr;
  // Literal filesystem path plus explicit open flags. Building a `file:` URI
  // would need every reserved character (#, ?, %, spaces) escaped, and getting
  // that wrong silently opens a different database.
  const int flags = read_only ? SQLITE_OPEN_READONLY
                              : (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
  const std::string target = path.string();
  const int rc = sqlite3_open_v2(target.c_str(), &handle, flags, nullptr);
  if (rc != SQLITE_OK) {
    const std::string message =
        handle != nullptr ? sqlite3_errmsg(handle) : "cannot open database";
    if (handle != nullptr) sqlite3_close_v2(handle);
    throw DatabaseError("Failed to open " + target + ": " + message, rc);
  }
  handle_ = std::unique_ptr<sqlite3, HandleDeleter>(handle);
  // SQLite only returns extended result codes (SQLITE_CONSTRAINT_UNIQUE,
  // SQLITE_BUSY_SNAPSHOT, ...) when they are explicitly enabled; without this
  // every constraint failure collapses to SQLITE_CONSTRAINT.
  sqlite3_extended_result_codes(handle, 1);
  set_path(path);
  set_open(true);

  // Reasonable defaults for a browsing tool. A PRAGMA that cannot run means the
  // connection is not usable, so it is reported and the handle is released.
  try {
    execute("PRAGMA foreign_keys = ON");
    execute("PRAGMA busy_timeout = 3000");
  } catch (...) {
    close();
    throw;
  }
}

void SqliteDatabase::close() {
  // Releasing the handle is the only close path; repeated calls are no-ops.
  handle_.reset();
  set_open(false);
  changes_ = 0;
}

namespace {

// Cursor implementation: owns the prepared statement and steps it lazily.
class ScanCursor final : public RowCursor {
 public:
  ScanCursor(sqlite3* handle, sqlite3_stmt* stmt, std::vector<ColumnMeta> columns)
      : handle_(handle), stmt_(stmt) {
    // Assigned in the body: the column list belongs to the cursor base class.
    columns_ = std::move(columns);
  }

  bool next(std::vector<SqlValue>& row) override {
    if (done_) return false;
    while (true) {
      const int rc = sqlite3_step(stmt_.get());
      if (rc == SQLITE_ROW) {
        const int count = sqlite3_column_count(stmt_.get());
        row.clear();
        row.reserve(static_cast<std::size_t>(count));
        for (int i = 0; i < count; ++i) row.push_back(column_value(stmt_.get(), i));
        return true;
      }
      if (rc == SQLITE_DONE) {
        done_ = true;
        if (on_finish_) on_finish_();
        return false;
      }
      done_ = true;
      if (on_finish_) on_finish_();
      throw_sql_error(handle_, sql_, rc);
    }
  }

  std::string sql_;
  // Called once the statement is finished, so a caller that uses `scan()`
  // directly still gets a correct change count.
  std::function<void()> on_finish_;

 private:
  sqlite3* handle_;
  Statement stmt_;
  bool done_ = false;
};

}  // namespace

namespace {
// Defined below with the other statement helpers.
std::string leading_keyword(std::string_view sql);
}  // namespace

std::unique_ptr<RowCursor> SqliteDatabase::scan(const std::string& sql,
                                                const std::vector<SqlValue>& params) {
  if (handle_ == nullptr || !is_open_) {
    throw DatabaseError("Database is not open", SQLITE_MISUSE);
  }
  if (is_blank_statement(sql)) {
    throw DatabaseError("No SQL statement to execute (empty or comment only)",
                        SQLITE_MISUSE);
  }

  const char* tail = nullptr;
  sqlite3_stmt* raw_stmt = nullptr;
  const int prepare_rc =
      sqlite3_prepare_v2(handle_.get(), sql.c_str(), static_cast<int>(sql.size()), &raw_stmt,
                         &tail);
  if (prepare_rc != SQLITE_OK) {
    if (raw_stmt != nullptr) sqlite3_finalize(raw_stmt);
    throw_sql_error(handle_.get(), sql, prepare_rc);
  }

  // The API executes exactly one statement: anything executable left over is
  // rejected instead of dropped, a trailing `;` or comment is fine.
  std::string_view remaining{tail != nullptr ? tail : ""};
  while (true) {
    remaining = strip_leading_sql_comments(remaining);
    if (!remaining.empty() && remaining.front() == ';') {
      remaining = remaining.substr(1);
      continue;
    }
    break;
  }
  if (!only_whitespace(remaining)) {
    throw DatabaseError("This API executes one statement at a time; more SQL follows the "
                        "statement",
                        SQLITE_MISUSE);
  }

  const int expected = sqlite3_bind_parameter_count(raw_stmt);
  if (static_cast<int>(params.size()) != expected) {
    sqlite3_finalize(raw_stmt);
    throw DatabaseError("The statement takes " + std::to_string(expected) +
                            " parameter(s) but " + std::to_string(params.size()) +
                            " were supplied",
                        SQLITE_MISMATCH);
  }
  for (std::size_t i = 0; i < params.size(); ++i) {
    // Binds happen before the cursor exists, so a failure finalises here.
    try {
      bind_value(raw_stmt, static_cast<int>(i) + 1, params[i]);
    } catch (...) {
      sqlite3_finalize(raw_stmt);
      throw;
    }
  }

  std::vector<ColumnMeta> columns;
  const int column_count = sqlite3_column_count(raw_stmt);
  columns.reserve(static_cast<std::size_t>(column_count));
  for (int i = 0; i < column_count; ++i) {
    const char* name = sqlite3_column_name(raw_stmt, i);
    // sqlite3_column_decltype is the name that exists in every supported
    // SQLite release (newer versions alias it to sqlite3_column_declared_type).
    const char* type = sqlite3_column_decltype(raw_stmt, i);
    columns.push_back(ColumnMeta{
        .name = name != nullptr ? name : "",
        .declared_type = type != nullptr ? type : "",
    });
  }

  auto cursor = std::make_unique<ScanCursor>(handle_.get(), raw_stmt, std::move(columns));
  // Recording the change count when the statement finishes keeps `changes()`
  // correct for callers that stream instead of using `execute()`.
  // `sqlite3_changes` only describes INSERT/UPDATE/DELETE/REPLACE; for anything
  // else it still holds the previous statement's count, which would be reported
  // as if this statement had modified rows. Everything else records zero.
  cursor->on_finish_ = [this, sql] {
    const std::string keyword = leading_keyword(sql);
    const bool modifies = keyword == "INSERT" || keyword == "UPDATE" ||
                          keyword == "DELETE" || keyword == "REPLACE";
    set_changes(modifies ? sqlite3_changes(handle_.get()) : 0);
  };
  cursor->sql_ = sql;
  return cursor;
}

namespace {

// The leading keyword of a statement, with comments skipped. Used to decide
// whether SQLite's change counter says anything about this statement at all.
std::string leading_keyword(std::string_view sql) {
  sql = strip_leading_sql_comments(sql);
  const auto end = sql.find_first_of(" \t\r\n(");
  std::string keyword{sql.substr(0, end)};
  for (char& c : keyword) {
    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  }
  return keyword;
}

}  // namespace

ResultSet SqliteDatabase::execute(const std::string& sql,
                                 const std::vector<SqlValue>& params) {
  auto cursor = scan(sql, params);
  std::vector<ColumnMeta> columns = cursor->columns();
  std::vector<std::vector<SqlValue>> rows;
  std::vector<SqlValue> row;
  while (cursor->next(row)) rows.push_back(row);
  // The cursor records the change count as it finishes; execute() only collects
  // the rows, so both paths report the same number.
  return ResultSet{std::move(columns), std::move(rows)};
}

class ScriptCursor final : public ScriptScanner {
 public:
  ScriptCursor(sqlite3* handle, std::string sql)
      : handle_(handle), text_(std::move(sql)) {}

  bool next(std::string& statement) override {
    if (error_.empty() && trailing_.empty()) advance();
    if (!pending_valid_) return false;
    statement = std::move(pending_);
    pending_valid_ = false;
    return true;
  }

 private:
  // Asks SQLite where the next statement ends. Preparing here (rather than
  // splitting the whole script up front) means a statement is only compiled
  // once everything before it has run.
  void advance() {
    const char* cursor = text_.data() + position_;
    const char* const end = text_.data() + text_.size();
    while (cursor < end) {
      sqlite3_stmt* raw_stmt = nullptr;
      const char* tail = nullptr;
      const int rc =
          sqlite3_prepare_v2(handle_, cursor, static_cast<int>(end - cursor), &raw_stmt, &tail);
      if (rc == SQLITE_OK && raw_stmt == nullptr) {
        // Only whitespace or comments are left: the script is exhausted.
        position_ = static_cast<std::size_t>(cursor - text_.data());
        return;
      }
      if (rc != SQLITE_OK) {
        if (raw_stmt != nullptr) sqlite3_finalize(raw_stmt);
        trailing_.assign(cursor, static_cast<std::size_t>(end - cursor));
        error_ = "Cannot parse the rest of the script: " + std::string{sqlite3_errmsg(handle_)};
        return;
      }
      pending_.assign(cursor, static_cast<std::size_t>(tail - cursor));
      pending_valid_ = true;
      position_ = static_cast<std::size_t>(tail - text_.data());
      sqlite3_finalize(raw_stmt);
      return;
    }
  }

  sqlite3* handle_;
  std::string text_;
  std::size_t position_ = 0;
  std::string pending_;
  bool pending_valid_ = false;
};

std::unique_ptr<ScriptScanner> SqliteDatabase::open_script(std::string sql) const {
  if (handle_ == nullptr || !is_open_) {
    throw DatabaseError("Database is not open", SQLITE_MISUSE);
  }
  return std::make_unique<ScriptCursor>(handle_.get(), std::move(sql));
}

bool SqliteDatabase::in_transaction() const noexcept {
  if (handle_ == nullptr || !is_open_) return false;
  // autocommit is off exactly while a transaction is open.
  return sqlite3_get_autocommit(handle_.get()) == 0;
}

std::unique_ptr<Database> make_sqlite_database() {
  return std::make_unique<SqliteDatabase>();
}

}  // namespace dbexplorer::database
