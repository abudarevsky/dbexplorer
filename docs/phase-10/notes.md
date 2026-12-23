# Phase 10 — Correct SQL execution and complete result workflows

Status: complete. Normal and sanitizer gates green: 114 test cases, 523 assertions.

> **Correction (phase 13).** This phase's "complete" label did not survive
> review. Result navigation, modal routing and change attribution were only
> partly right: edits were still addressable by position, overlays leaked keys
> between panes, and "did this statement modify anything" was guessed from the
> first keyword. What was actually fixed is recorded in `phase-13/notes.md` and
> `phase-16/notes.md`.

## What changed

### Script boundaries belong to the backend

`Database::open_script()` (`include/dbexplorer/database/script_scanner.hpp`,
`src/database/script_scanner.cpp`) returns a `ScriptScanner` that yields one
statement at a time. The implementation (`ScriptCursor` in
`src/database/sqlite_database.cpp`) asks SQLite's parser where the next statement
ends with `sqlite3_prepare_v2`, so trigger bodies, `[bracketed]` identifiers,
comments and quoted semicolons are handled by the parser itself.

The scanner is *streaming* on purpose. Splitting a script up front means preparing
every statement before any of them runs, which fails as soon as a statement
depends on an earlier one:

```sql
CREATE TABLE u (a INTEGER); INSERT INTO u VALUES (1);
```

cannot be compiled before the `CREATE` has executed. Preparing lazily keeps the
schema current and keeps the split linear.

The hand-rolled `services::split_sql_statements()` heuristics are gone; only
`trim_whitespace()` remains in `sql_statements.hpp`. `tests/test_sql_statements.cpp`
was replaced by `tests/test_script_scanner.cpp`, which exercises the backend API.

### Statement policy and change attribution

`QueryService::run(sql, policy)` (`include/dbexplorer/services/query_service.hpp`)
returns a `QueryOutcome` holding one `StatementOutcome` per statement (`sql`,
`rows`, `returned_rows`, `changes`, `error`) plus `attempted`, `succeeded`,
`changes`, `errors` and `incomplete`.

* `ScriptPolicy::StopOnError` is the default: the script stops at the first
  failure and later statements are not run. `ContinueOnError` has to be asked for.
* A statement that cannot be compiled ends the script under *either* policy — the
  parser cannot find the next boundary — and is reported as attempted.
* `SqliteDatabase::execute()` reports `sqlite3_changes()` only for
  `INSERT`/`UPDATE`/`DELETE`/`REPLACE`; `SELECT`, DDL and transaction control
  report `0`, so a SELECT after DML can no longer reuse an earlier count. DML
  with `RETURNING` keeps its count *and* returns rows.
* Phase 6 transaction ownership is untouched: the grid still owns its session and
  `grid_transaction_blocks()` still refuses SQL execution while it is open.

### Query results are their own pane state

`src/ui/app.cpp` keeps `query_selected_row_`, `query_selected_column_`,
`query_column_offset_` and `query_pane_focused_` separate from the table grid's
state; `apply_query_result()` resets them whenever a new result set arrives.

* `F6` moves the keyboard between the SQL editor and the results pane (the same
  meaning it has in the browser view); `Escape` gives the pane back before
  leaving the view.
* `F7` exports the *focused* source: the query result in the editor view, the
  table page otherwise. Exporting a query result no longer requires a selected
  table, so it works on a database that has none.
* Multi-statement scripts render a "Statements" pane
  (`render_statement_report()`) listing each statement's outcome instead of a
  single aggregate count.
* After a script that ran at least one statement the object list is refreshed
  (`refresh_objects_after_script()`), so DDL shows up immediately.

**Bug fixed:** `render_grid_row()` started at the member `column_offset_` while
`render_grid_header()` started at column 0, so headers labelled the wrong column
as soon as a grid was scrolled sideways. The offset is now a parameter of both
(`render_grid(..., column_offset)`), which also keeps the table and query offsets
separate by construction.

### Testable keyboard routing

`App::press()` and `App::snapshot()` (`include/dbexplorer/ui/app.hpp`) are a small
public seam: the screen loop and `tests/test_ui_keyboard.cpp` go through the same
`dispatch_event()`, so modal routing is testable without a terminal.
`src/ui/app.cpp` is now built as the `dbexplorer_ui` library so tests can link it.

## Build, run, test

```bash
export PATH="$HOME/.local/tools/cmake-3.31.9-macos-universal/CMake.app/Contents/bin:$PATH"
cmake -S . -B build -DCMAKE_PREFIX_PATH=/usr/local && cmake --build build -j
ctest --test-dir build --output-on-failure

cmake -S . -B build/sanitize -DCMAKE_PREFIX_PATH=/usr/local -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build/sanitize -j && ctest --test-dir build/sanitize --output-on-failure
```

## Acceptance criteria

| Criterion | Status | Where |
| --- | --- | --- |
| Trigger scripts stay one statement; `[x]`, comments, quoted semicolons work | done | `tests/test_script_scanner.cpp` |
| No body statement runs prematurely | done | "A trigger script is one statement and its body does not run" |
| Incomplete SQL fails without running later statements | done | "Incomplete SQL fails without running later statements" |
| SELECT reports 0 changes after prior DML | done | "SELECT reports no changes even right after DML" |
| INSERT/UPDATE/DELETE/RETURNING and mixed scripts count correctly | done | "Statements that modify data report their row count" |
| Stale-change assertion replaced | done | old `outcome.changes == 2` on a SELECT removed |
| Keyboard tests navigate, inspect and export query results | done | `tests/test_ui_keyboard.cpp` |
| Queries work on a database without tables | done | "A query on a database without tables still works" |
| Header/value alignment survives scrolling | done | shared `column_offset` parameter |
| Cursor tests: multiline, accents, CJK/emoji, edges | done in Phase 6 | `tests/test_text_buffer.cpp` |
| Modal dialogs block the view underneath | done | "A modal overlay blocks the view underneath" |
| Shortcuts/help/README synchronised (`s` sorts, Enter inspects) | done | `render_help()`, `README.md` |
| Schema/object state refreshed after DDL | done | "A script that creates a table refreshes the object list" |

## Pointers

* `include/dbexplorer/database/script_scanner.hpp`, `src/database/script_scanner.cpp`
* `src/database/sqlite_database.cpp` (`ScriptCursor`, `leading_keyword()`)
* `include/dbexplorer/services/query_service.hpp`, `src/services/query_service.cpp`
* `include/dbexplorer/ui/app.hpp`, `src/ui/app.cpp` (`apply_query_result`,
  `handle_query_result_event`, `render_statement_report`)
* `tests/test_script_scanner.cpp`, `tests/test_query_service.cpp`,
  `tests/test_ui_keyboard.cpp`

## Open issues

1. `ContinueOnError` cannot resynchronise after a statement that fails to
   *compile*; the script ends there. Resuming would need boundary scanning that
   does not use the parser.
2. Query results are not sorted from the keyboard: `s` applies to table pages, so
   a query result is sorted by writing `ORDER BY` in the script.
3. PgUp/PgDn do nothing in the results pane — a query result is fetched as a whole
   result set, not paged.
4. `EXPLAIN QUERY PLAN` (Ctrl+T) explains only the first statement of the buffer.
5. The UI snapshot exposes selected state, not the whole view model; deeper
   rendering assertions still need the pty smoke test.
