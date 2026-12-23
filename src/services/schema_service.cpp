#include "dbexplorer/services/schema_service.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>

#include "dbexplorer/database/database_error.hpp"
#include "dbexplorer/database/result_set.hpp"
#include "dbexplorer/database/sql_value.hpp"

namespace dbexplorer::services {

namespace {

// Names are quoted with double quotes and embedded quotes doubled, which is
// the SQLite rule for identifiers inside string literals and SQL.
std::string quote(const std::string& name) {
  std::string out;
  out.reserve(name.size() + 2);
  out += '"';
  for (const char c : name) {
    if (c == '"') out += '"';
    out += c;
  }
  out += '"';
  return out;
}

}  // namespace

std::string SchemaService::quote_identifier(const std::string& name) {
  return quote(name);
}

std::vector<models::ObjectInfo> SchemaService::list_tables() const {
  const auto result = database_.execute(
      "SELECT name, type FROM sqlite_master "
      "WHERE type IN ('table', 'view') AND name NOT LIKE 'sqlite_%' "
      "ORDER BY name");

  std::vector<models::ObjectInfo> objects;
  objects.reserve(result.row_count());
  for (const auto& row : result.rows()) {
    if (row.size() < 2) continue;
    models::ObjectInfo info;
    info.name = row[0].to_display_string();
    info.kind = row[1].to_display_string() == "view" ? models::ObjectKind::View
                                                     : models::ObjectKind::Table;
    objects.push_back(std::move(info));
  }
  return objects;
}

std::vector<models::ObjectInfo> SchemaService::list_indexes() const {
  const auto result = database_.execute(
      "SELECT name FROM sqlite_master WHERE type = 'index' "
      "AND name NOT LIKE 'sqlite_%' ORDER BY name");
  std::vector<models::ObjectInfo> objects;
  for (const auto& row : result.rows()) {
    models::ObjectInfo info;
    info.name = row.empty() ? std::string{} : row.front().to_display_string();
    info.kind = models::ObjectKind::Index;
    objects.push_back(std::move(info));
  }
  return objects;
}

std::vector<models::ObjectInfo> SchemaService::list_triggers() const {
  const auto result = database_.execute(
      "SELECT name FROM sqlite_master WHERE type = 'trigger' "
      "AND name NOT LIKE 'sqlite_%' ORDER BY name");
  std::vector<models::ObjectInfo> objects;
  for (const auto& row : result.rows()) {
    models::ObjectInfo info;
    info.name = row.empty() ? std::string{} : row.front().to_display_string();
    info.kind = models::ObjectKind::Trigger;
    objects.push_back(std::move(info));
  }
  return objects;
}

std::vector<models::ObjectInfo> SchemaService::list_all_objects() const {
  std::vector<models::ObjectInfo> objects = list_tables();
  auto indexes = list_indexes();
  auto triggers = list_triggers();
  objects.insert(objects.end(), indexes.begin(), indexes.end());
  objects.insert(objects.end(), triggers.begin(), triggers.end());
  return objects;
}

models::TableSchema SchemaService::describe_table(const std::string& name) const {
  models::TableSchema schema;
  schema.name = name;

  const auto columns = database_.execute("PRAGMA table_info(" + quote(name) + ")");
  for (const auto& row : columns.rows()) {
    models::ColumnInfo column;
    if (row.size() >= 6) {
      column.name = row[1].to_display_string();
      column.declared_type = row[2].to_display_string();
      column.not_null = row[3].as_integer().value_or(0) != 0;
      column.primary_key = row[5].as_integer().value_or(0) != 0;
      column.primary_key_position =
          static_cast<int>(row[5].as_integer().value_or(0));
      const auto default_text = row[4].as_text();
      if (default_text.has_value()) column.default_value = *default_text;
    }
    schema.columns.push_back(std::move(column));
  }

  const auto foreign_keys =
      database_.execute("PRAGMA foreign_key_list(" + quote(name) + ")");
  for (const auto& row : foreign_keys.rows()) {
    if (row.size() < 7) continue;
    models::ForeignKeyInfo key;
    key.column = row[3].to_display_string();
    key.referenced_table = row[2].to_display_string();
    key.referenced_column = row[4].to_display_string();
    // PRAGMA foreign_key_list columns: id, seq, table, from, to, on_update,
    // on_delete, match.
    key.on_update = row[5].to_display_string();
    key.on_delete = row[6].to_display_string();
    schema.foreign_keys.push_back(std::move(key));
  }

  const auto definition =
      database_.execute("SELECT type, sql FROM sqlite_master WHERE name = ?1",
                        {database::SqlValue{name}});
  if (!definition.empty() && !definition.row(0).empty()) {
    // `type` is `table`, `view`, `index` or `trigger`; the pager needs to know
    // which one it is holding, because a view has no rowid to order by.
    schema.is_view = definition.row(0)[0].to_display_string() == "view";
    if (definition.row(0).size() > 1) {
      schema.sql = definition.row(0)[1].to_display_string();
    }
  }

  // `WITHOUT ROWID` appears in the CREATE statement; the PRAGMA interface has
  // no dedicated flag for it.
  if (!schema.sql.empty()) {
    std::string upper = schema.sql;
    for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    schema.without_rowid = upper.find("WITHOUT ROWID") != std::string::npos;
  }

  return schema;
}

std::vector<models::IndexInfo> SchemaService::list_index_details(
    const std::string& table) const {
  const auto listed = database_.execute(
      "PRAGMA index_list(" + quote(table) + ")");
  // PRAGMA index_list columns: seq, name, unique, origin, partial (and a
  // trailing collation column on some versions), so only the first three are
  // guaranteed.
  std::vector<models::IndexInfo> indexes;
  for (const auto& row : listed.rows()) {
    if (row.size() < 3) continue;
    models::IndexInfo index;
    index.table = table;
    index.name = row[1].to_display_string();
    index.unique = row[2].as_integer().value_or(0) != 0;
    index.partial = row.size() > 4 && row[4].as_integer().value_or(0) != 0;
    indexes.push_back(std::move(index));
  }

  for (auto& index : indexes) {
    const auto columns = database_.execute("PRAGMA index_info(" + quote(index.name) + ")");
    for (const auto& row : columns.rows()) {
      if (row.size() >= 3) index.columns.push_back(row[2].to_display_string());
    }
    const auto sql =
        database_.execute("SELECT sql FROM sqlite_master WHERE name = ?1 AND type = 'index'",
                          {database::SqlValue{index.name}});
    if (!sql.empty() && !sql.row(0).empty()) {
      index.sql = sql.row(0)[0].to_display_string();
    }
  }
  return indexes;
}

std::vector<models::TriggerInfo> SchemaService::list_triggers_for(
    const std::string& table) const {
  const auto rows = database_.execute(
      "SELECT name, tbl_name, sql FROM sqlite_master "
      "WHERE type = 'trigger' AND tbl_name = ?1 ORDER BY name",
      {database::SqlValue{table}});
  std::vector<models::TriggerInfo> triggers;
  for (const auto& row : rows.rows()) {
    if (row.size() < 3) continue;
    models::TriggerInfo trigger;
    trigger.name = row[0].to_display_string();
    trigger.table = row[1].to_display_string();
    trigger.sql = row[2].to_display_string();
    // Event verbs are embedded in the CREATE TRIGGER statement.
    std::istringstream stream(trigger.sql);
    std::string word;
    while (stream >> word) {
      const std::string upper = word;
      if (upper == "INSERT" || upper == "UPDATE" || upper == "DELETE") {
        if (trigger.events.empty()) {
          trigger.events = upper;
        } else if (trigger.events.find(upper) == std::string::npos) {
          trigger.events += ", " + upper;
        }
      }
    }
    triggers.push_back(std::move(trigger));
  }
  return triggers;
}

bool SchemaService::has_unique_index_on(const std::string& table,
                                        const std::vector<std::string>& columns) const {
  if (columns.empty()) return false;
  const auto listed = database_.execute("PRAGMA index_list(" + quote(table) + ")");
  for (const auto& row : listed.rows()) {
    if (row.size() < 3) continue;
    if (row[2].as_integer().value_or(0) == 0) continue;  // not unique
    const std::string index_name = row[1].to_display_string();
    const auto indexed = database_.execute("PRAGMA index_info(" + quote(index_name) + ")");
    std::vector<std::string> found;
    for (const auto& column_row : indexed.rows()) {
      if (column_row.size() < 3) continue;
      found.push_back(column_row[2].to_display_string());
    }
    if (found == columns) return true;
  }
  return false;
}

namespace {

// SQLite compares object names in a foreign key case-insensitively (ASCII
// folding), and the cache must not treat "T" and "t" as different targets.
[[nodiscard]] bool same_identifier(const std::string& left, const std::string& right) {
  if (left.size() != right.size()) return false;
  for (std::size_t i = 0; i < left.size(); ++i) {
    const char a = left[i];
    const char b = right[i];
    const char fa = (a >= 'a' && a <= 'z') ? static_cast<char>(a - 32) : a;
    const char fb = (b >= 'a' && b <= 'z') ? static_cast<char>(b - 32) : b;
    if (fa != fb) return false;
  }
  return true;
}

}  // namespace

bool SchemaService::is_referenced_by_foreign_key(const std::string& table) const {
  for (const auto& object : list_tables()) {
    if (same_identifier(object.name, table)) continue;
    const auto schema = describe_table(object.name);
    for (const auto& key : schema.foreign_keys) {
      if (same_identifier(key.referenced_table, table)) return true;
    }
  }
  return false;
}

long long SchemaService::count_rows(const std::string& name) const {
  const auto result =
      database_.execute("SELECT COUNT(*) FROM " + quote(name));
  if (result.empty()) return 0;
  return result.row(0).empty() ? 0 : result.row(0)[0].as_integer().value_or(0);
}

}  // namespace dbexplorer::services
