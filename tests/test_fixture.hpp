#pragma once

#include <atomic>
#include <filesystem>
#include <vector>
#include <stdexcept>
#include <string>
#include <memory>
#include <utility>

#include "dbexplorer/database/database.hpp"
#include "dbexplorer/database/database_error.hpp"

namespace dbexplorer_test {

// RAII temporary SQLite database.
//
// Every test gets a unique file name (a shared name would let two tests or two
// concurrent runs interfere) and the file plus its sidecars are removed when the
// fixture goes out of scope, even after an exception or a failed REQUIRE.
class TempDatabase {
 public:
  explicit TempDatabase(std::string name) {
    static std::atomic<std::size_t> counter{0};
    path_ = std::filesystem::temp_directory_path() /
            ("dbexplorer_" + std::to_string(counter.fetch_add(1)) + "_" + std::move(name));
    remove_files();
    database_ = dbexplorer::database::make_sqlite_database();
    database_->open(path_);
  }

  TempDatabase(const TempDatabase&) = delete;
  TempDatabase& operator=(const TempDatabase&) = delete;

  ~TempDatabase() {
    // Closing before removing keeps WAL/journal files reproducible on all
    // platforms; failures here must not mask the test result.
    try {
      database_->close();
    } catch (...) {
    }
    remove_files();
  }

  [[nodiscard]] dbexplorer::database::Database& get() noexcept { return *database_; }
  [[nodiscard]] const dbexplorer::database::Database& get() const noexcept { return *database_; }
  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  // Convenience for setup statements.
  void execute(const std::string& sql) { database_->execute(sql); }

 private:
  void remove_files() {
    std::error_code code;
    for (const char* suffix : {"", "-wal", "-shm", "-journal"}) {
      std::filesystem::remove(path_.string() + suffix, code);
    }
  }

  std::filesystem::path path_;
  std::unique_ptr<dbexplorer::database::Database> database_;
};

// A pass-through connection that records every statement it runs, so a test can
// prove a code path does not query more often than it should.
class CountingDatabase final : public dbexplorer::database::Database {
 public:
  explicit CountingDatabase(dbexplorer::database::Database& inner) : inner_(inner) {
    set_open(true);
    set_path(inner.path());
  }

  void open(const std::filesystem::path& path, bool read_only = false) override {
    inner_.open(path, read_only);
    set_open(true);
    set_path(inner_.path());
  }
  void close() override { inner_.close(); }

  dbexplorer::database::ResultSet execute(
      const std::string& sql,
      const std::vector<dbexplorer::database::SqlValue>& params) override {
    record(sql);
    return inner_.execute(sql, params);
  }

  [[nodiscard]] std::unique_ptr<dbexplorer::database::RowCursor> scan(
      const std::string& sql,
      const std::vector<dbexplorer::database::SqlValue>& params = {}) override {
    record(sql);
    return inner_.scan(sql, params);
  }

  [[nodiscard]] bool in_transaction() const noexcept override { return inner_.in_transaction(); }

  [[nodiscard]] std::unique_ptr<dbexplorer::database::ScriptScanner> open_script(
      std::string sql) const override {
    record(sql);
    return inner_.open_script(std::move(sql));
  }

  [[nodiscard]] int count_matching(const std::string& needle) const {
    int hits = 0;
    for (const auto& sql : statements_) {
      if (sql.find(needle) != std::string::npos) ++hits;
    }
    return hits;
  }
  [[nodiscard]] std::size_t statement_count() const noexcept { return statements_.size(); }
  [[nodiscard]] const std::vector<std::string>& statements() const noexcept { return statements_; }
  void reset() const { statements_.clear(); }

 private:
  void record(const std::string& sql) const { statements_.push_back(sql); }

  dbexplorer::database::Database& inner_;
  mutable std::vector<std::string> statements_;
};

}  // namespace dbexplorer_test
