#include "dbexplorer/services/query_service.hpp"

#include <chrono>
#include <utility>

#include "dbexplorer/database/database_error.hpp"
#include "dbexplorer/services/sql_statements.hpp"

namespace dbexplorer::services {

QueryOutcome QueryService::run(std::string_view sql) const {
  QueryOutcome outcome;
  const auto statements = split_sql_statements(sql);
  const auto start = std::chrono::steady_clock::now();

  for (const std::string& statement : statements) {
    try {
      const auto result = database_.execute(statement);
      ++outcome.statement_count;
      if (result.column_count() > 0) {
        // Keep the result of the last statement that returned rows.
        outcome.result.columns = result.columns();
        outcome.result.rows = result.rows();
        outcome.result.total_rows = static_cast<long long>(result.row_count());
        outcome.result.page = 0;
        outcome.result.page_size = static_cast<long long>(result.row_count());
      }
      outcome.changes += database_.changes();
    } catch (const database::DatabaseError& error) {
      outcome.errors.push_back(error.what());
      // Continue with the remaining statements: a script should not stop at the
      // first problem, and the user sees every error.
    }
  }

  const auto end = std::chrono::steady_clock::now();
  outcome.elapsed_milliseconds =
      std::chrono::duration<double, std::milli>(end - start).count();
  return outcome;
}

}  // namespace dbexplorer::services
