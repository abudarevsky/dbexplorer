#include "dbexplorer/database/row_cursor.hpp"

namespace dbexplorer::database {

// Out-of-line definitions so the vtable and typeinfo live in exactly one place.
// The derived implementation owns the prepared statement and finalises it.
RowCursor::~RowCursor() = default;
RowCursor::RowCursor(RowCursor&&) noexcept = default;
RowCursor& RowCursor::operator=(RowCursor&&) noexcept = default;

}  // namespace dbexplorer::database
