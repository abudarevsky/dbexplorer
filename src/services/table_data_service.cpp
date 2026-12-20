#include "dbexplorer/services/table_data_service.hpp"

#include <algorithm>
#include <limits>
#include <sstream>
#include <utility>

#include "dbexplorer/database/database_error.hpp"
#include "dbexplorer/database/result_set.hpp"
#include "dbexplorer/database/sql_value.hpp"
#include "dbexplorer/services/schema_service.hpp"

namespace dbexplorer::services {

namespace {

// Builds a WHERE clause filtering every column with LIKE '%term%'.
std::string build_filter_clause(const std::vector<database::ColumnMeta>& columns,
                                const std::string& filter,
                                std::vector<database::SqlValue>& params) {
  if (filter.empty() || columns.empty()) return {};

  std::ostringstream clause;
  clause << " WHERE ";
  for (std::size_t i = 0; i < columns.size(); ++i) {
    if (i > 0) clause << " OR ";
    clause << SchemaService::quote_identifier(columns[i].name) << " LIKE ?"
           << (params.size() + 1);
    params.push_back(database::SqlValue{"%" + filter + "%"});
  }
  return clause.str();
}

}  // namespace

PageResult TableDataService::fetch_rows(const PageRequest& request) const {
  if (request.table.empty()) {
    throw database::DatabaseError("No table selected");
  }

  // Column metadata comes from the cache when the caller has one, so paging
  // through a large table does not re-read sqlite_master for every page.
  const models::TableSchema schema =
      cache_ != nullptr ? cache_->describe(request.table)
                        : SchemaService{database_}.describe_table(request.table);
  std::vector<database::ColumnMeta> columns;
  columns.reserve(schema.columns.size());
  for (const auto& column : schema.columns) {
    columns.push_back(database::ColumnMeta{column.name, column.declared_type});
  }

  std::string sql = "SELECT * FROM " + SchemaService::quote_identifier(request.table);
  std::vector<database::SqlValue> params;
  const std::string where = build_filter_clause(columns, request.filter, params);
  sql += where;

  if (request.sort_column.has_value()) {
    // Only sort by columns that actually exist; identifiers are quoted, so the
    // value cannot be used to inject SQL.
    const auto it = std::find_if(columns.begin(), columns.end(),
                                 [&](const database::ColumnMeta& meta) {
                                   return meta.name == *request.sort_column;
                                 });
    if (it != columns.end()) {
      const std::string direction =
          request.sort_direction == SortDirection::Descending ? "DESC" : "ASC";
      sql += " ORDER BY " + SchemaService::quote_identifier(it->name) + " " + direction;
      // A page boundary is only meaningful if the order is total: equal sort
      // values must have a stable tie-breaker or rows can repeat or vanish
      // between pages. rowid is that tie-breaker for ordinary tables.
      if (!schema.without_rowid) sql += ", rowid " + direction;
    }
  }

  const long long page_size = std::max<long long>(1, request.page_size);
  const long long page = std::max<long long>(0, request.page);
  // LIMIT/OFFSET are 64 bit in SQLite but the product can still overflow, and a
  // huge offset would make the query scan forever; both are refused with a
  // message instead of a wrong or unusable page.
  if (page_size > kMaxPageSize) {
    throw database::DatabaseError("Page size is too large");
  }
  if (page != 0 && page > std::numeric_limits<long long>::max() / page_size) {
    throw database::DatabaseError("Page number is out of range");
  }
  const long long offset = page * page_size;

  sql += " LIMIT ? OFFSET ?";
  params.push_back(database::SqlValue{page_size});
  params.push_back(database::SqlValue{offset});

  const auto result = database_.execute(sql, params);
  PageResult page_result;
  page_result.columns = std::move(result.columns().empty() ? columns : result.columns());
  page_result.rows = std::move(result.rows());
  page_result.page = page;
  page_result.page_size = page_size;
  return page_result;
}

PageResult TableDataService::fetch_page(const PageRequest& request) const {
  PageResult page_result = fetch_rows(request);
  page_result.total_rows = request.known_total_rows.has_value()
                               ? *request.known_total_rows
                               : count_rows(request.table, request.filter);
  return page_result;
}

long long TableDataService::count_rows(const std::string& table,
                                       const std::string& filter) const {
  std::string sql = "SELECT COUNT(*) FROM " + SchemaService::quote_identifier(table);
  std::vector<database::SqlValue> params;
  const auto schema = SchemaService{database_}.describe_table(table);
  std::vector<database::ColumnMeta> columns;
  for (const auto& column : schema.columns) {
    columns.push_back(database::ColumnMeta{column.name, column.declared_type});
  }
  sql += build_filter_clause(columns, filter, params);
  const auto result = database_.execute(sql, params);
  if (result.empty() || result.row(0).empty()) return 0;
  return result.row(0)[0].as_integer().value_or(0);
}

}  // namespace dbexplorer::services
