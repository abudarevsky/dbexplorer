#pragma once

#include <optional>
#include <string>
#include <vector>

#include "dbexplorer/database/database.hpp"
#include "dbexplorer/database/result_set.hpp"
#include "dbexplorer/services/schema_cache.hpp"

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
  // Row count the caller already knows. When set, `fetch_page` uses it instead
  // of running COUNT(*), which is the expensive part of navigating a large
  // table. Leave it empty to have the count measured.
  std::optional<long long> known_total_rows;
};

// One page of rows plus the metadata the UI needs to render it.
struct PageResult {
  std::vector<database::ColumnMeta> columns;
  std::vector<std::vector<database::SqlValue>> rows;
  long long total_rows = 0;  // rows matching the filter, not the page size
  long long page = 0;
  long long page_size = 0;
  // True when the query really had a total order, so a row stays on the same
  // page across pages and no row is shown twice or not at all.
  //
  // The order comes from a unique key of the object: its primary key when no
  // component of that key can be NULL, otherwise the hidden key of an ordinary
  // table through whichever of `rowid`, `_rowid_` or `oid` no real column has
  // taken. It is false for a view, for a `WITHOUT ROWID` table with no usable
  // primary key, for a table that declares all three hidden-key names and has no
  // key that cannot be NULL, and for any page whose sort column does not exist
  // and whose object has no unique key. In those cases the rows are still
  // readable, but the database promises nothing about which row lands on which
  // page.
  //
  // Even a stable order is only stable while the data does not change: paging
  // with LIMIT/OFFSET over a table another connection is writing to can still
  // repeat or skip a row, because the offset counts rows that may have moved.
  bool order_is_stable = true;

  // Row accessor mirroring ResultSet, used by the grid and the tests.
  [[nodiscard]] const std::vector<database::SqlValue>& row(std::size_t index) const {
    return rows[index];
  }
};

// Executes paginated, sorted and filtered SELECT statements against tables.
// Rows are never loaded in full: every fetch is LIMIT/OFFSET based.
class TableDataService {
 public:
  explicit TableDataService(database::Database& database,
                            const SchemaCache* cache = nullptr)
      : database_(database), cache_(cache) {}

  // Largest page size accepted, so LIMIT/OFFSET arithmetic stays inside SQLite's
  // range instead of failing with a cryptic error at a huge offset.
  static constexpr long long kMaxPageSize = 100000;

  [[nodiscard]] PageResult fetch_page(const PageRequest& request) const;
  // Rows only: no COUNT(*), no schema lookup beyond the column metadata the
  // caller needs. Use this when the caller tracks the total itself.
  [[nodiscard]] PageResult fetch_rows(const PageRequest& request) const;
  // Number of rows matching `filter` (whole table when the filter is empty).
  [[nodiscard]] long long count_rows(const std::string& table,
                                     const std::string& filter) const;

 private:
  database::Database& database_;
  // Optional metadata cache: without it every page re-reads the column list.
  const SchemaCache* cache_;
};

}  // namespace dbexplorer::services
