#pragma once

#include <optional>
#include <string>
#include <vector>

#include "dbexplorer/database/database.hpp"
#include "dbexplorer/database/result_set.hpp"

namespace dbexplorer::services {

enum class SortDirection { Ascending, Descending };

// Parameters for one page of a table's rows.
struct PageRequest {
  std::string table;
  // Zero based page index.
  long long page = 0;
  long long page_size = 100;
  std::optional<std::string> sort_column;
  SortDirection sort_direction = SortDirection::Ascending;
  // Case-insensitive LIKE filter over all columns; empty means "no filter".
  std::string filter;
};

// One page of rows plus the metadata the UI needs to render it.
struct PageResult {
  std::vector<database::ColumnMeta> columns;
  std::vector<std::vector<database::SqlValue>> rows;
  long long total_rows = 0;  // rows matching the filter, not the page size
  long long page = 0;
  long long page_size = 0;

  // Row accessor mirroring ResultSet, used by the grid and the tests.
  [[nodiscard]] const std::vector<database::SqlValue>& row(std::size_t index) const {
    return rows[index];
  }
};

// Executes paginated, sorted and filtered SELECT statements against tables.
// Rows are never loaded in full: every fetch is LIMIT/OFFSET based.
class TableDataService {
 public:
  explicit TableDataService(database::Database& database) : database_(database) {}

  [[nodiscard]] PageResult fetch_page(const PageRequest& request) const;
  // Number of rows matching `filter` (whole table when the filter is empty).
  [[nodiscard]] long long count_rows(const std::string& table,
                                     const std::string& filter) const;

 private:
  database::Database& database_;
};

}  // namespace dbexplorer::services
