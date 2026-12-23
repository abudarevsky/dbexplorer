#pragma once

#include <atomic>
#include <memory>

#include "dbexplorer/database/database.hpp"

struct sqlite3;
struct sqlite3_stmt;

namespace dbexplorer::database {

namespace detail {

// One SQLite connection, owned through a shared handle that both the database
// and the statements it handed out can refer to.
//
// Why not a `unique_ptr` owned by the database alone: a cursor or a prepared
// statement keeps a `sqlite3_stmt` alive, and SQLite requires that statement to
// be finalised while the connection still exists (`sqlite3_close_v2` only marks
// the connection as a zombie and frees it once the last statement is gone). A
// raw pointer in the statement therefore made "the database was closed first"
// a use-after-free question. Sharing the connection makes it a lifetime
// question instead:
//
// - the database holds the reference that *runs* statements and is the only one
//   that reports the connection as open;
// - every statement holds a reference that keeps the connection's memory alive
//   until its own statement is finalised;
// - `close()` closes the handle immediately and marks it closed, so a statement
//   that is still around refuses to step instead of touching a closed handle.
class Connection {
 public:
  explicit Connection(sqlite3* handle);
  ~Connection();
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;
  Connection(Connection&&) = delete;
  Connection& operator=(Connection&&) = delete;

  // The handle while the connection is open, null once it is closed.
  [[nodiscard]] sqlite3* handle() const noexcept { return closed_ ? nullptr : handle_; }
  [[nodiscard]] bool is_open() const noexcept { return !closed_; }

  // Closes the handle now. Memory outlives this call while a statement handed
  // out earlier is still unfinalised, which is what makes destroying such a
  // statement after its database safe.
  void close() noexcept;

 private:
  sqlite3* handle_;
  bool closed_ = false;
};

}  // namespace detail

// SQLite implementation of the Database interface.
//
// The connection is owned by a `detail::Connection` shared with every statement
// this database prepares, and that object closes the handle (see its comments).
class SqliteDatabase final : public Database {
 public:
  SqliteDatabase();
  ~SqliteDatabase() override;

  SqliteDatabase(SqliteDatabase&& other) noexcept;
  SqliteDatabase& operator=(SqliteDatabase&& other) noexcept;
  SqliteDatabase(const SqliteDatabase&) = delete;
  SqliteDatabase& operator=(const SqliteDatabase&) = delete;

  void open(const std::filesystem::path& path, bool read_only = false) override;
  void close() override;
  ResultSet execute(const std::string& sql,
                    const std::vector<SqlValue>& params = {}) override;

  [[nodiscard]] std::unique_ptr<PreparedStatement> prepare(const std::string& sql) override;

  [[nodiscard]] std::unique_ptr<RowCursor> scan(
      const std::string& sql, const std::vector<SqlValue>& params = {}) override;

  [[nodiscard]] std::unique_ptr<ScriptScanner> open_script(std::string sql) const override;

  [[nodiscard]] bool in_transaction() const noexcept override;

  // How many prepared statements this connection has not finalised yet, counted
  // through `sqlite3_next_stmt`. SQLite keeps them linked to the connection, so
  // this is the backend's own account of outstanding statements rather than an
  // inference from allocator growth; the boundary tests use it to prove that a
  // failure path left nothing behind. Zero while the connection is closed.
  [[nodiscard]] int unfinalised_statement_count() const noexcept;

  // SQLite-specific interruption seam (T18).
  //
  // Installs a progress handler that SQLite polls every `steps` virtual machine
  // instructions while a statement runs. When the flag turns true the handler
  // returns non-zero and SQLite interrupts the running statement with
  // SQLITE_INTERRUPT. This is how a background operation is cancelled from
  // another thread without that thread ever touching the connection: the
  // handler only ever reads the flag.
  //
  // `flag` must outlive this database object, and only the side requesting the
  // cancellation may write it. A null flag removes the handler. The connection
  // must be used by a single thread (the worker that opened it); the flag is
  // the one piece of state that legitimately crosses threads.
  void set_interruption_flag(const std::atomic<bool>* flag, int steps = 256) noexcept;

 private:
  std::shared_ptr<detail::Connection> connection_;
};

}  // namespace dbexplorer::database
