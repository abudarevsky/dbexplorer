#include "dbexplorer/services/data_editor.hpp"

#include <algorithm>
#include <utility>

#include "dbexplorer/database/database_error.hpp"

namespace dbexplorer::services {

namespace {
std::string quoted(const std::string& identifier) {
  return SchemaService::quote_identifier(identifier);
}

// WHERE clause comparing every key component with a positional parameter.
std::string key_clause(const RowIdentity& identity, int first_parameter) {
  std::string clause = " WHERE ";
  for (std::size_t i = 0; i < identity.columns.size(); ++i) {
    if (i > 0) clause += " AND ";
    clause += quoted(identity.columns[i]) + " = ?" + std::to_string(first_parameter + i);
  }
  return clause;
}

std::string describe_match(std::size_t matched) {
  if (matched == 0) return "no matching row";
  return std::to_string(matched) + " matching rows";
}
}  // namespace

std::string RowIdentity::describe() const {
  std::string text = table + " key (";
  for (std::size_t i = 0; i < columns.size(); ++i) {
    if (i > 0) text += ", ";
    text += columns[i];
  }
  return text + ")";
}

DataEditor::DataEditor(database::Database& database, SchemaService& schema_service)
    : database_(database), schema_service_(schema_service), session_(database) {}

void DataEditor::begin() { session_.begin(database::SessionOwner::GridEdit); }

void DataEditor::commit() {
  if (!session_.active()) return;
  session_.commit();
  pending_count_ = 0;
}

void DataEditor::rollback() {
  session_.rollback();
  pending_count_ = 0;
}

void DataEditor::discard_pending() noexcept {
  try {
    session_.discard();
  } catch (...) {
  }
  pending_count_ = 0;
}

std::optional<std::string> DataEditor::identity_reason(const std::string& table,
                                                       RowIdentity& identity) const {
  identity = RowIdentity{};
  identity.table = table;

  const auto schema = schema_service_.describe_table(table);
  identity.without_rowid = schema.without_rowid;

  // Collect the key components in declared primary key order.
  std::size_t key_size = 0;
  for (const auto& column : schema.columns) {
    if (column.primary_key) key_size = std::max(key_size, static_cast<std::size_t>(
                             std::max(1, column.primary_key_position)));
  }
  if (key_size == 0) return "table has no primary key";

  std::vector<const models::ColumnInfo*> keys;
  for (std::size_t position = 1; position <= key_size; ++position) {
    const auto it = std::find_if(schema.columns.begin(), schema.columns.end(),
                                 [&](const models::ColumnInfo& column) {
                                   return column.primary_key &&
                                          column.primary_key_position ==
                                              static_cast<int>(position);
                                 });
    if (it == schema.columns.end()) return "primary key definition is incomplete";
    keys.push_back(&*it);
  }

  // `INTEGER PRIMARY KEY` is the rowid alias and can never be NULL.
  const bool rowid_alias = keys.size() == 1 &&
                           keys.front()->declared_type == "INTEGER" && !schema.without_rowid;
  for (const auto* column : keys) {
    if (column->not_null) continue;
    if (rowid_alias) continue;
    // A nullable key component can hold NULL, which never matches, so the row
    // could not be addressed. Only a covering UNIQUE index makes it usable.
    std::vector<std::string> all;
    for (const auto* key : keys) all.push_back(key->name);
    if (schema_service_.has_unique_index_on(table, all)) break;
    return "primary key column " + column->name + " may be NULL, so a row cannot be " +
           "addressed reliably";
  }

  for (const auto* column : keys) identity.columns.push_back(column->name);
  return std::nullopt;
}

std::optional<RowIdentity> DataEditor::row_identity(const std::string& table) const {
  RowIdentity identity;
  if (identity_reason(table, identity).has_value()) return std::nullopt;
  return identity;
}

RowIdentity DataEditor::require_identity(const std::string& table) const {
  RowIdentity identity;
  const auto reason = identity_reason(table, identity);
  if (reason.has_value()) {
    throw database::DatabaseError(table + " cannot be edited: " + *reason);
  }
  return identity;
}

std::optional<std::vector<database::SqlValue>> DataEditor::identity_values_for_row(
    const RowIdentity& identity, const std::vector<std::string>& row_columns,
    const std::vector<database::SqlValue>& row) const {
  std::vector<database::SqlValue> values;
  values.reserve(identity.columns.size());
  for (const std::string& column : identity.columns) {
    const auto it = std::find(row_columns.begin(), row_columns.end(), column);
    if (it == row_columns.end()) return std::nullopt;
    const std::size_t index = static_cast<std::size_t>(it - row_columns.begin());
    if (index >= row.size()) return std::nullopt;
    // NULL never matches, so a row with an incomplete key cannot be addressed.
    if (row[index].is_null()) return std::nullopt;
    values.push_back(row[index]);
  }
  return values;
}

bool DataEditor::matches_exactly_one_row(const std::string& table, const RowIdentity& identity,
                                         const std::vector<database::SqlValue>& key_values) {
  const std::string sql = "SELECT 1 FROM " + quoted(table) +
                          key_clause(identity, 1) + " LIMIT 2";
  const auto result = database_.execute(sql, key_values);
  return result.row_count() == 1;
}

void DataEditor::insert_row(const std::string& table,
                            const std::vector<database::SqlValue>& values) {
  begin();
  const auto schema = schema_service_.describe_table(table);
  if (values.size() != schema.columns.size()) {
    throw database::DatabaseError("Expected " + std::to_string(schema.columns.size()) +
                                  " values for " + table + ", got " +
                                  std::to_string(values.size()));
  }

  // A failed insert must not undo the edits that are already pending, so it
  // runs in a savepoint that is rolled back on error.
  database::SavepointScope scope{database_, "insert"};
  std::string sql = "INSERT INTO " + quoted(table) + " (";
  std::vector<database::SqlValue> params;
  params.reserve(values.size());
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (i > 0) sql += ", ";
    sql += quoted(schema.columns[i].name);
    params.push_back(values[i]);
  }
  sql += ") VALUES (";
  for (std::size_t i = 0; i < params.size(); ++i) sql += i == 0 ? "?" : ", ?";
  sql += ")";
  database_.execute(sql, params);
  scope.release();
  ++pending_count_;
}

void DataEditor::update_value(const std::string& table, const RowIdentity& identity,
                              const std::vector<database::SqlValue>& key_values,
                              const std::string& column, const database::SqlValue& value) {
  begin();
  const auto validated = require_identity(table);
  if (validated.columns != identity.columns) {
    throw database::DatabaseError("Row identity does not match the key of " + table);
  }
  if (key_values.size() != identity.columns.size()) {
    throw database::DatabaseError("Row identity is incomplete for " + validated.describe());
  }

  const auto schema = schema_service_.describe_table(table);
  const bool column_exists = std::any_of(schema.columns.begin(), schema.columns.end(),
                                         [&](const models::ColumnInfo& info) {
                                           return info.name == column;
                                         });
  if (!column_exists) {
    throw database::DatabaseError("Column " + column + " does not exist in " + table);
  }

  database::SavepointScope scope{database_, "update"};
  std::string sql = "UPDATE " + quoted(table) + " SET " + quoted(column) + " = ?1";
  const std::string clause = key_clause(validated, 2);
  sql += clause;
  std::vector<database::SqlValue> params;
  params.push_back(value);
  params.insert(params.end(), key_values.begin(), key_values.end());
  database_.execute(sql, params);

  // Exactly one row must have been touched. Anything else means the identity
  // was ambiguous (or the row vanished), so the update is undone before the
  // error is reported and the pending edits survive.
  const long long changed = database_.changes();
  if (changed != 1) {
    scope.cancel();
    throw database::DatabaseError("Row could not be updated: " + describe_match(
                         static_cast<std::size_t>(std::max<long long>(0, changed))));
  }

  // An edit that changes a key column must keep the row addressable: the new
  // key has to stay unique, otherwise the next edit could hit two rows.
  const bool edited_is_key = std::find(validated.columns.begin(), validated.columns.end(),
                                       column) != validated.columns.end();
  if (edited_is_key && !value.is_null()) {
    std::vector<database::SqlValue> new_key;
    new_key.reserve(validated.columns.size());
    for (std::size_t i = 0; i < validated.columns.size(); ++i) {
      new_key.push_back(validated.columns[i] == column ? value : key_values[i]);
    }
    if (!matches_exactly_one_row(table, validated, new_key)) {
      scope.cancel();
      throw database::DatabaseError("Row could not be updated: the new key value is not unique");
    }
  }

  scope.release();
  ++pending_count_;
}

void DataEditor::delete_row(const std::string& table, const RowIdentity& identity,
                            const std::vector<database::SqlValue>& key_values) {
  begin();
  const auto validated = require_identity(table);
  if (validated.columns != identity.columns) {
    throw database::DatabaseError("Row identity does not match the key of " + table);
  }
  if (key_values.size() != identity.columns.size()) {
    throw database::DatabaseError("Row identity is incomplete for " + validated.describe());
  }

  database::SavepointScope scope{database_, "delete"};
  const std::string sql = "DELETE FROM " + quoted(table) + key_clause(validated, 1);
  database_.execute(sql, key_values);

  const long long deleted = database_.changes();
  if (deleted != 1) {
    scope.cancel();
    throw database::DatabaseError("Row could not be deleted: " +
                                  describe_match(static_cast<std::size_t>(
                                      std::max<long long>(0, deleted))));
  }
  scope.release();
  ++pending_count_;
}

}  // namespace dbexplorer::services
