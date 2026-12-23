#pragma once

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "dbexplorer/database/prepared_statement.hpp"
#include "dbexplorer/database/result_set.hpp"
#include "dbexplorer/database/row_cursor.hpp"
#include "dbexplorer/database/script_scanner.hpp"
#include "dbexplorer/database/sql_value.hpp"

namespace dbexplorer::database {

// Optional instrumentation seam for the render boundary.
//
// The UI must not reach the database while it draws a frame, and a metadata-cache
// counter cannot prove that: a direct, uncached call would be invisible to it.
// An observer attached to a connection is told about every statement that
// connection is asked to run or compile, so a caller can assert that a frame
// issued none. The core decides nothing from it; it only reports.
//
// The observer must outlive the database it is attached to and must not query the
// same connection from inside `on_statement`.
class StatementActivityObserver {
 public:
  StatementActivityObserver() = default;
  virtual ~StatementActivityObserver();
  StatementActivityObserver(const StatementActivityObserver&) = delete;
  StatementActivityObserver& operator=(const StatementActivityObserver&) = delete;

  // `operation` names the entry point that was reached (`scan`, `prepare`, `run`,
  // `open_script`, `in_transaction`) and `sql` the statement text involved.
  virtual void on_statement(const std::string& operation, const std::string& sql) = 0;
};

// Backend independent database interface.
//
// Everything above this layer (services, UI) talks only to `Database`, so a
// PostgreSQL or MySQL backend can be added later by implementing the same
// interface. SQLite specifics (PRAGMA statements, handle access) live behind
// `SqliteDatabase` and are reached through plain SQL strings from services.
class Database {
 public:
  Database() = default;
  virtual ~Database();

  Database(const Database&) = delete;
  Database& operator=(const Database&) = delete;
  Database(Database&&) noexcept;
  Database& operator=(Database&&) noexcept;

  // Opens (or replaces the current) database file. A missing file is created
  // unless `read_only` is set, in which case SQLite reports an error.
  virtual void open(const std::filesystem::path& path, bool read_only = false) = 0;

  // Closes the connection if one is open. Safe to call repeatedly.
  virtual void close() = 0;

  [[nodiscard]] bool is_open() const noexcept { return is_open_; }
  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  // Runs one statement with positional bound parameters and returns its
  // result set. Statements that only modify data yield an empty ResultSet.
  // Throws DatabaseError on failure.
  virtual ResultSet execute(const std::string& sql,
                            const std::vector<SqlValue>& params = {}) = 0;

  // Prepares one statement for repeated runs with different parameters. The
  // single-statement rules of `execute` apply here as well.
  [[nodiscard]] virtual std::unique_ptr<PreparedStatement> prepare(const std::string& sql) = 0;

  // Starts a lazy scan of one statement. The returned cursor holds the prepared
  // statement until it is destroyed, so it must outlive the loop that uses it.
  [[nodiscard]] virtual std::unique_ptr<RowCursor> scan(
      const std::string& sql, const std::vector<SqlValue>& params = {}) = 0;

  // Starts streaming the statements of a script. Each statement is prepared by
  // the backend parser only when it is asked for, so a script whose later
  // statements depend on earlier ones still works. Throws DatabaseError when no
  // connection is open.
  [[nodiscard]] virtual std::unique_ptr<ScriptScanner> open_script(
      std::string sql) const = 0;

  // Rows affected by the last data-modifying statement.
  [[nodiscard]] long long changes() const noexcept {
    return changes_ != nullptr ? *changes_ : 0;
  }

  // True while the connection has a transaction open. This reflects the real
  // backend state, so a COMMIT that failed and rolled itself back is reported
  // correctly instead of relying on a bookkeeping flag.
  [[nodiscard]] virtual bool in_transaction() const noexcept = 0;

  // Instruments this connection: every statement it runs or compiles is reported
  // to `observer`. Passing null removes the report. Set before the connection is
  // used, and the observer must outlive the database.
  void set_activity_observer(StatementActivityObserver* observer) noexcept {
    activity_observer_ = observer;
  }
  [[nodiscard]] StatementActivityObserver* activity_observer() const noexcept {
    return activity_observer_;
  }

  // Transaction helpers built on top of execute(). Prefer TransactionSession
  // for anything user visible: it also tracks who owns the transaction.
  void begin_transaction();
  void commit_transaction();
  void rollback_transaction();

 protected:
  // Used by implementations to record bookkeeping state.
  void set_open(bool open);
  void set_path(std::filesystem::path path);
  void set_changes(long long changes);

  // Reports statements to an attached observer. Not owned.
  void record_activity(const char* operation, const std::string& sql) const {
    if (activity_observer_ != nullptr) activity_observer_->on_statement(operation, sql);
  }

  bool is_open_ = false;
  std::filesystem::path path_;
  StatementActivityObserver* activity_observer_ = nullptr;
  // Bookkeeping: it changes while statements run, including through a const
  // `scan()`, so it is mutable.
  //
  // It is shared rather than held by value because a cursor records the count
  // when it finishes, and a cursor may outlive the database that produced it:
  // a plain member would mean a callback into a destroyed object. The shared
  // cell outlives both, so the write is always to live memory.
  mutable std::shared_ptr<long long> changes_ = std::make_shared<long long>(0);
};

// Factory for the SQLite backend; returns a concrete `Database`.
[[nodiscard]] std::unique_ptr<Database> make_sqlite_database();

}  // namespace dbexplorer::database
