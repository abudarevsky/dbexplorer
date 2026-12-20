#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace dbexplorer::services {

// One entry of the query history, persisted as JSON so it survives restarts.
struct HistoryEntry {
  std::string sql;
  std::string timestamp;  // ISO-8601, local time
};

// Query history stored in a JSON file (default: ~/.dbexplorer/history.json).
class QueryHistory {
 public:
  explicit QueryHistory(std::filesystem::path path);

  // Loads the history file if it exists. A file that cannot be parsed is moved
  // aside to `<path>.corrupt` so the previous contents stay recoverable, and the
  // failure is reported through `last_error()` instead of being swallowed.
  void load();
  // Stores the history file atomically: the new content is written to a
  // sibling temporary file, flushed and closed, then renamed into place, so a
  // crash cannot leave a half-written history behind. Returns false and records
  // `last_error()` when it cannot; a failed save never prevents database use.
  bool save();
  // Before writing, entries already on disk are merged in (newest timestamp
  // wins, duplicates collapse, the list is capped). That is what stops a second
  // instance from silently dropping the first one's statements.
  void merge_from_disk();

  // Adds a statement (most recent last) and persists it. Duplicate entries and
  // empty statements are skipped, and at most `kMaxEntries` are kept.
  void append(const std::string& sql);

  // Text of the most recent load/save problem, empty when everything worked.
  [[nodiscard]] const std::string& last_error() const noexcept { return last_error_; }

  [[nodiscard]] const std::vector<HistoryEntry>& entries() const noexcept { return entries_; }
  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  static constexpr std::size_t kMaxEntries = 200;

  // Default location used by the application.
  [[nodiscard]] static std::filesystem::path default_path();

 private:
  // Reads the file into `entries`, returning false and setting `error` when the
  // file exists but cannot be understood.
  bool read_entries(std::vector<HistoryEntry>& entries, std::string& error) const;
  void merge(std::vector<HistoryEntry>& other);

  std::filesystem::path path_;
  std::vector<HistoryEntry> entries_;
  std::string last_error_;
};

}  // namespace dbexplorer::services
