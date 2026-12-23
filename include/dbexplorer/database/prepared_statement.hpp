#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "dbexplorer/database/sql_value.hpp"

namespace dbexplorer::database {

// A statement that is prepared once and run many times with different values.
//
// `Database::execute` prepares on every call, which is right for a one-off
// query and wrong for a loop: importing ten thousand CSV records must not
// compile the same INSERT ten thousand times. A prepared statement keeps the
// compiled SQL, clears and rebinds the parameters for every run, so no value
// from the previous record can survive into the next one.
class PreparedStatement {
 public:
  PreparedStatement() = default;
  virtual ~PreparedStatement();

  PreparedStatement(const PreparedStatement&) = delete;
  PreparedStatement& operator=(const PreparedStatement&) = delete;

  // Resets the statement, binds `values` and runs it until SQLite reports it is
  // done. Throws DatabaseError when the parameter count differs or the step
  // fails; the statement stays usable afterwards, because a reset is part of
  // every run.
  //
  // Like a cursor, a prepared statement holds its own reference to the connection
  // it was prepared on: running it after that database was closed, moved away or
  // destroyed is refused with `DatabaseError` (`SQLITE_MISUSE`), and destroying
  // it after the database is gone finalises its statement safely.
  virtual void run(const std::vector<SqlValue>& values) = 0;

  // Rows changed by the last completed run, decided from the backend's own
  // statement metadata for that run only: zero for a statement that cannot write
  // rows, and never the count of the statement that ran before it.
  [[nodiscard]] std::int64_t changes() const noexcept { return changes_; }

 protected:
  void set_changes(std::int64_t value) noexcept { changes_ = value; }

  std::int64_t changes_ = 0;
};

}  // namespace dbexplorer::database
