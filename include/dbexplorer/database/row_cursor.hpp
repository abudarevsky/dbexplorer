#pragma once

#include <memory>
#include <vector>

#include "dbexplorer/database/result_set.hpp"
#include "dbexplorer/database/sql_value.hpp"

namespace dbexplorer::database {

// A lazy, forward-only row cursor over one prepared statement.
//
// `Database::execute` materialises every row, which is fine for a screen page
// but not for exporting a large table: a caller that only needs to stream rows
// out must not have to hold them all in memory. A cursor keeps the statement
// open and steps it on demand, so memory stays proportional to the batch the
// caller processes at a time.
//
// Lifetime contract (enforced by the SQLite backend, not merely described):
//
// - A cursor owns its prepared statement and finalises it exactly once, on every
//   path: exhaustion, a step error, a rejection while it is being created, or a
//   drop in the middle of a scan.
// - Destroying a cursor after the `Database` that produced it is **supported**.
//   The cursor holds its own reference to the connection, and SQLite keeps a
//   connection's memory alive until its last statement is finalised
//   (`sqlite3_close_v2`), so finalisation after the database is gone is a plain
//   destruction rather than a use-after-free.
// - **Reading** a cursor after its database was closed, moved away or destroyed
//   is **not supported and refused**: `next()` throws `DatabaseError` with
//   `SQLITE_MISUSE` and never touches a handle SQLite has released. The refusal
//   leaves the cursor finished, so a later `next()` reports no rows instead of
//   throwing again. Exhaust or destroy a cursor before closing its database.
// - Cursors are move-only. Moving one transfers the statement; the moved-from
//   cursor holds nothing and reports no further rows.
// - Two cursors from one database share that connection: SQLite serialises steps
//   on it, so interleaving two open scans is allowed but not parallel. A cursor
//   that writes rows is attributed the rows *it* wrote (see the change-count
//   policy in `docs/architecture.md`); that attribution assumes no other
//   statement writes on the same connection between its first step and its
//   completion. A cursor that cannot write always reports zero.
class RowCursor {
 public:
  RowCursor() = default;
  virtual ~RowCursor();

  RowCursor(const RowCursor&) = delete;
  RowCursor& operator=(const RowCursor&) = delete;
  RowCursor(RowCursor&&) noexcept;
  RowCursor& operator=(RowCursor&&) noexcept;

  // Column metadata, known as soon as the statement is prepared.
  [[nodiscard]] const std::vector<ColumnMeta>& columns() const noexcept { return columns_; }

  // Reads the next row into `row` and returns false once the scan is exhausted.
  // Throws DatabaseError if stepping fails; after that the cursor is done.
  virtual bool next(std::vector<SqlValue>& row) = 0;

 protected:
  std::vector<ColumnMeta> columns_;
};

}  // namespace dbexplorer::database
