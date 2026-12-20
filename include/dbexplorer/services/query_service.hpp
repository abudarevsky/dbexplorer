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
// An arbitrary SELECT can produce more rows than the UI can show or the process
// should hold. Running the statement is never limited - a DML statement must
// still affect every row - but the rows handed back to the caller are, and any
// cut is reported instead of happening silently.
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
  // Rows returned by this statement (0 for statements without a result set).
  long long rows = 0;
  // Rows affected, for INSERT/UPDATE/DELETE/REPLACE; 0 for everything else.
  long long changes = 0;
  // True when the statement produced a result set.
  bool returned_rows = false;
  // Failure text, empty when the statement succeeded.
  std::string error;
  [[nodiscard]] bool failed() const { return !error.empty(); }
};

// Outcome of running one SQL statement (or a script of several).
struct QueryOutcome {
  // Result set of the last statement that produced rows (SELECT, PRAGMA, ...).
  PageResult result;
  // One entry per statement the parser found, in order.
  std::vector<StatementOutcome> statements;
  // Statements that were actually executed (a script stopped early executed
  // fewer than the parser found).
  std::size_t attempted = 0;
  // Statements that ran without error.
  std::size_t succeeded = 0;
  // Rows affected by the statements that ran.
  long long changes = 0;
  double elapsed_milliseconds = 0.0;
  // Errors, in the order they happened (empty on success).
  std::vector<std::string> errors;
  // Text the parser could not turn into a statement (an incomplete script).
  std::string incomplete;
  // True when a result set was cut short by `QueryLimits`.
  bool truncated = false;
  // Rows that were dropped because of the budget.
  long long rows_dropped = 0;
  // Which budget stopped the result set ("rows" or "bytes").
  std::string truncation_reason;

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
