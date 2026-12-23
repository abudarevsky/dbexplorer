#pragma once

#include <string>
#include <vector>

#include "dbexplorer/database/database.hpp"
#include "dbexplorer/models/schema.hpp"

namespace dbexplorer::services {

// Reads database metadata through sqlite_master and the PRAGMA interface.
// Stateless apart from the borrowed Database reference, so it is safe to hold
// as a long lived member of the application object.
class SchemaService {
 public:
  explicit SchemaService(database::Database& database) : database_(database) {}

  // Tables and views, sorted by name. Browsable objects for the sidebar.
  [[nodiscard]] std::vector<models::ObjectInfo> list_tables() const;
  // Indexes defined in the database.
  [[nodiscard]] std::vector<models::ObjectInfo> list_indexes() const;
  // Triggers defined in the database.
  [[nodiscard]] std::vector<models::ObjectInfo> list_triggers() const;
  // Tables, views, indexes and triggers in sidebar display order.
  [[nodiscard]] std::vector<models::ObjectInfo> list_all_objects() const;

  [[nodiscard]] models::TableSchema describe_table(const std::string& name) const;
  [[nodiscard]] std::vector<models::IndexInfo> list_index_details(
      const std::string& table) const;
  [[nodiscard]] std::vector<models::TriggerInfo> list_triggers_for(
      const std::string& table) const;

  // True when the table has a UNIQUE index covering exactly `columns` (same
  // order, same count). Used to decide whether a key can identify one row.
  [[nodiscard]] bool has_unique_index_on(const std::string& table,
                                         const std::vector<std::string>& columns) const;

  // Exact row count for a table or view.
  [[nodiscard]] long long count_rows(const std::string& name) const;

  // True when another object declares a foreign key that points at `table`.
  //
  // Such a constraint is the only declared way for a write to `table` to change
  // rows somewhere else without a trigger: `ON DELETE CASCADE`, `ON UPDATE`,
  // `SET NULL` and deferred checks all rewrite the referencing table inside the
  // same statement. Row-count caches need to know, because invalidating one table
  // would then leave another one stale.
  [[nodiscard]] bool is_referenced_by_foreign_key(const std::string& table) const;

  // SQLite identifier quoting, exposed because the services and the SQL editor
  // need the same rules (prevents injection through object names).
  [[nodiscard]] static std::string quote_identifier(const std::string& name);

 private:
  database::Database& database_;
};

}  // namespace dbexplorer::services
