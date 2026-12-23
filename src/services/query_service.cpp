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
      // Whether this statement has a result set is a property of the statement,
      // read from the cursor rather than from the accumulated outcome: a write at
      // the end of a script must not erase the rows an earlier statement showed.
      const bool produced_result = !cursor->columns().empty();
      if (produced_result) {
        // A statement without a result set leaves the previous result in place, so
        // a script that ends with a write still shows the rows the reader asked
        // for. A statement that produces one replaces it, and with it every
        // displayed truncation fact: they describe `result`, so an earlier
        // statement's cut must not linger as a marker on a complete result.
        outcome.result.columns = cursor->columns();
        outcome.result.rows.clear();
        outcome.result.page = 0;
        outcome.truncated = false;
        outcome.rows_dropped = 0;
        outcome.truncation_reason.clear();
      }

      std::vector<database::SqlValue> row;
      std::size_t bytes = 0;
      bool hit_limit = false;
      long long kept = 0;
      long long dropped = 0;
      std::string limit_reason;
      // The loop never stops at the budget: a cut statement keeps stepping until
      // the cursor says SQLITE_DONE. The budget decides what is *retained*, not
      // what runs. Stopping here would mean reporting a statement as finished
      // when it was not, hiding a later error and reading a change count that is
      // not this statement's.
      while (cursor->next(row)) {
        if (!hit_limit) {
          const bool over_rows =
              limits_.max_rows != 0 && static_cast<std::size_t>(kept) >= limits_.max_rows;
          const std::size_t row_bytes = estimate_row_bytes(row);
          const bool over_bytes =
              limits_.max_bytes != 0 && bytes + row_bytes > limits_.max_bytes;
          if (over_rows || over_bytes) {
            hit_limit = true;
            limit_reason = over_rows ? "rows" : "bytes";
            // The row that tripped the budget was fetched and then thrown away,
            // so it counts too: a two-row result read with a one-row limit left
            // one row behind, not none.
            ++dropped;
            continue;
          }
          bytes += row_bytes;
          outcome.result.rows.push_back(row);
          ++kept;
          continue;
        }
        // Counted, not kept. Counting costs nothing once the statement has to be
        // drained anyway, and it is what makes the reported number exact.
        ++dropped;
      }
      // Reaching here means the statement ran to completion.

      if (produced_result) {
        outcome.result.page_size = kept;
        outcome.result.total_rows = kept;
        outcome.result.rows.shrink_to_fit();
      }
      // The change count is read only now: the backend records a statement's
      // count when the statement reaches SQLITE_DONE, so reading it earlier
      // reports the previous statement's number (zero for a cut RETURNING).
      // Only INSERT/UPDATE/DELETE/REPLACE update it; the backend reports 0 for
      // everything else.
      slot.changes = database_.changes();
      outcome.changes += slot.changes;

      slot.returned_rows = produced_result;
      slot.rows = kept;
      if (hit_limit) {
        slot.truncated = true;
        slot.rows_dropped = dropped;
        slot.truncation_reason = limit_reason;
        // The script level fact accumulates; the displayed one belongs to this
        // statement's result set and replaces whatever was there.
        outcome.script_truncated = true;
        outcome.script_rows_dropped += dropped;
        outcome.truncated = true;
        outcome.rows_dropped = dropped;
        outcome.truncation_reason = limit_reason;
      }
      // Only a statement that both executed and drained without an error is
      // successful. A failure while stepping past the budget throws below and
      // leaves this counter alone.
      ++outcome.succeeded;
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
