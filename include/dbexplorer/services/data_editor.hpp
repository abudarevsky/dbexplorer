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
// other than exactly one row, or fails on its own constraint, only that mutation
// is undone and the earlier pending edits stay intact.
//
// A savepoint cannot contain a backend-mandated rollback: `ON CONFLICT ROLLBACK`
// and `RAISE(ROLLBACK)` end the whole transaction. A deferred foreign key that
// fails at COMMIT behaves differently and is measured, not assumed: SQLite aborts
// the COMMIT statement and leaves the transaction **open**, with the insert still
// pending inside it (`test_data_editor.cpp`, "A deferred foreign key refusal at
// COMMIT leaves the transaction open"). The transaction is therefore neither
// committed nor lost at that point, and a caller must not treat the refusal as a
// loss report. Because the outcome differs per statement, the editor re-reads the
// connection after every mutation and failure rather than predicting: it drops the
// pending state when the transaction is gone and reports the loss through
// `rollback_notice()` instead of claiming work survived.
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
  // True while the connection itself reports an open transaction, whether or not
  // this session owns it. Reconciling against this is what keeps the pending
  // counts truthful after the backend ends a transaction by itself.
  [[nodiscard]] bool connection_in_transaction() const noexcept {
    return session_.connection_in_transaction();
  }
  // Notice describing a whole-transaction rollback the backend performed
  // (`ON CONFLICT ROLLBACK`, `RAISE(ROLLBACK)`) where earlier pending work was
  // lost. Empty otherwise; cleared by the next mutation, so it always describes
  // the most recent one. A deferred foreign key refused at COMMIT does not set
  // it: that refusal leaves the transaction open with its work still pending.
  [[nodiscard]] const std::string& rollback_notice() const noexcept { return rollback_notice_; }
  void clear_rollback_notice() noexcept { rollback_notice_.clear(); }
  // Number of mutations applied since the transaction was opened.
  [[nodiscard]] std::size_t pending_count() const noexcept { return pending_count_; }
  // Tables the open session has written to, in first-write order, without
  // duplicates. A commit publishes and a rollback undoes exactly these writes, so
  // a caller can invalidate the row counts they can affect instead of dropping
  // every remembered count. Cleared together with the pending state, including
  // when the backend ends the transaction behind the session's back.
  [[nodiscard]] const std::vector<std::string>& pending_tables() const noexcept {
    return pending_tables_;
  }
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

  // The three mutations share one ordering rule: everything that can be decided
  // without the backend (arity, key shape, column existence, NULL keys) is
  // validated *before* a session is opened, so a refused operation leaves no
  // transaction of its own and cannot disturb one an earlier edit owns. Only the
  // backend's own failures happen inside the session, and those are reconciled
  // against the connection.
  //
  // All three throw `DatabaseError` on refusal, and all three refuse to write a
  // NULL into a key column: NULL never matches, so the row would stop being
  // addressable.
  //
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
  // Syncs the session's belief with the connection after a mutation or a failure.
  //
  // SQLite can end a whole transaction behind a savepoint's back, so the flag
  // alone is not the truth. When the connection no longer has a transaction the
  // pending state is dropped and a notice records the loss; when the session was
  // opened by a mutation that failed before changing anything, it is closed again
  // so no write lock or phantom "unsaved change" is left behind.
  // Returns true when the backend ended the transaction.
  bool reconcile_after_statement();
  // Key components that are usable for addressing a single row, or the reason
  // why the table cannot be addressed at all.
  [[nodiscard]] std::optional<std::string> identity_reason(const std::string& table,
                                                           RowIdentity& identity) const;
  // Requires an addressable key; throws with `reason` when there is none.
  [[nodiscard]] RowIdentity require_identity(const std::string& table) const;
  // Verifies that `key_values` matches exactly one row inside the savepoint.
  [[nodiscard]] bool matches_exactly_one_row(const std::string& table, const RowIdentity& identity,
                                             const std::vector<database::SqlValue>& key_values);
  // Records one applied mutation against its table, so the pending state and the
  // tables it touched can never disagree.
  void note_pending_write(const std::string& table);
  // Drops the pending state: the count, the table list and the session.
  void clear_pending();

  database::Database& database_;
  SchemaService& schema_service_;
  database::TransactionSession session_;
  std::size_t pending_count_ = 0;
  std::vector<std::string> pending_tables_;
  std::string rollback_notice_;
};

}  // namespace dbexplorer::services
