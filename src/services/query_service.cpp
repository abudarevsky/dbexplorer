#include "dbexplorer/services/query_service.hpp"

#include <chrono>
#include <memory>
#include <utility>

#include "dbexplorer/database/database_error.hpp"

namespace dbexplorer::services {

namespace {

// Rough size of one row in memory: the payload plus the vector overhead. Only
// used to bound retention, so an estimate is enough.
std::size_t estimate_row_bytes(const std::vector<database::SqlValue>& row) {
  std::size_t bytes = row.size() * sizeof(database::SqlValue);
  for (const auto& value : row) {
    switch (value.type()) {
      case database::SqlType::Text:
        bytes += value.as_text().value_or(std::string{}).size();
        break;
      case database::SqlType::Blob:
        bytes += value.as_blob().size();
        break;
      default:
        break;
    }
  }
  return bytes;
}

}  // namespace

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
      // Streamed rather than materialised: a result set larger than the budget
      // must not be built in memory just to be thrown away.
      auto cursor = database_.scan(slot.sql);
      outcome.result.columns = cursor->columns();
      outcome.result.rows.clear();
      outcome.result.page = 0;

      std::vector<database::SqlValue> row;
      std::size_t bytes = 0;
      bool hit_limit = false;
      long long kept = 0;
      while (cursor->next(row)) {
        if (limits_.max_rows != 0 && static_cast<std::size_t>(kept) >= limits_.max_rows) {
          hit_limit = true;
          outcome.truncation_reason = "rows";
          break;
        }
        const std::size_t row_bytes = estimate_row_bytes(row);
        if (limits_.max_bytes != 0 && bytes + row_bytes > limits_.max_bytes) {
          hit_limit = true;
          outcome.truncation_reason = "bytes";
          break;
        }
        bytes += row_bytes;
        outcome.result.rows.push_back(row);
        ++kept;
      }
      // The cursor is abandoned mid-scan on purpose: SQLite resets the statement
      // when the cursor is destroyed, so nothing is left half-open.
      outcome.result.page_size = kept;
      outcome.result.total_rows = kept;
      outcome.result.rows.shrink_to_fit();
      ++outcome.succeeded;
      slot.returned_rows = !outcome.result.columns.empty();
      slot.rows = kept;
      if (hit_limit) {
        // Count what was left behind so the message can be specific.
        long long dropped = 0;
        while (cursor->next(row)) {
          ++dropped;
          if (dropped >= 1000000) break;  // enough for a message, bounded work
        }
        outcome.rows_dropped = dropped;
        outcome.truncated = true;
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
