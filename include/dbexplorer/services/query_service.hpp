#pragma once

#include <chrono>
#include <string>
#include <vector>

#include "dbexplorer/database/result_set.hpp"
#include "dbexplorer/database/sql_value.hpp"
#include "dbexplorer/services/table_data_service.hpp"

namespace dbexplorer::services {

// Outcome of running one SQL statement (or a script of several).
struct QueryOutcome {
  // Result set of the last statement that produced rows (SELECT, PRAGMA, ...).
  PageResult result;
  // Number of statements that were executed.
  std::size_t statement_count = 0;
  // Rows affected by data-modifying statements.
  long long changes = 0;
  double elapsed_milliseconds = 0.0;
  // Statements that failed after the first error (empty on success).
  std::vector<std::string> errors;
  [[nodiscard]] bool failed() const { return !errors.empty(); }
};

// Executes SQL text against a database, measures it and reports the outcome.
// Errors are converted into `QueryOutcome::errors` so the UI can show them
// without exceptions crossing the UI boundary.
class QueryService {
 public:
  explicit QueryService(database::Database& database) : database_(database) {}

  [[nodiscard]] QueryOutcome run(std::string_view sql) const;

 private:
  database::Database& database_;
};

}  // namespace dbexplorer::services
