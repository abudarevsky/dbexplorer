#pragma once

#include <atomic>
#include <filesystem>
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

}  // namespace dbexplorer_test
