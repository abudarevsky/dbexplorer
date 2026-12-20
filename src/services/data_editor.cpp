#include "dbexplorer/services/data_editor.hpp"

#include <utility>

#include "dbexplorer/database/database_error.hpp"

namespace dbexplorer::services {

namespace {
std::string quoted(const std::string& identifier) { return SchemaService::quote_identifier(identifier); }
}  // namespace

DataEditor::DataEditor(database::Database& database, SchemaService& schema_service)
    : database_(database), schema_service_(schema_service) {}

void DataEditor::begin() {
  if (in_transaction_) return;
  database_.begin_transaction();
  in_transaction_ = true;
}

void DataEditor::commit() {
  if (!in_transaction_) return;
  database_.commit_transaction();
  in_transaction_ = false;
  pending_count_ = 0;
}

void DataEditor::rollback() {
  if (!in_transaction_) return;
  database_.rollback_transaction();
  in_transaction_ = false;
  pending_count_ = 0;
}

std::optional<std::string> DataEditor::row_identity_column(const std::string& table) {
  const auto schema = schema_service_.describe_table(table);
  for (const auto& column : schema.columns) {
    if (column.primary_key) return column.name;
  }
  // INTEGER PRIMARY KEY is the rowid alias even when the schema does not flag
  // it (it does normally, but keep the fallback for robustness).
  if (!schema.columns.empty() && schema.columns.front().declared_type == "INTEGER") {
    return schema.columns.front().name;
  }
  return std::nullopt;
}

void DataEditor::insert_row(const std::string& table,
                            const std::vector<database::SqlValue>& values) {
  begin();
  const auto schema = schema_service_.describe_table(table);
  std::string sql = "INSERT INTO " + quoted(table) + " (";
  std::vector<database::SqlValue> params;
  params.reserve(values.size());
  for (std::size_t i = 0; i < values.size() && i < schema.columns.size(); ++i) {
    if (i > 0) sql += ", ";
    sql += quoted(schema.columns[i].name);
    params.push_back(values[i]);
  }
  sql += ") VALUES (";
  for (std::size_t i = 0; i < params.size(); ++i) sql += i == 0 ? "?" : ", ?";
  sql += ")";
  database_.execute(sql, params);
  ++pending_count_;
}

void DataEditor::update_value(const std::string& table, const std::string& identity_column,
                              const database::SqlValue& identity_value,
                              const std::string& column, const database::SqlValue& value) {
  begin();
  const std::string sql =
      "UPDATE " + quoted(table) + " SET " + quoted(column) + " = ? WHERE " +
      quoted(identity_column) + " = ?";
  database_.execute(sql, {value, identity_value});
  if (database_.changes() == 0) {
    throw database::DatabaseError("Row could not be updated: no matching row");
  }
  ++pending_count_;
}

void DataEditor::delete_row(const std::string& table, const std::string& identity_column,
                            const database::SqlValue& identity_value) {
  begin();
  const std::string sql =
      "DELETE FROM " + quoted(table) + " WHERE " + quoted(identity_column) + " = ?";
  database_.execute(sql, {identity_value});
  ++pending_count_;
}

}  // namespace dbexplorer::services
