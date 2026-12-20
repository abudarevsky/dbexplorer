#pragma once

#include <memory>

#include "dbexplorer/database/database.hpp"

struct sqlite3;
struct sqlite3_stmt;

namespace dbexplorer::database {

// SQLite implementation of the Database interface.
// The connection handle is owned through a unique_ptr with a custom deleter,
// so it is released on every exit path (RAII).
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

  [[nodiscard]] std::unique_ptr<RowCursor> scan(
      const std::string& sql, const std::vector<SqlValue>& params = {}) override;

  [[nodiscard]] std::unique_ptr<ScriptScanner> open_script(std::string sql) const override;

  [[nodiscard]] bool in_transaction() const noexcept override;

 private:
  struct HandleDeleter {
    void operator()(sqlite3* handle) const noexcept;
  };

  std::unique_ptr<sqlite3, HandleDeleter> handle_;
};

}  // namespace dbexplorer::database
