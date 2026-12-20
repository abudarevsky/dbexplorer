#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "dbexplorer/database/database.hpp"
#include "dbexplorer/database/sql_value.hpp"
#include "dbexplorer/services/schema_service.hpp"

namespace dbexplorer::services {

// Applies data changes to a table inside one explicit transaction.
//
// Changes are buffered in an open transaction until `commit()` or
// `rollback()`, so the user always knows that work is pending and can never
// lose it silently. Tables without a usable primary key can only be inserted
// into or read — updating or deleting by row identity would be unsafe, and the
// editor refuses instead of guessing.
class DataEditor {
 public:
  DataEditor(database::Database& database, SchemaService& schema_service);

  // Opens a transaction if none is open yet. Called automatically by the
  // mutating operations.
  void begin();
  void commit();
  void rollback();

  [[nodiscard]] bool in_transaction() const noexcept { return in_transaction_; }
  // Number of statements applied since the transaction was opened.
  [[nodiscard]] std::size_t pending_count() const noexcept { return pending_count_; }
  [[nodiscard]] bool has_pending_changes() const noexcept { return pending_count_ > 0; }

  // Column the row is identified by (first column of the primary key);
  // `std::nullopt` when the table has no usable primary key.
  [[nodiscard]] std::optional<std::string> row_identity_column(const std::string& table);

  // Inserts one row. `values` is aligned with the table's column list.
  void insert_row(const std::string& table, const std::vector<database::SqlValue>& values);
  // Replaces one cell identified by its primary key value.
  void update_value(const std::string& table, const std::string& identity_column,
                    const database::SqlValue& identity_value, const std::string& column,
                    const database::SqlValue& value);
  // Deletes the row identified by its primary key value.
  void delete_row(const std::string& table, const std::string& identity_column,
                  const database::SqlValue& identity_value);

 private:
  database::Database& database_;
  SchemaService& schema_service_;
  bool in_transaction_ = false;
  std::size_t pending_count_ = 0;
};

}  // namespace dbexplorer::services
