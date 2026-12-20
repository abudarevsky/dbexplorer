#include "dbexplorer/database/sqlite_database.hpp"

#include <sqlite3.h>

#include <utility>

#include "dbexplorer/database/database_error.hpp"
#include "dbexplorer/database/result_set.hpp"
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

// Binds one SqlValue to a SQLite parameter slot.
void bind_value(sqlite3_stmt* stmt, int index, const SqlValue& value) {
  switch (value.type()) {
    case SqlType::Null:
      sqlite3_bind_null(stmt, index);
      break;
    case SqlType::Integer:
      sqlite3_bind_int64(stmt, index, std::get<std::int64_t>(value.storage()));
      break;
    case SqlType::Real:
      sqlite3_bind_double(stmt, index, std::get<double>(value.storage()));
      break;
    case SqlType::Text: {
      const auto& text = std::get<std::string>(value.storage());
      sqlite3_bind_text(stmt, index, text.data(), static_cast<int>(text.size()),
                        SQLITE_TRANSIENT);
      break;
    }
    case SqlType::Blob: {
      const auto& blob = std::get<std::vector<std::uint8_t>>(value.storage());
      sqlite3_bind_blob(stmt, index, blob.data(), static_cast<int>(blob.size()),
                        SQLITE_TRANSIENT);
      break;
    }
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
      return SqlValue{std::move(blob)};
    }
    case SQLITE_TEXT: {
      const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, index));
      return SqlValue{std::string{text != nullptr ? text : ""}};
    }
    case SQLITE_NULL:
    default:
      return SqlValue{};
  }
}

[[noreturn]] void throw_sql_error(sqlite3* handle, const std::string& sql,
                                  int error_code) {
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
  int flags =
      SQLITE_OPEN_URI | (read_only ? SQLITE_OPEN_READONLY
                                   : SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
  // The URI form carries the "?mode=ro" option used for read-only opens.
  const std::string target =
      read_only ? "file:" + path.string() + "?mode=ro" : path.string();
  const int rc = sqlite3_open_v2(target.c_str(), &handle, flags, nullptr);
  if (rc != SQLITE_OK) {
    const std::string message =
        handle != nullptr ? sqlite3_errmsg(handle) : "cannot open database";
    if (handle != nullptr) sqlite3_close_v2(handle);
    throw DatabaseError("Failed to open " + path.string() + ": " + message, rc);
  }
  handle_ = std::unique_ptr<sqlite3, HandleDeleter>(handle);
  set_path(path);
  set_open(true);

  // Reasonable defaults for a browsing tool.
  execute("PRAGMA foreign_keys = ON");
  execute("PRAGMA busy_timeout = 3000");
}

void SqliteDatabase::close() {
  if (!is_open_) return;
  if (handle_ != nullptr) {
    // Failures on close are not actionable for a viewer application.
    sqlite3_close_v2(handle_.get());
    handle_.reset();
  }
  set_open(false);
  changes_ = 0;
}

ResultSet SqliteDatabase::execute(const std::string& sql,
                                 const std::vector<SqlValue>& params) {
  if (handle_ == nullptr || !is_open_) {
    throw DatabaseError("Database is not open");
  }

  sqlite3_stmt* raw_stmt = nullptr;
  const int prepare_rc = sqlite3_prepare_v2(handle_.get(), sql.c_str(),
                                            static_cast<int>(sql.size()),
                                            &raw_stmt, nullptr);
  if (prepare_rc != SQLITE_OK) {
    if (raw_stmt != nullptr) sqlite3_finalize(raw_stmt);
    throw_sql_error(handle_.get(), sql, prepare_rc);
  }
  // Ownership of the prepared statement moves into the RAII wrapper.
  const Statement stmt{raw_stmt};

  for (std::size_t i = 0; i < params.size(); ++i) {
    bind_value(stmt.get(), static_cast<int>(i) + 1, params[i]);
  }

  const int column_count = sqlite3_column_count(stmt.get());
  std::vector<ColumnMeta> columns;
  columns.reserve(static_cast<std::size_t>(column_count));
  for (int i = 0; i < column_count; ++i) {
    const char* name = sqlite3_column_name(stmt.get(), i);
    // sqlite3_column_decltype is the name that exists in every supported
    // SQLite release (newer versions alias it to sqlite3_column_declared_type).
    const char* type = sqlite3_column_decltype(stmt.get(), i);
    columns.push_back(ColumnMeta{
        .name = name != nullptr ? name : "",
        .declared_type = type != nullptr ? type : "",
    });
  }

  std::vector<std::vector<SqlValue>> rows;
  while (true) {
    const int rc = sqlite3_step(stmt.get());
    if (rc == SQLITE_ROW) {
      std::vector<SqlValue> row;
      row.reserve(static_cast<std::size_t>(column_count));
      for (int i = 0; i < column_count; ++i) {
        row.push_back(column_value(stmt.get(), i));
      }
      rows.push_back(std::move(row));
      continue;
    }
    if (rc == SQLITE_DONE) break;
    throw_sql_error(handle_.get(), sql, rc);
  }

  set_changes(sqlite3_changes(handle_.get()));
  return ResultSet{std::move(columns), std::move(rows)};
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
