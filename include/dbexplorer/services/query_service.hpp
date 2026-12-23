#pragma once

#include <chrono>
#include <string>
#include <vector>

#include "dbexplorer/database/result_set.hpp"
#include "dbexplorer/database/sql_value.hpp"
#include "dbexplorer/services/table_data_service.hpp"

namespace dbexplorer::services {

// How much of a result set one query may keep in memory.
//
// A budget limits **retention only**. Running a statement is never limited: the
// cursor is always drained to SQLITE_DONE, so a DML statement affects every row,
// its final error is reported and its change count is its own. Hitting a budget
// is not a cancellation and does not stand in for a finished statement; only an
// explicit cancellation request (not implemented here) may stop one early.
//
// An arbitrary SELECT can produce more rows than the UI can show or the process
// should hold, so the rows handed back to the caller are limited and the cut is
// reported instead of happening silently.
struct QueryLimits {
  std::size_t max_rows = 20000;
  std::size_t max_bytes = 32ULL * 1024 * 1024;
  // Zero means "no limit".
  static constexpr QueryLimits unlimited() { return QueryLimits{0, 0}; }
};

// What happens when a statement in a script fails.
//
// Stopping at the first error is the safe default: a script that stops halfway
// is visible, while continuing can leave the database in a state the user did
// not intend. Continuing is available explicitly.
enum class ScriptPolicy {
  StopOnError,
  ContinueOnError,
};

// What one statement of a script did.
struct StatementOutcome {
  // The statement text as the parser sliced it (verbatim, semicolon included).
  std::string sql;
  // Rows this statement kept within the budget (0 for statements without a
  // result set). A cut statement reports what it kept, not what it produced.
  long long rows = 0;
  // Rows affected, for INSERT/UPDATE/DELETE/REPLACE; 0 for everything else.
  long long changes = 0;
  // True when the statement produced a result set.
  bool returned_rows = false;
  // This statement's own truncation state, so a script in which one statement was
  // cut short and a later one was not does not report a single blended answer.
  bool truncated = false;
  // Rows this statement left behind because of the budget. Exact: the cursor is
  // drained to completion, so nothing is left uncounted.
  long long rows_dropped = 0;
  std::string truncation_reason;
  // Failure text, empty when the statement succeeded.
  std::string error;
  [[nodiscard]] bool failed() const { return !error.empty(); }
};

// Outcome of running one SQL statement (or a script of several).
struct QueryOutcome {
  // Result set of the last statement that produced rows (SELECT, PRAGMA, ...).
  // A statement without a result set leaves the previous one in place, so running
  // "SELECT 1; INSERT ..." still shows the SELECT rather than an empty grid.
  PageResult result;
  // One entry per statement the parser found, in order.
  std::vector<StatementOutcome> statements;
  // Statements that were actually executed (a script stopped early executed
  // fewer than the parser found).
  std::size_t attempted = 0;
  // Statements that executed and drained to completion without error. A
  // statement that fails while stepping - including one past a retention budget -
  // is attempted but not successful.
  std::size_t succeeded = 0;
  // Rows affected by the statements that ran.
  long long changes = 0;
  double elapsed_milliseconds = 0.0;
  // Errors, in the order they happened (empty on success).
  std::vector<std::string> errors;
  // Text the parser could not turn into a statement (an incomplete script).
  std::string incomplete;
  // --- The displayed result set, i.e. `result` above -----------------------
  //
  // These four describe what is on screen and are **reset for every result set**
  // a statement installs. A script whose first statement was cut short and whose
  // last one fitted the budget must not leave a stale "[truncated]" marker on the
  // pane, so they are replaced, never accumulated.
  //
  // True when the displayed result set was cut short by `QueryLimits`.
  bool truncated = false;
  // Rows the displayed result set left behind because of the budget. Exact: the
  // cursor is always drained, so the number is the whole remainder.
  long long rows_dropped = 0;
  // Which budget stopped the displayed result set ("rows" or "bytes").
  std::string truncation_reason;

  // --- The whole script -----------------------------------------------------
  //
  // What ran, independent of what is displayed. A statement can be cut short and
  // its rows replaced by a later statement; the script still was not fully shown.
  //
  // True when any statement of the script was cut short by `QueryLimits`.
  bool script_truncated = false;
  // Rows left behind by any statement of the script (never less than
  // `rows_dropped`, which is only the displayed result's share).
  long long script_rows_dropped = 0;

  [[nodiscard]] bool failed() const { return !errors.empty(); }
  // Number of statements the parser recognised.
  [[nodiscard]] std::size_t statement_count() const { return statements.size(); }
};

// Executes SQL text against a database, measures it and reports the outcome.
// Errors are converted into `QueryOutcome::errors` so the UI can show them
// without exceptions crossing the UI boundary.
class QueryService {
 public:
  explicit QueryService(database::Database& database, QueryLimits limits = {})
      : database_(database), limits_(limits) {}

  [[nodiscard]] QueryOutcome run(std::string_view sql,
                                 ScriptPolicy policy = ScriptPolicy::StopOnError) const;

 private:
  database::Database& database_;
  QueryLimits limits_;
};

}  // namespace dbexplorer::services
