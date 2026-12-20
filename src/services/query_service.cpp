#include "dbexplorer/services/query_service.hpp"

#include <chrono>
#include <memory>
#include <utility>

#include "dbexplorer/database/database_error.hpp"

namespace dbexplorer::services {

QueryOutcome QueryService::run(std::string_view sql, ScriptPolicy policy) const {
  QueryOutcome outcome;
  const auto start = std::chrono::steady_clock::now();

  std::unique_ptr<database::ScriptScanner> scanner;
  try {
    // The text is copied: the scanner holds it while statements are executed.
    scanner = database_.open_script(std::string{sql});
  } catch (const database::DatabaseError& error) {
    outcome.errors.push_back(error.what());
    return outcome;
  }

  std::string statement;
  while (scanner->next(statement)) {
    StatementOutcome record;
    record.sql = statement;
    outcome.statements.push_back(record);
    StatementOutcome& slot = outcome.statements.back();
    ++outcome.attempted;
    try {
      const auto result = database_.execute(slot.sql);
      ++outcome.succeeded;
      if (result.column_count() > 0) {
        // Keep the result of the last statement that returned rows.
        outcome.result.columns = result.columns();
        outcome.result.rows = result.rows();
        outcome.result.total_rows = static_cast<long long>(result.row_count());
        outcome.result.page = 0;
        outcome.result.page_size = static_cast<long long>(result.row_count());
        slot.returned_rows = true;
        slot.rows = static_cast<long long>(result.row_count());
      }
      // Only INSERT/UPDATE/DELETE/REPLACE update the backend's change counter;
      // the backend reports 0 for everything else.
      slot.changes = database_.changes();
      outcome.changes += slot.changes;
    } catch (const database::DatabaseError& error) {
      slot.error = error.what();
      outcome.errors.push_back(error.what());
      // Stopping is the default: a partial script must not quietly run the rest.
      if (policy == ScriptPolicy::StopOnError) break;
    }
  }

  if (!scanner->error().empty()) {
    // The statement could not even be compiled, so the parser cannot tell where
    // the next one starts: the script ends here whatever the policy is. The
    // remainder is recorded as the statement that was attempted.
    StatementOutcome record;
    record.sql = scanner->trailing();
    record.error = scanner->error();
    outcome.statements.push_back(record);
    ++outcome.attempted;
    outcome.incomplete = scanner->trailing();
    outcome.errors.push_back(scanner->error());
  } else if (!scanner->trailing().empty()) {
    outcome.incomplete = scanner->trailing();
    outcome.errors.push_back("The script ends with an incomplete statement: " +
                             scanner->trailing());
  }

  const auto end = std::chrono::steady_clock::now();
  outcome.elapsed_milliseconds =
      std::chrono::duration<double, std::milli>(end - start).count();
  return outcome;
}

}  // namespace dbexplorer::services
