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
  // Result of PRAGMA integrity_check: "ok", the first problem found, or
  // "not checked" when it was not requested.
  std::string integrity;
  // Per table row counts (name plus count), or -1 when the count was not
  // measured. A count of -1 means "not measured", never "zero rows".
  std::vector<std::pair<std::string, long long>> table_rows;
  // What was actually measured, so the panel can say so instead of showing a
  // number that was never taken.
  bool integrity_checked = false;
  bool row_counts_measured = false;
};

// Collects database wide statistics with PRAGMA statements and the system
// tables. Nothing here mutates the database.
class DatabaseService {
 public:
  explicit DatabaseService(database::Database& database) : database_(database) {}

  // What "database information" costs. The cheap part is metadata SQLite
  // already keeps: page counts, object counts, the file size. Exact row counts
  // scan every table and `PRAGMA integrity_check` reads the whole database, so
  // both are things the user asks for rather than a price of opening a panel.
  struct Options {
    bool exact_row_counts = false;
    bool check_integrity = false;
  };

  [[nodiscard]] DatabaseStatistics collect() const { return collect(Options{}); }
  [[nodiscard]] DatabaseStatistics collect(const Options& options) const;

  // Original SQL of any object (table, view, index, trigger); empty when the
  // object is unknown.
  [[nodiscard]] std::string object_definition(const std::string& name) const;

 private:
  database::Database& database_;
};

}  // namespace dbexplorer::services
