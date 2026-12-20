#pragma once

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "dbexplorer/database/result_set.hpp"
#include "dbexplorer/database/row_cursor.hpp"
#include "dbexplorer/database/script_scanner.hpp"
#include "dbexplorer/database/sql_value.hpp"

namespace dbexplorer::database {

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
  [[nodiscard]] long long changes() const noexcept { return changes_; }

  // True while the connection has a transaction open. This reflects the real
  // backend state, so a COMMIT that failed and rolled itself back is reported
  // correctly instead of relying on a bookkeeping flag.
  [[nodiscard]] virtual bool in_transaction() const noexcept = 0;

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

  bool is_open_ = false;
  std::filesystem::path path_;
  // Bookkeeping: it changes while statements run, including through a const
  // `scan()`, so it is mutable.
  mutable long long changes_ = 0;
};

// Factory for the SQLite backend; returns a concrete `Database`.
[[nodiscard]] std::unique_ptr<Database> make_sqlite_database();

}  // namespace dbexplorer::database
