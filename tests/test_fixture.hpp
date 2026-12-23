#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <vector>
#include <stdexcept>
#include <fstream>
#include <string>
#include <memory>
#include <unistd.h>
#include <utility>

#include "dbexplorer/database/database.hpp"
#include "dbexplorer/database/database_error.hpp"

namespace dbexplorer_test {

// Unique temporary path helper: the name is unique per process and per run, so
// two test processes can run at the same time without sharing a file.
// Removes what a service leaves beside a file it owns: SQLite sidecars, the
// history lock file and the recovery copies of an unreadable history file. A
// guard that only removed the one path it was given let hundreds of these pile up
// in the temporary directory across runs.
inline void remove_service_sidecars(const std::filesystem::path& path) {
  std::error_code code;
  for (const char* suffix : {"-wal", "-shm", "-journal", ".lock"}) {
    std::filesystem::remove(path.string() + suffix, code);
  }
  for (std::size_t attempt = 1; attempt <= 32; ++attempt) {
    const auto recovered = path.string() + ".corrupt-" + std::to_string(attempt);
    if (!std::filesystem::exists(recovered, code)) break;
    std::filesystem::remove(recovered, code);
  }
}

[[nodiscard]] inline std::filesystem::path unique_temp_path(std::string name) {
  static std::atomic<std::size_t> counter{0};
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  return std::filesystem::temp_directory_path() /
         ("dbexplorer_" + std::to_string(static_cast<std::uint64_t>(::getpid())) + "_" +
          std::to_string(static_cast<std::uint64_t>(stamp % 1000000000)) + "_" +
          std::to_string(counter.fetch_add(1)) + "_" + std::move(name));
}


// Query-history file for a UI test. The app writes query history wherever it is
// pointed; giving every test its own path keeps the suite from writing the user's
// real history file.
[[nodiscard]] inline std::filesystem::path isolated_history_path(
    const std::filesystem::path& database) {
  // Derived from the database file name rather than wrapped in another
  // `unique_temp_path`: the database name is already unique per process and per
  // run, and a predictable name means `TempDatabase` can remove this file (and
  // the lock and recovery copies beside it) when the test ends.
  return database.parent_path() / (database.stem().string() + "_history.json");
}


// Removes a temporary database and everything beside it: the SQLite sidecars and
// the isolated query-history file derived from the database name. `TempDatabase`
// calls this from its destructor for the lifetime it owns; a fixture that must
// also survive an abnormal exit calls the same function from an `atexit` backstop
// instead of duplicating the list of names.
inline void remove_temp_database_files(const std::filesystem::path& database) {
  std::error_code code;
  for (const char* suffix : {"", "-wal", "-shm", "-journal"}) {
    std::filesystem::remove(database.string() + suffix, code);
  }
  const auto history = isolated_history_path(database);
  std::filesystem::remove(history, code);
  remove_service_sidecars(history);
}

// RAII temporary SQLite database.
//
// Every test gets a unique file name (a shared name would let two tests or two
// concurrent runs interfere) and the file plus its sidecars are removed when the
// fixture goes out of scope, even after an exception or a failed REQUIRE.
class TempDatabase {
 public:
  explicit TempDatabase(std::string name) {
    // Unique per process *and* per run: the counter alone would let two test
    // processes started at the same time pick the same file names. The process
    // id plus a slice of the clock covers that, and the name keeps the test
    // identifiable in a failure message.
    path_ = unique_temp_path(std::move(name));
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
  // UI tests point the app at `isolated_history_path(path_)`, which is derived
  // from this file's name and is otherwise never guarded: without this the suite
  // left one history file and one lock file per test in the temporary directory,
  // and a full run left the user's own history untouched but the directory full
  // of debris. The removal list itself is shared with the `atexit` backstops.
  void remove_files() { remove_temp_database_files(path_); }

  std::filesystem::path path_;
  std::unique_ptr<dbexplorer::database::Database> database_;
};

// Removes a file (or directory) when it goes out of scope. It converts implicitly
// to a path, so existing call sites that just pass the path around keep working
// while the file is guaranteed to disappear afterwards.
class FileGuard {
 public:
  explicit FileGuard(std::filesystem::path path) : path_(std::move(path)) {}
  FileGuard(const FileGuard&) = delete;
  FileGuard& operator=(const FileGuard&) = delete;
  FileGuard(FileGuard&& other) noexcept : path_(std::move(other.path_)) {
    other.path_.clear();
  }
  FileGuard& operator=(FileGuard&& other) noexcept {
    if (this != &other) {
      remove_now();
      path_ = std::move(other.path_);
      other.path_.clear();
    }
    return *this;
  }
  ~FileGuard() { remove_now(); }

  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
  operator const std::filesystem::path&() const noexcept { return path_; }

 private:
  void remove_now() const {
    if (path_.empty()) return;
    std::error_code code;
    std::filesystem::remove_all(path_, code);
    // The query history keeps a lock file and recovery copies next to itself.
    remove_service_sidecars(path_);
  }

  std::filesystem::path path_;
};

// RAII temporary file: unique name, removed when it goes out of scope.
class TempFile {
 public:
  explicit TempFile(std::string name) : path_(unique_temp_path(std::move(name))) {}
  TempFile(const TempFile&) = delete;
  TempFile& operator=(const TempFile&) = delete;
  ~TempFile() {
    std::error_code code;
    std::filesystem::remove(path_, code);
  }

  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
  // Writes `text`, creating or truncating the file.
  void write(std::string_view text) const {
    std::ofstream output{path_, std::ios::binary | std::ios::trunc};
    output << text;
  }

 private:
  std::filesystem::path path_;
};

// RAII temporary directory, removed (recursively) when it goes out of scope.
class TempDir {
 public:
  explicit TempDir(std::string name) : path_(unique_temp_path(std::move(name))) {
    std::filesystem::create_directories(path_);
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  ~TempDir() {
    std::error_code code;
    std::filesystem::remove_all(path_, code);
  }

  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
  [[nodiscard]] std::filesystem::path file(std::string name) const { return path_ / name; }

 private:
  std::filesystem::path path_;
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

  [[nodiscard]] std::unique_ptr<dbexplorer::database::PreparedStatement> prepare(
      const std::string& sql) override {
    record(sql);
    return inner_.prepare(sql);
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
