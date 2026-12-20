#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "dbexplorer/database/database.hpp"

namespace dbexplorer::services {

// Snapshot of database level information shown in the "database info" panel.
struct DatabaseStatistics {
  std::uintmax_t file_size_bytes = 0;
  long long page_size = 0;
  long long page_count = 0;
  long long freelist_count = 0;
  long long table_count = 0;
  long long view_count = 0;
  long long index_count = 0;
  long long trigger_count = 0;
  long long foreign_key_count = 0;
  // Result of PRAGMA integrity_check: "ok" or the first problem found.
  std::string integrity;
  // Per table row estimates (name plus approximate row count).
  std::vector<std::pair<std::string, long long>> table_rows;
};

// Collects database wide statistics with PRAGMA statements and the system
// tables. Nothing here mutates the database.
class DatabaseService {
 public:
  explicit DatabaseService(database::Database& database) : database_(database) {}

  [[nodiscard]] DatabaseStatistics collect() const;

  // Original SQL of any object (table, view, index, trigger); empty when the
  // object is unknown.
  [[nodiscard]] std::string object_definition(const std::string& name) const;

 private:
  database::Database& database_;
};

}  // namespace dbexplorer::services
