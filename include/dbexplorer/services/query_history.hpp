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

  // Loads the history file if it exists; a malformed file is ignored.
  void load();
  // Stores the history file, creating parent directories when needed.
  void save() const;

  // Adds a statement (most recent last) and persists it. Duplicate entries and
  // empty statements are skipped, and at most `kMaxEntries` are kept.
  void append(const std::string& sql);

  [[nodiscard]] const std::vector<HistoryEntry>& entries() const noexcept { return entries_; }
  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  static constexpr std::size_t kMaxEntries = 200;

  // Default location used by the application.
  [[nodiscard]] static std::filesystem::path default_path();

 private:
  std::filesystem::path path_;
  std::vector<HistoryEntry> entries_;
};

}  // namespace dbexplorer::services
