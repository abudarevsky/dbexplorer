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
