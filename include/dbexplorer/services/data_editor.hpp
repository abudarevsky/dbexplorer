#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "dbexplorer/database/database.hpp"
#include "dbexplorer/database/sql_value.hpp"
#include "dbexplorer/database/transaction.hpp"
#include "dbexplorer/services/schema_service.hpp"

namespace dbexplorer::services {

// The complete primary key of a table: every key component in declared primary
// key order.
//
// A single column is never enough: a composite `PRIMARY KEY (a, b)` identifies a
// row only when both components match, and matching on `a` alone can select
// several rows. `RowIdentity` therefore always describes the full key, and
// `DataEditor` refuses to build one when the table has no key or when a key
// component may be NULL (NULL never matches, so such a row could not be
// addressed at all).
struct RowIdentity {
  std::string table;
  std::vector<std::string> columns;  // declared PK order
  bool without_rowid = false;        // table has no rowid alias

  // Human readable key description used in status messages.
  [[nodiscard]] std::string describe() const;
};

// Applies data changes to a table inside one explicit transaction.
//
// Changes are buffered in an open transaction until `commit()` or `rollback()`,
// so the user always knows that work is pending and can never lose it silently.
// Every single mutation runs inside its own savepoint: when it matches something
// other than exactly one row, or fails, only that mutation is undone and the
// earlier pending edits stay intact.
//
// Tables without a usable primary key can only be inserted into or read —
// updating or deleting by row identity would be unsafe, and the editor refuses
// instead of guessing.
class DataEditor {
 public:
  DataEditor(database::Database& database, SchemaService& schema_service);

  // Opens a transaction if none is open yet, owned by the grid edit session.
  // Throws DatabaseError when the transaction belongs to another feature
  // (a SQL script or an import) so that one owner never commits another's work.
  void begin();
  void commit();
  void rollback();
  // Rolls back and swallows backend failures; used on shutdown paths where
  // throwing from a cleanup routine is not acceptable.
  void discard_pending() noexcept;

  [[nodiscard]] bool in_transaction() const noexcept { return session_.active(); }
  // Number of mutations applied since the transaction was opened.
  [[nodiscard]] std::size_t pending_count() const noexcept { return pending_count_; }
  [[nodiscard]] bool has_pending_changes() const noexcept { return pending_count_ > 0; }

  // Full primary key of `table`, or `std::nullopt` when the table cannot be
  // addressed safely (no primary key, or a key component that may be NULL
  // without a covering unique index).
  [[nodiscard]] std::optional<RowIdentity> row_identity(const std::string& table) const;

  // Identity values for one grid row. Returns `std::nullopt` when the row does
  // not contain every key column, or when any key value is NULL.
  [[nodiscard]] std::optional<std::vector<database::SqlValue>> identity_values_for_row(
      const RowIdentity& identity, const std::vector<std::string>& row_columns,
      const std::vector<database::SqlValue>& row) const;

  // Inserts one row. `values` is aligned with the table's column list.
  void insert_row(const std::string& table, const std::vector<database::SqlValue>& values);
  // Replaces one cell of the row addressed by `identity`/`key_values`.
  void update_value(const std::string& table, const RowIdentity& identity,
                    const std::vector<database::SqlValue>& key_values,
                    const std::string& column, const database::SqlValue& value);
  // Deletes the row addressed by `identity`/`key_values`.
  void delete_row(const std::string& table, const RowIdentity& identity,
                  const std::vector<database::SqlValue>& key_values);

 private:
  // Key components that are usable for addressing a single row, or the reason
  // why the table cannot be addressed at all.
  [[nodiscard]] std::optional<std::string> identity_reason(const std::string& table,
                                                           RowIdentity& identity) const;
  // Requires an addressable key; throws with `reason` when there is none.
  [[nodiscard]] RowIdentity require_identity(const std::string& table) const;
  // Verifies that `key_values` matches exactly one row inside the savepoint.
  [[nodiscard]] bool matches_exactly_one_row(const std::string& table, const RowIdentity& identity,
                                             const std::vector<database::SqlValue>& key_values);

  database::Database& database_;
  SchemaService& schema_service_;
  database::TransactionSession session_;
  std::size_t pending_count_ = 0;
};

}  // namespace dbexplorer::services
