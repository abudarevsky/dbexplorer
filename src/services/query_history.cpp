#include "dbexplorer/services/query_history.hpp"

#include <algorithm>
#include <atomic>
#include <ctime>
#include <filesystem>
#include <fstream>

#include <nlohmann/json.hpp>

#include <unistd.h>

#include "dbexplorer/services/sql_statements.hpp"

namespace dbexplorer::services {

namespace {
std::string current_timestamp() {
  const auto now = std::time(nullptr);
  std::tm local{};
  if (localtime_r(&now, &local) == nullptr) return {};
  char buffer[32];
  if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%S", &local) == 0) return {};
  return buffer;
}
}  // namespace

QueryHistory::QueryHistory(std::filesystem::path path) : path_(std::move(path)) {}

std::filesystem::path QueryHistory::default_path() {
  if (const char* home = std::getenv("HOME")) {
    return std::filesystem::path{home} / ".dbexplorer" / "history.json";
  }
  return std::filesystem::path{"history.json"};
}

namespace {

// Writes `text` to `path` through a sibling temporary file, then renames it into
// place. A crash mid-write therefore cannot leave a half-written history behind,
// and a failure leaves the previous file exactly as it was.
bool write_atomically(const std::filesystem::path& path, const std::string& text,
                      std::string& error) {
  static std::atomic<unsigned> counter{0};
  const std::filesystem::path temporary =
      path.string() + ".tmp-" + std::to_string(static_cast<unsigned long>(::getpid())) + "-" +
      std::to_string(counter.fetch_add(1));

  {
    std::ofstream output{temporary, std::ios::binary | std::ios::trunc};
    if (!output.is_open()) {
      error = "Cannot open " + temporary.string() + " for writing";
      return false;
    }
    output << text;
    output.flush();
    if (!output) {
      error = "Cannot write " + temporary.string();
      output.close();
      std::error_code code;
      std::filesystem::remove(temporary, code);
      return false;
    }
    output.close();
    if (!output) {
      error = "Cannot close " + temporary.string();
      std::error_code code;
      std::filesystem::remove(temporary, code);
      return false;
    }
  }

  std::error_code code;
  std::filesystem::rename(temporary, path, code);
  if (code) {
    error = "Cannot replace " + path.string() + ": " + code.message();
    std::filesystem::remove(temporary, code);
    return false;
  }
  return true;
}

}  // namespace

bool QueryHistory::read_entries(std::vector<HistoryEntry>& entries, std::string& error) const {
  entries.clear();
  std::ifstream input(path_);
  if (!input.is_open()) return true;  // no file yet is not a failure

  nlohmann::json document;
  try {
    input >> document;
  } catch (const nlohmann::json::exception& failure) {
    error = std::string{"the history file is not valid JSON: "} + failure.what();
    return false;
  }
  if (!document.is_array()) {
    error = "the history file does not contain a list of statements";
    return false;
  }

  for (const auto& item : document) {
    if (!item.is_object()) continue;
    HistoryEntry entry;
    if (item.contains("sql") && item["sql"].is_string()) entry.sql = item["sql"].get<std::string>();
    if (item.contains("timestamp") && item["timestamp"].is_string()) {
      entry.timestamp = item["timestamp"].get<std::string>();
    }
    if (!entry.sql.empty()) entries.push_back(std::move(entry));
  }
  return true;
}

void QueryHistory::merge(std::vector<HistoryEntry>& other) {
  for (const auto& incoming : other) {
    const auto existing =
        std::find_if(entries_.begin(), entries_.end(),
                     [&](const HistoryEntry& entry) { return entry.sql == incoming.sql; });
    if (existing == entries_.end()) {
      entries_.push_back(incoming);
      continue;
    }
    // The later timestamp wins, so a statement run again in this instance stays
    // the most recent one.
    if (incoming.timestamp > existing->timestamp) {
      // Move the statement to the end so the newest is last; the copy is made
      // before erasing, because erasing invalidates `existing`.
      const HistoryEntry replacement = incoming;
      entries_.erase(existing);
      entries_.push_back(replacement);
    }
  }
  if (entries_.size() > kMaxEntries) {
    entries_.erase(entries_.begin(), entries_.end() - static_cast<std::size_t>(kMaxEntries));
  }
}

void QueryHistory::load() {
  entries_.clear();
  last_error_.clear();

  std::vector<HistoryEntry> entries;
  std::string error;
  if (!read_entries(entries, error)) {
    last_error_ = "Query history: " + error + ". The file was moved aside as " +
                  (path_.string() + ".corrupt") + ".";
    // Keep the unreadable file so the user can recover it by hand instead of
    // destroying it silently.
    std::error_code code;
    std::filesystem::rename(path_, path_.string() + ".corrupt", code);
    if (code) {
      last_error_ = "Query history: " + error + " and the file could not be moved aside.";
    }
    return;
  }
  entries_ = std::move(entries);
  if (entries_.size() > static_cast<std::size_t>(kMaxEntries)) {
    entries_.erase(entries_.begin(), entries_.end() - static_cast<std::size_t>(kMaxEntries));
  }
}

bool QueryHistory::save() {
  last_error_.clear();
  std::error_code code;
  if (!path_.parent_path().empty()) {
    std::filesystem::create_directories(path_.parent_path(), code);
  }

  nlohmann::json document = nlohmann::json::array();
  for (const auto& entry : entries_) {
    document.push_back({{"sql", entry.sql}, {"timestamp", entry.timestamp}});
  }

  if (!write_atomically(path_, document.dump(2) + "\n", last_error_)) {
    last_error_ = "Query history: " + last_error_ + " History is not saved.";
    return false;
  }
  return true;
}

void QueryHistory::merge_from_disk() {
  last_error_.clear();
  std::vector<HistoryEntry> on_disk;
  std::string error;
  if (!read_entries(on_disk, error)) {
    // The file on disk changed since this instance loaded it; do not overwrite it
    // with our own copy, and say so instead.
    last_error_ = "Query history: " + error +
                  " Entries written by another instance were not merged in.";
    return;
  }
  if (on_disk.empty()) return;
  merge(on_disk);
}

void QueryHistory::append(const std::string& sql) {
  const std::string trimmed = trim_whitespace(sql);
  if (trimmed.empty()) return;

  // Pick up anything another instance wrote before overwriting the file.
  merge_from_disk();

  // Collapse repeated statements: the most recent occurrence wins.
  entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                [&](const HistoryEntry& entry) { return entry.sql == trimmed; }),
                 entries_.end());
  entries_.push_back(HistoryEntry{trimmed, current_timestamp()});
  if (entries_.size() > static_cast<std::size_t>(kMaxEntries)) {
    entries_.erase(entries_.begin(), entries_.end() - static_cast<std::size_t>(kMaxEntries));
  }
  save();
}

}  // namespace dbexplorer::services
