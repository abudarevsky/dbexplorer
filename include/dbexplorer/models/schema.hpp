#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace dbexplorer::models {

// Objects shown in the sidebar.
enum class ObjectKind { Table, View, Index, Trigger };

[[nodiscard]] std::string kind_name(ObjectKind kind);

// Entry in the database structure tree.
struct ObjectInfo {
  std::string name;
  ObjectKind kind = ObjectKind::Table;
  // Row count for tables/views (only filled when it was requested).
  long long row_count = 0;
  bool row_count_known = false;
};

// One column of a table or view, from PRAGMA table_info / table_xinfo.
struct ColumnInfo {
  std::string name;
  std::string declared_type;
  bool not_null = false;
  bool primary_key = false;
  int primary_key_position = 0;
  std::string default_value;  // empty when no default is defined
};

// One foreign key constraint (PRAGMA foreign_key_list).
struct ForeignKeyInfo {
  std::string column;
  std::string referenced_table;
  std::string referenced_column;
  std::string on_update;
  std::string on_delete;
};

// Index details (PRAGMA index_list / index_info).
struct IndexInfo {
  std::string name;
  std::string table;
  bool unique = false;
  bool partial = false;
  std::vector<std::string> columns;
  std::string sql;
};

// Trigger details (PRAGMA trigger_list is unavailable on older SQLite builds,
// so sqlite_master is used instead).
struct TriggerInfo {
  std::string name;
  std::string table;
  std::string events;
  std::string sql;
};

// Full structural description of a table or view.
struct TableSchema {
  std::string name;
  std::vector<ColumnInfo> columns;
  std::vector<ForeignKeyInfo> foreign_keys;
  std::string sql;  // original CREATE statement, empty for internal objects
  // True for `CREATE TABLE ... WITHOUT ROWID`: the table has no rowid alias,
  // so rows can only be addressed through their primary key.
  bool without_rowid = false;
  // True for a view. A view has no rowid of its own, so there is no hidden key
  // to fall back on when a query needs a total order.
  bool is_view = false;
  long long row_count = 0;
  bool row_count_known = false;
};

}  // namespace dbexplorer::models
