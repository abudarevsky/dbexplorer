#include "dbexplorer/services/database_service.hpp"

#include <filesystem>

#include "dbexplorer/database/database_error.hpp"
#include "dbexplorer/services/schema_service.hpp"

namespace dbexplorer::services {

DatabaseStatistics DatabaseService::collect(const Options& options) const {
  DatabaseStatistics stats;
  stats.integrity = "not checked";

  std::error_code code;
  const auto size = std::filesystem::file_size(database_.path(), code);
  if (!code) stats.file_size_bytes = static_cast<std::uintmax_t>(size);

  auto long_value = [](const database::ResultSet& result, std::size_t row, std::size_t column) {
    if (row >= result.row_count() || column >= result.row(row).size()) return 0LL;
    return result.row(row)[column].as_integer().value_or(0);
  };

  const auto page_size = database_.execute("PRAGMA page_size");
  stats.page_size = long_value(page_size, 0, 0);
  const auto page_count = database_.execute("PRAGMA page_count");
  stats.page_count = long_value(page_count, 0, 0);
  const auto freelist = database_.execute("PRAGMA freelist_count");
  stats.freelist_count = long_value(freelist, 0, 0);

  const auto master = database_.execute(
      "SELECT type, COUNT(*) FROM sqlite_master WHERE name NOT LIKE 'sqlite_%' GROUP BY type");
  for (std::size_t row = 0; row < master.row_count(); ++row) {
    const std::string type = master.row(row)[0].to_display_string();
    const long long count = long_value(master, row, 1);
    if (type == "table") stats.table_count = count;
    else if (type == "view") stats.view_count = count;
    else if (type == "index") stats.index_count = count;
    else if (type == "trigger") stats.trigger_count = count;
  }

  long long foreign_key_total = 0;
  const auto tables =
      database_.execute("SELECT name FROM sqlite_master WHERE type = 'table'");
  for (std::size_t row = 0; row < tables.row_count(); ++row) {
    const std::string table = tables.row(row)[0].to_display_string();
    try {
      const auto keys = database_.execute(
          "SELECT COUNT(*) FROM pragma_foreign_key_list(" +
          SchemaService::quote_identifier(table) + ")");
      foreign_key_total += long_value(keys, 0, 0);
    } catch (const database::DatabaseError&) {
      // A table that cannot be inspected must not break the statistics.
    }
  }
  stats.foreign_key_count = foreign_key_total;

  if (options.check_integrity) {
    try {
      const auto integrity = database_.execute("PRAGMA integrity_check");
      stats.integrity = integrity.empty()
                            ? std::string{"unknown"}
                            : integrity.row(0)[0].to_display_string();
      stats.integrity_checked = true;
    } catch (const database::DatabaseError& error) {
      stats.integrity = std::string{"error: "} + error.what();
    }
  }

  if (!options.exact_row_counts) {
    // Listed without counts: the panel says what is missing instead of showing
    // a zero that was never measured.
    for (std::size_t row = 0; row < tables.row_count(); ++row) {
      stats.table_rows.emplace_back(tables.row(row)[0].to_display_string(), -1);
    }
    return stats;
  }

  stats.row_counts_measured = true;
  for (std::size_t row = 0; row < tables.row_count(); ++row) {
    const std::string table = tables.row(row)[0].to_display_string();
    long long rows = 0;
    try {
      const auto count = database_.execute(
          "SELECT COUNT(*) FROM " + SchemaService::quote_identifier(table));
      rows = long_value(count, 0, 0);
    } catch (const database::DatabaseError&) {
      rows = -1;
    }
    stats.table_rows.emplace_back(table, rows);
  }
  return stats;
}

std::string DatabaseService::object_definition(const std::string& name) const {
  const auto result = database_.execute(
      "SELECT sql FROM sqlite_master WHERE name = ? LIMIT 1",
      {database::SqlValue{name}});
  if (result.empty()) return {};
  return result.row(0)[0].to_display_string();
}

}  // namespace dbexplorer::services
