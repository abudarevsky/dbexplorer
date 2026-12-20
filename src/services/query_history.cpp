#include "dbexplorer/services/query_history.hpp"

#include <algorithm>
#include <ctime>
#include <filesystem>
#include <fstream>

#include <nlohmann/json.hpp>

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

void QueryHistory::load() {
  entries_.clear();
  std::ifstream input(path_);
  if (!input.is_open()) return;

  nlohmann::json document;
  try {
    input >> document;
  } catch (const nlohmann::json::exception&) {
    return;  // a broken history file must not prevent startup
  }
  if (!document.is_array()) return;

  for (const auto& item : document) {
    if (!item.is_object()) continue;
    HistoryEntry entry;
    if (item.contains("sql") && item["sql"].is_string()) entry.sql = item["sql"].get<std::string>();
    if (item.contains("timestamp") && item["timestamp"].is_string()) {
      entry.timestamp = item["timestamp"].get<std::string>();
    }
    if (!entry.sql.empty()) entries_.push_back(std::move(entry));
  }
  if (entries_.size() > kMaxEntries) {
    entries_.erase(entries_.begin(), entries_.end() - kMaxEntries);
  }
}

void QueryHistory::save() const {
  nlohmann::json document = nlohmann::json::array();
  for (const auto& entry : entries_) {
    document.push_back({{"sql", entry.sql}, {"timestamp", entry.timestamp}});
  }

  std::error_code code;
  std::filesystem::create_directories(path_.parent_path(), code);
  std::ofstream output(path_);
  if (!output.is_open()) return;
  output << document.dump(2) << '\n';
}

void QueryHistory::append(const std::string& sql) {
  const std::string trimmed = trim_whitespace(sql);
  if (trimmed.empty()) return;
  // Collapse repeated statements: the most recent occurrence wins.
  entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                [&](const HistoryEntry& entry) { return entry.sql == trimmed; }),
                 entries_.end());
  entries_.push_back(HistoryEntry{trimmed, current_timestamp()});
  if (entries_.size() > kMaxEntries) {
    entries_.erase(entries_.begin(), entries_.end() - kMaxEntries);
  }
  save();
}

}  // namespace dbexplorer::services
