#include "dbexplorer/services/table_data_service.hpp"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <sstream>
#include <string_view>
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

// SQLite folds ASCII case when it resolves an identifier, so a column declared
// as `ROWID` shadows the hidden key exactly as `rowid` does.
[[nodiscard]] bool same_identifier(std::string_view left, std::string_view right) {
  if (left.size() != right.size()) return false;
  for (std::size_t i = 0; i < left.size(); ++i) {
    const char a = left[i];
    const char b = right[i];
    const char folded_a = (a >= 'a' && a <= 'z') ? static_cast<char>(a - 32) : a;
    const char folded_b = (b >= 'a' && b <= 'z') ? static_cast<char>(b - 32) : b;
    if (folded_a != folded_b) return false;
  }
  return true;
}

// The three names SQLite answers with the hidden key of a rowid table. They are
// synonyms, and each one is shadowed independently: declaring a column called
// `rowid` takes that name away but leaves `_rowid_` and `oid` usable, and only
// declaring all three removes every accessible route to the hidden key.
constexpr std::string_view kRowidNames[] = {"rowid", "_rowid_", "oid"};

[[nodiscard]] bool shadows_rowid_name(const models::TableSchema& schema,
                                      std::string_view name) {
  return std::any_of(schema.columns.begin(), schema.columns.end(),
                     [&](const models::ColumnInfo& column) {
                       return same_identifier(column.name, name);
                     });
}

// The primary key columns of `schema` in declared key order, or an empty list
// when the table declares no primary key at all.
[[nodiscard]] std::vector<const models::ColumnInfo*> primary_key_columns(
    const models::TableSchema& schema) {
  int size = 0;
  for (const auto& column : schema.columns) {
    if (column.primary_key) {
      size = std::max(size, std::max(1, column.primary_key_position));
    }
  }
  std::vector<const models::ColumnInfo*> keys;
  for (int position = 1; position <= size; ++position) {
    const auto it = std::find_if(schema.columns.begin(), schema.columns.end(),
                                 [position](const models::ColumnInfo& column) {
                                   return column.primary_key &&
                                          column.primary_key_position == position;
                                 });
    // A gap in the declared positions is not a key that can be described, so
    // the table counts as having none rather than ordering by a subset.
    if (it == schema.columns.end()) return {};
    keys.push_back(&*it);
  }
  return keys;
}

// `INTEGER PRIMARY KEY` is the rowid itself and can never hold NULL, whatever
// PRAGMA table_info says about it; any other declared type is an ordinary
// column that may.
[[nodiscard]] bool is_rowid_alias(const models::ColumnInfo& column, bool without_rowid) {
  return !without_rowid && same_identifier(column.declared_type, "INTEGER");
}

}  // namespace

// The tie-breaker that turns a page boundary into a total order, or an empty
// string when no unique key of this object can be reached.
//
// An ORDER BY is only a total order when its last term is unique; otherwise a
// row can appear on two pages or disappear from all of them. Four things decide
// what, if anything, may be used here:
//
// - the declared primary key is the object's own identity, so it comes first,
//   but only when no component can be NULL. SQLite does not make a primary key
//   column NOT NULL in an ordinary table, and a primary key or UNIQUE index
//   admits any number of NULLs, so a key that may be NULL ties instead of
//   separating;
// - for an ordinary table the hidden key is always unique. A real column named
//   `rowid`, `_rowid_` or `oid` (in any case) takes those names away one at a
//   time, so each is checked on its own and the first name still free is used;
// - a `WITHOUT ROWID` table never had a hidden key;
// - a view has no key of its own at all.
//
// Where nothing unique is reachable this returns nothing, and the caller says
// the order is not stable instead of paging on an ambiguity.
std::string row_identity(const models::TableSchema& schema) {
  if (schema.is_view) return std::string{};

  // 1. The primary key, when every component is guaranteed to hold a value.
  const auto keys = primary_key_columns(schema);
  if (!keys.empty()) {
    std::string joined;
    bool total = true;
    for (const models::ColumnInfo* column : keys) {
      if (!column->not_null && !is_rowid_alias(*column, schema.without_rowid)) {
        total = false;
        break;
      }
      if (!joined.empty()) joined += ", ";
      joined += SchemaService::quote_identifier(column->name);
    }
    if (total) return joined;
  }

  // 2. The hidden key, through whichever of its names is still accessible.
  if (!schema.without_rowid) {
    for (const std::string_view name : kRowidNames) {
      if (!shadows_rowid_name(schema, name)) return std::string{name};
    }
  }

  // 3. Nothing unique: no total order can be claimed.
  return std::string{};
}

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

  // The tie-breaker decides whether the page boundary is a total order at all.
  // It is derived from the schema the caller already has, so paging a large
  // table costs no extra PRAGMA or sqlite_master lookup per page.
  const std::string tie_breaker = row_identity(schema);

  std::optional<std::string> sort_expression;
  std::string direction = request.sort_direction == SortDirection::Descending ? "DESC" : "ASC";
  if (request.sort_column.has_value()) {
    // Only sort by columns that actually exist; identifiers are quoted, so the
    // value cannot be used to inject SQL. SQLite resolves identifiers without
    // regard to case, so an exact name is tried first and a differently cased
    // one second.
    const auto named = [&schema, &request](bool exact) {
      return std::find_if(schema.columns.begin(), schema.columns.end(),
                          [&](const models::ColumnInfo& column) {
                            return exact ? column.name == *request.sort_column
                                         : same_identifier(column.name, *request.sort_column);
                          });
    };
    auto it = named(true);
    if (it == schema.columns.end()) it = named(false);
    if (it != schema.columns.end()) {
      sort_expression = SchemaService::quote_identifier(it->name) + " " + direction;
    }
  }

  bool order_is_stable = false;
  if (sort_expression.has_value()) {
    sql += " ORDER BY " + *sort_expression;
    if (!tie_breaker.empty()) {
      // Equal sort values are separated by a key that is unique itself, so a
      // row cannot land on two pages or vanish from all of them.
      sql += ", " + tie_breaker + " " + direction;
      order_is_stable = true;
    }
    // Without a unique key the pages stay readable, but claiming a stable order
    // would be a promise the database cannot keep.
  } else if (!tie_breaker.empty()) {
    // No sort was asked for: order by the unique key anyway, so the default
    // browsing order is total and a row keeps its page.
    sql += " ORDER BY " + tie_breaker;
    order_is_stable = true;
  }
  // Otherwise there is no ORDER BY at all and no order to claim.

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
  page_result.order_is_stable = order_is_stable;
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
