# Phase 3 — SQL editor, execution, results, history

## Scope delivered

- Integrated SQL editor (`F2`) with a real text buffer: multi-line editing,
  cursor movement, backspace/delete, tab, home/end.
- Execution (`Ctrl+E`) of a full script: statements are split on top level
  semicolons while respecting string literals, comments and doubled quotes, then
  run in order.
- Results are rendered in the same grid as the table viewer, with a title showing
  row count and execution time; data-modifying statements report the affected
  row count instead.
- Execution time is measured with `std::chrono::steady_clock` and printed with
  two decimals; affected rows come from `sqlite3_changes()`.
- Errors are reported per statement in a red pane and repeated in the status
  bar. A failing statement does not abort the script, so all problems are visible
  at once.
- Query history (`F8`) is stored as JSON in `~/.dbexplorer/history.json`,
  survives restarts, drops duplicates, caps at 200 entries and ignores a
  corrupted file instead of failing to start. `Enter` loads the selected entry
  back into the editor.
- `Ctrl+T` shows `EXPLAIN QUERY PLAN` for the first statement in the buffer.

## Design notes

- `services::split_sql_statements` is a pure function with no database
  dependency, which makes the trickiest part of the feature unit-testable.
- `QueryService::run` returns a `QueryOutcome` (result page, statement count,
  changes, elapsed time, errors) instead of throwing: the UI can display every
  failure without exceptions crossing the UI boundary.
- The grid renderer was generalised to take any `PageResult`, so the table
  viewer and the query results share one code path (and one set of column-width
  rules).
- The history writer creates its parent directory and never throws; a broken
  history file must not prevent the application from opening a database.

## Build / run / test

```bash
cmake -S . -B build -DCMAKE_PREFIX_PATH=/usr/local
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/dbexplorer /path/to/database.db
```

## Acceptance criteria

| Criterion | Status |
| --- | --- |
| Execute SQL queries | met |
| Multi-line queries | met |
| Results in a grid | met |
| Execution time displayed | met |
| Affected row count displayed | met |
| Query history | met (persisted as JSON) |
| SQLite error reporting | met |
| Multiple statements per script | met |
| Tests | met — splitter, query service and history covered |

## Notes for phase 4

- No data editing yet: the editor can run `INSERT`/`UPDATE`, but the grid is
  read-only.
- Transaction management was not exposed to the UI.
