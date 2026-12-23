#include "dbexplorer/database/sqlite_database.hpp"

#include <sqlite3.h>

#include <limits>
#include <utility>

#include "dbexplorer/database/database_error.hpp"
#include "dbexplorer/database/progress_probe.hpp"
#include "dbexplorer/database/result_set.hpp"
#include "dbexplorer/database/row_cursor.hpp"
#include "dbexplorer/database/sql_value.hpp"

namespace dbexplorer::database {

namespace {

// Progress-handler trampoline for `set_interruption_flag`: the context is the
// installed cancellation flag. SQLite calls this every N virtual machine steps
// while a statement runs, on the thread that steps the statement. Returning
// non-zero is what makes SQLite abort that statement with SQLITE_INTERRUPT.
//
// The optional probe below is the test seam documented in
// `progress_probe.hpp`: null in production, and the only way a test can observe
// that a statement is genuinely stepping. It runs before the flag is read, so a
// cancellation requested from inside the probe interrupts the statement at this
// very progress point instead of one poll later.
int interruption_trampoline(void* context) {
  const auto* flag = static_cast<const std::atomic<bool>*>(context);
  const auto& probe = detail::thread_progress_probe();
  if (probe) probe();
  return (flag != nullptr && flag->load(std::memory_order_relaxed)) ? 1 : 0;
}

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

  // Deliberately no `release()`: handing the raw pointer to code that can still
  // throw (an allocation, a constructor, a string copy) is what leaked a
  // statement. Ownership moves into the next owner instead, and a `Statement`
  // that is never handed anywhere finalises itself.

  void reset() noexcept {
    if (stmt_ != nullptr) {
      sqlite3_finalize(stmt_);
      stmt_ = nullptr;
    }
  }

 private:
  sqlite3_stmt* stmt_ = nullptr;
};

// How many rows one statement modified, decided from the backend rather than
// from the statement's text. Every path that runs a statement -- `execute()`,
// a `scan()` cursor and `RepeatStatement::run()` -- measures through this one
// class, so the three cannot disagree.
//
// `sqlite3_changes()` describes only the most recently completed
// INSERT/UPDATE/DELETE: after a SELECT, a DDL statement, EXPLAIN, PRAGMA or
// transaction control it still holds the *previous* statement's number, so
// copying it reports a write that never happened. Reading the leading keyword of
// the SQL text does not repair that: `; CREATE TABLE u(v)`, a leading comment or
// `WITH ... INSERT` hide the real statement behind the token that was read.
//
// Two backend facts settle it, both read around the statement itself:
//
// - `sqlite3_stmt_readonly()` is SQLite's own answer to "can this statement
//   modify anything". A read-only statement reports zero whatever a counter says,
//   which also keeps another statement's rows out of the count when two scans of
//   one connection are interleaved.
// - `sqlite3_total_changes64()` counts every row this connection's
//   INSERT/UPDATE/DELETE statements wrote, triggers included, and no other kind
//   of statement touches it. Its difference across one statement is therefore
//   that statement's own count: zero for DDL, EXPLAIN, VACUUM, PRAGMA and
//   transaction control, exact for `WITH ... INSERT` and `... RETURNING`.
//
// The measurement belongs to one statement on one thread: `start()` immediately
// before its first step, `finish()` after its last.
class ChangeAttribution {
 public:
  ChangeAttribution() = default;
  ChangeAttribution(const ChangeAttribution&) = delete;
  ChangeAttribution& operator=(const ChangeAttribution&) = delete;

  void start(sqlite3* handle, sqlite3_stmt* statement) noexcept {
    handle_ = handle;
    baseline_ = sqlite3_total_changes64(handle);
    readonly_ = sqlite3_stmt_readonly(statement) != 0;
    started_ = true;
  }

  // The rows the started statement modified. Reading it twice, or reading it
  // without a matching `start()`, reports zero instead of a stale number.
  [[nodiscard]] long long finish() noexcept {
    if (!started_ || handle_ == nullptr) return 0;
    started_ = false;
    if (readonly_) return 0;
    const sqlite3_int64 written = sqlite3_total_changes64(handle_) - baseline_;
    if (written <= 0) return 0;
    constexpr auto kLargest = static_cast<sqlite3_int64>(std::numeric_limits<long long>::max());
    return written > kLargest ? std::numeric_limits<long long>::max()
                              : static_cast<long long>(written);
  }

 private:
  sqlite3* handle_ = nullptr;
  sqlite3_int64 baseline_ = 0;
  bool readonly_ = true;
  bool started_ = false;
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

// SQLite's C API takes lengths as `int`. A size larger than that would narrow
// silently into a negative or truncated length, so it is refused up front instead.
[[nodiscard]] int checked_length(std::size_t size, const char* what) {
  constexpr auto kLargest = static_cast<std::size_t>(std::numeric_limits<int>::max());
  if (size > kLargest) {
    throw DatabaseError(std::string{what} + " is too large for the SQLite interface (" +
                            std::to_string(size) + " bytes)",
                        SQLITE_TOOBIG);
  }
  return static_cast<int>(size);
}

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
      rc = sqlite3_bind_text(stmt, index, text.data(),
                             checked_length(text.size(), "A text value"),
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
      rc = sqlite3_bind_blob(stmt, index, payload,
                             checked_length(blob.size(), "A blob value"),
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

namespace detail {

Connection::Connection(sqlite3* handle) : handle_(handle) {}

Connection::~Connection() { close(); }

void Connection::close() noexcept {
  if (closed_) return;
  closed_ = true;
  // `sqlite3_close_v2` is the close that a statement handed out earlier can
  // survive: while a prepared statement is still unfinalised the connection is
  // marked as a zombie and its memory is released when that statement goes. The
  // statements that are still around refuse to step (see `ScanCursor` and
  // `RepeatStatement`), so what remains of the connection is exactly the
  // finalisation of the statement that kept it alive.
  sqlite3* handle = std::exchange(handle_, nullptr);
  if (handle != nullptr) sqlite3_close_v2(handle);
}

}  // namespace detail

SqliteDatabase::SqliteDatabase() = default;

SqliteDatabase::~SqliteDatabase() {
  // Closing here releases the database's reference. A statement handed out
  // earlier still refers to the connection, which is what keeps it finalisable.
  close();
}

SqliteDatabase::SqliteDatabase(SqliteDatabase&& other) noexcept
    : Database(std::move(other)),
      connection_(std::exchange(other.connection_, nullptr)) {
  // The moved-from object must not try to close the transferred connection.
  set_open(other.is_open());
  other.set_open(false);
  other.path_.clear();
}

SqliteDatabase& SqliteDatabase::operator=(SqliteDatabase&& other) noexcept {
  if (this != &other) {
    close();
    connection_ = std::exchange(other.connection_, nullptr);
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
  // The handle is raw from here, so the transfer into the shared owner is
  // guarded: a failing allocation must not leave an open connection behind.
  std::shared_ptr<detail::Connection> connection;
  try {
    connection = std::make_shared<detail::Connection>(handle);
  } catch (...) {
    sqlite3_close_v2(handle);
    throw;
  }
  connection_ = std::move(connection);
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
  // Closing the connection is the only close path; repeated calls are no-ops.
  // Statements this database already handed out keep the connection alive until
  // they are finalised, and refuse to step from now on.
  if (connection_ != nullptr) {
    connection_->close();
    connection_.reset();
  }
  set_open(false);
  // Not `changes_ = 0`: that literal is a null pointer constant, so it would
  // empty the shared cell instead of resetting the count.
  set_changes(0);
}

namespace {

// Cursor implementation: owns the prepared statement and steps it lazily.
//
// It refers to its connection through a shared owner rather than a raw pointer,
// and to the change count through the shared cell it was created with, so
// destroying it after the database that produced it is a plain destruction: the
// statement is finalised while the connection memory it needs is still there.
class ScanCursor final : public RowCursor {
 public:
  ScanCursor(std::shared_ptr<detail::Connection> connection, Statement statement,
             std::vector<ColumnMeta> columns, std::shared_ptr<long long> changes,
             std::string sql)
      : connection_(std::move(connection)),
        statement_(std::move(statement)),
        changes_(std::move(changes)),
        sql_(std::move(sql)) {
    // Assigned in the body: the column list belongs to the cursor base class.
    columns_ = std::move(columns);
  }

  bool next(std::vector<SqlValue>& row) override {
    // A moved-from cursor holds nothing: it reports no rows rather than stepping
    // an empty statement.
    if (done_ || statement_.get() == nullptr) return false;
    sqlite3* handle = live_handle();
    if (!measured_) {
      // Measured from this statement's own first step, so a cursor that is opened
      // and drained later cannot inherit the count of a write that happened in
      // between.
      measured_ = true;
      attribution_.start(handle, statement_.get());
    }
    while (true) {
      const int rc = sqlite3_step(statement_.get());
      if (rc == SQLITE_ROW) {
        const int count = sqlite3_column_count(statement_.get());
        row.clear();
        row.reserve(static_cast<std::size_t>(count));
        for (int i = 0; i < count; ++i) row.push_back(column_value(statement_.get(), i));
        return true;
      }
      done_ = true;
      // Reached on both SQLITE_DONE and a step error: a statement that failed
      // part way through may still have written rows, and that is what is
      // recorded rather than the count of whatever ran before it.
      record_changes();
      if (rc == SQLITE_DONE) return false;
      throw_sql_error(handle, sql_, rc);
    }
  }

 private:
  // A cursor is readable only while the database that produced it is open. Once
  // it is closed or gone, stepping would touch a released handle, so the refusal
  // is explicit and deterministic: a DatabaseError with SQLITE_MISUSE, and the
  // cursor stays finished. Destroying the cursor is still supported.
  [[nodiscard]] sqlite3* live_handle() {
    if (connection_ != nullptr && connection_->is_open()) return connection_->handle();
    done_ = true;
    throw DatabaseError("This cursor came from a database that is closed or gone; it can "
                        "only be destroyed from here on",
                        SQLITE_MISUSE);
  }

  void record_changes() {
    const long long changed = attribution_.finish();
    if (changes_ != nullptr) *changes_ = changed;
  }

  // Declared first so that the statement is finalised (members are destroyed in
  // reverse declaration order) while the connection it belongs to is still owned.
  std::shared_ptr<detail::Connection> connection_;
  Statement statement_;
  std::shared_ptr<long long> changes_;
  std::string sql_;
  ChangeAttribution attribution_;
  bool done_ = false;
  bool measured_ = false;
};

// A statement that is prepared once and run repeatedly with new parameters.
//
// Ownership and lifetime follow the same rules as `ScanCursor`: the statement
// arrives already owned, the connection is shared, and a run is refused once the
// database is closed or gone.
class RepeatStatement final : public PreparedStatement {
 public:
  RepeatStatement(std::shared_ptr<detail::Connection> connection, Statement statement,
                  std::string sql, int parameter_count, std::shared_ptr<long long> changes,
                  database::StatementActivityObserver* observer)
      : connection_(std::move(connection)),
        statement_(std::move(statement)),
        sql_(std::move(sql)),
        parameter_count_(parameter_count),
        changes_cell_(std::move(changes)),
        observer_(observer) {}

  void run(const std::vector<SqlValue>& values) override {
    // Re-running a prepared statement is database work too: a frame that reached
    // one of these has queried even though no `execute()` was called.
    if (observer_ != nullptr) observer_->on_statement("run", sql_);
    sqlite3* handle = live_handle();
    // Reset and clear before binding: a value from the previous record must not
    // survive into the next one, and a failure of the previous step must not
    // leave the statement half-stepped.
    sqlite3_reset(statement_.get());
    sqlite3_clear_bindings(statement_.get());
    if (values.size() != static_cast<std::size_t>(parameter_count_)) {
      throw DatabaseError("The statement takes " + std::to_string(parameter_count_) +
                              " parameter(s) but " + std::to_string(values.size()) +
                              " were supplied",
                          SQLITE_MISMATCH);
    }
    for (std::size_t i = 0; i < values.size(); ++i) {
      bind_value(statement_.get(), static_cast<int>(i) + 1, values[i]);
    }
    // Measured around this run only. Copying `sqlite3_changes()` here reported
    // the previous statement's rows: a prepared SELECT run after an INSERT
    // announced the INSERT's count as its own.
    attribution_.start(handle, statement_.get());
    int rc = sqlite3_step(statement_.get());
    // A statement that returns rows is stepped until SQLite says it is done.
    while (rc == SQLITE_ROW) rc = sqlite3_step(statement_.get());
    record_changes();
    if (rc != SQLITE_DONE) throw_sql_error(handle, sql_, rc);
  }

 private:
  [[nodiscard]] sqlite3* live_handle() {
    if (connection_ != nullptr && connection_->is_open()) return connection_->handle();
    throw DatabaseError("This statement came from a database that is closed or gone; it "
                        "cannot be run from here on",
                        SQLITE_MISUSE);
  }

  // The count is reported twice on purpose: once as this statement's own result
  // (`PreparedStatement::changes()`) and once into the cell the database reads
  // through `Database::changes()`, so a prepared run and an `execute()` cannot
  // report different numbers for the same statement.
  std::int64_t record_changes() {
    const long long changed = attribution_.finish();
    if (changes_cell_ != nullptr) *changes_cell_ = changed;
    const std::int64_t stored = static_cast<std::int64_t>(changed);
    set_changes(stored);
    return stored;
  }

  // Declared first so the statement is finalised while the connection is owned.
  std::shared_ptr<detail::Connection> connection_;
  Statement statement_;
  std::string sql_;
  int parameter_count_ = 0;
  std::shared_ptr<long long> changes_cell_;
  ChangeAttribution attribution_;
  // Not owned: the connection outlives the statement's runs, and the observer is
  // the caller's instrumentation seam (see `StatementActivityObserver`).
  database::StatementActivityObserver* observer_ = nullptr;
};

// Rejects a statement with executable SQL left over. A trailing `;` or comment
// is fine; a second statement is not, because the caller asked for one.
//
// `tail` is SQLite's "first unused character" pointer and is null when the whole
// text was consumed, so it is taken as a pointer and checked here: building a
// string view from a null pointer would call strlen(nullptr).
void require_single_statement(const char* tail) {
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
    throw DatabaseError("This API works on one statement at a time; more SQL follows the "
                        "statement",
                        SQLITE_MISUSE);
  }
}

}  // namespace

std::unique_ptr<RowCursor> SqliteDatabase::scan(const std::string& sql,
                                                const std::vector<SqlValue>& params) {
  if (connection_ == nullptr || !is_open_) {
    throw DatabaseError("Database is not open", SQLITE_MISUSE);
  }
  if (is_blank_statement(sql)) {
    throw DatabaseError("No SQL statement to execute (empty or comment only)",
                        SQLITE_MISUSE);
  }
  // `execute()` runs through here, so one report covers both entry points.
  record_activity("scan", sql);

  sqlite3* handle = connection_->handle();
  // The length is checked before it reaches SQLite's `int` parameter, and the
  // prepared statement is owned from the moment it exists: every rejection below
  // (trailing SQL, a wrong parameter count, a bind failure, a failed allocation)
  // finalises it exactly once, on the way out.
  const int sql_length = checked_length(sql.size(), "The SQL statement");
  const char* tail = nullptr;
  sqlite3_stmt* raw_stmt = nullptr;
  const int prepare_rc =
      sqlite3_prepare_v2(handle, sql.c_str(), sql_length, &raw_stmt, &tail);
  if (prepare_rc != SQLITE_OK) {
    // SQLite leaves `raw_stmt` null on failure; the owner makes that a detail.
    Statement prepared{raw_stmt};
    throw_sql_error(handle, sql, prepare_rc);
  }
  Statement prepared{raw_stmt};
  sqlite3_stmt* statement = prepared.get();

  require_single_statement(tail);

  const int expected = sqlite3_bind_parameter_count(statement);
  if (params.size() != static_cast<std::size_t>(expected)) {
    throw DatabaseError("The statement takes " + std::to_string(expected) +
                            " parameter(s) but " + std::to_string(params.size()) +
                            " were supplied",
                        SQLITE_MISMATCH);
  }
  for (std::size_t i = 0; i < params.size(); ++i) {
    bind_value(statement, static_cast<int>(i) + 1, params[i]);
  }

  std::vector<ColumnMeta> columns;
  const int column_count = sqlite3_column_count(statement);
  columns.reserve(static_cast<std::size_t>(column_count));
  for (int i = 0; i < column_count; ++i) {
    const char* name = sqlite3_column_name(statement, i);
    // sqlite3_column_decltype is the name that exists in every supported
    // SQLite release (newer versions alias it to sqlite3_column_declared_type).
    const char* type = sqlite3_column_decltype(statement, i);
    columns.push_back(ColumnMeta{
        .name = name != nullptr ? name : "",
        .declared_type = type != nullptr ? type : "",
    });
  }

  // The statement moves into the cursor instead of being released into a raw
  // pointer: the by-value parameter owns it from the moment the argument list is
  // built, so a failing allocation, a throwing constructor or a string copy that
  // runs out of memory finalises the statement on the way out instead of leaking
  // it (and with it the connection, because `sqlite3_close_v2` defers a handle
  // that still has statements).
  //
  // The change count goes to the shared cell the database reads through
  // `changes()`, not to the database: a cursor may outlive it, and the cell
  // cannot.
  return std::make_unique<ScanCursor>(connection_, std::move(prepared), std::move(columns),
                                      changes_, std::string{sql});
}

std::unique_ptr<PreparedStatement> SqliteDatabase::prepare(const std::string& sql) {
  if (connection_ == nullptr || !is_open_) {
    throw DatabaseError("Database is not open", SQLITE_MISUSE);
  }
  if (is_blank_statement(sql)) {
    throw DatabaseError("No SQL statement to prepare (empty or comment only)", SQLITE_MISUSE);
  }

  sqlite3* handle = connection_->handle();
  const int sql_length = checked_length(sql.size(), "The SQL statement");
  const char* tail = nullptr;
  sqlite3_stmt* raw_stmt = nullptr;
  const int prepare_rc =
      sqlite3_prepare_v2(handle, sql.c_str(), sql_length, &raw_stmt, &tail);
  if (prepare_rc != SQLITE_OK) {
    // SQLite leaves `raw_stmt` null on failure; the owner makes that a detail.
    Statement prepared{raw_stmt};
    throw_sql_error(handle, sql, prepare_rc);
  }
  // Owned here rather than finalised by hand on each failure path, so a throw
  // from tail validation cannot leak the statement (and with it the connection,
  // because `sqlite3_close_v2` defers a handle that still has statements).
  Statement prepared{raw_stmt};
  require_single_statement(tail);
  // Read the metadata before handing the statement over: argument evaluation
  // order is unspecified, and once the statement has moved out the owner no
  // longer holds it.
  const int parameter_count = sqlite3_bind_parameter_count(prepared.get());
  // Same transfer as `scan()`: the statement is *moved* into the object that is
  // being constructed, so if the construction throws -- a failing allocation, or
  // the copy of `sql` that the statement keeps -- the parameter that received it
  // is destroyed and finalises it. `prepared.release()` here would have handed a
  // raw pointer to code that can still throw.
  return std::make_unique<RepeatStatement>(connection_, std::move(prepared), sql,
                                           parameter_count, changes_,
                                           activity_observer_);
}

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
  record_activity("open_script", sql);
  if (connection_ == nullptr || !is_open_) {
    throw DatabaseError("Database is not open", SQLITE_MISUSE);
  }
  return std::make_unique<ScriptCursor>(connection_->handle(), std::move(sql));
}

bool SqliteDatabase::in_transaction() const noexcept {
  record_activity("in_transaction", {});
  if (connection_ == nullptr || !connection_->is_open() || !is_open_) return false;
  // autocommit is off exactly while a transaction is open.
  return sqlite3_get_autocommit(connection_->handle()) == 0;
}

void SqliteDatabase::set_interruption_flag(const std::atomic<bool>* flag, int steps) noexcept {
  if (connection_ == nullptr || !connection_->is_open()) return;
  sqlite3_progress_handler(connection_->handle(), steps > 0 ? steps : 256,
                           interruption_trampoline,
                           const_cast<void*>(static_cast<const void*>(flag)));
}

int SqliteDatabase::unfinalised_statement_count() const noexcept {
  if (connection_ == nullptr || !connection_->is_open()) return 0;
  sqlite3* handle = connection_->handle();
  int count = 0;
  // SQLite keeps every unfinalised statement of a connection linked, so this is
  // the backend's own account rather than an estimate.
  for (sqlite3_stmt* stmt = sqlite3_next_stmt(handle, nullptr); stmt != nullptr;
       stmt = sqlite3_next_stmt(handle, stmt)) {
    ++count;
  }
  return count;
}

std::unique_ptr<Database> make_sqlite_database() {
  return std::make_unique<SqliteDatabase>();
}

}  // namespace dbexplorer::database
