# Phase 11 — keep large databases responsive; simplify UI seams

> **Correction (phases 13 and 17).** The responsiveness claims in this note were
> not complete. There are **no background operations, no keyboard cancellation and
> no busy state**; every operation still runs on the UI thread. `App::invalidate_schema()`
> never existed — invalidation lives in the `App` under other names. Rendering did
> not query nothing until phase 17. The open items are listed in
> `docs/ui-and-limits.md`.

## Scope delivered

**Schema, index and trigger information is cached and invalidated on DDL.**
`services::SchemaCache` (`include/dbexplorer/services/schema_cache.hpp`,
`src/services/schema_cache.cpp`) owns the object list, per-table schema, index
and trigger lists and the row counts. Readers are `const` and fill `mutable`
storage: a cache is logically read-only, and `TableDataService` holds a
`const SchemaCache*`. Invalidation runs after any statement that can change the
schema (the `App` clears cached counts and re-reads objects through the cache),
`App::refresh_objects()` re-reads through the cache, and
`render_schema()` no longer touches the database at all — it draws what was
loaded, with its own scroll state.

**Navigation no longer recounts the table.**
`TableDataService::fetch_page()` uses `PageRequest::known_total_rows` when the
caller has a count, and `fetch_rows()` never counts. Page arithmetic is checked
before it reaches SQLite: `kMaxPageSize` bounds the page size and an out-of-range
page is refused with a plain message rather than a result code the caller cannot
interpret. Sorting adds a `rowid` tie-breaker unless the table is `WITHOUT ROWID`,
so paging is stable when the sort column has duplicates.

**Query results have a retention budget.**
`services::QueryLimits{max_rows, max_bytes}` (default 20 000 rows / 32 MiB) bounds
what `QueryService::run()` hands back. Statements are streamed through
`Database::scan()` instead of being materialised, so an oversized result never
exists in memory; when the budget is hit the outcome reports `truncated`,
`rows_dropped` and which budget stopped it, and the UI marks the pane
`[truncated]`, says why, and suggests `LIMIT`. Executing the statement is never
limited: a `DELETE` still affects every row it matches. Because the streaming path
is now used for change counting too, `ScanCursor` records `sqlite3_changes()` for
`INSERT`/`UPDATE`/`DELETE`/`REPLACE` when the statement finishes, so
`Database::changes()` is correct for both `execute()` and `scan()`.

**Column widths are terminal cells, not characters.**
`ui::table_layout` (`include/dbexplorer/ui/table_layout.hpp`,
`src/ui/table_layout.cpp`) measures display width (CJK and emoji are two cells,
combining marks and zero-width joiners none), truncates and pads on code point
boundaries with a `~` marker for cut values, and `plan_columns()` decides which
columns fit and how wide each one is, keeping the selected column visible and
legible. `App::render_grid()` uses the plan; the fixed eight-column window
(`kVisibleColumnWindow`) is gone, and sideways paging (`Ctrl+Left/Right`) steps by
the number of columns that actually fit.

**Overlays scroll on a short terminal.** The help overlay and the full-value
inspector window their lines and show a position indicator; the arrow keys scroll
them while they are open and any other key still closes them, so both stay modal.

**Long-running transfers can be cancelled.** `services::CancellationToken`
(`include/dbexplorer/services/cancellation.hpp`) is a plain atomic flag: it owns no
thread and no connection. `CsvImportOptions` and `ExportOptions` carry one, checked
between records/rows. A cancelled import rolls the whole file back and reports
`TransferResult::cancelled`; a cancelled export keeps what was written and says the
file is incomplete. Cancellation is no longer reported as a plain failure, so a
partial result cannot look like success.

## Build, run and test

```bash
export PATH="$HOME/.local/tools/cmake-3.31.9-macos-universal/CMake.app/Contents/bin:$PATH"
cmake -S . -B build -DCMAKE_PREFIX_PATH=/usr/local
cmake --build build -j
ctest --test-dir build --output-on-failure
# Historical note: this note was written when CMake still produced a single
# `./build/dbexplorer_tests` binary. That target no longer exists; the tests are
# now `dbexplorer_core_tests` and `dbexplorer_ui_tests`. See docs/development.md.
./build/dbexplorer                                # TUI
```

Sanitizer gate:

```bash
cmake -S . -B build/sanitize -DCMAKE_PREFIX_PATH=/usr/local -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build/sanitize -j && ctest --test-dir build/sanitize --output-on-failure
```

## Measured numbers

Fixture (documented in `tests/test_performance_budget.cpp`): one table with
50 000 rows, `INTEGER PRIMARY KEY` + `TEXT` + `REAL`, ~20-character text values,
built inside the test process. Budgets are set in that file before the numbers are
claimed; they are generous on purpose so a slow machine does not fail a build, and
the deterministic assertions (what work a navigation costs) are what protect the
behaviour.

| Measurement | Budget | Measured (this machine, Apple clang 17, x86_64) |
| --- | --- | --- |
| Describe a table (cold cache) | 20 ms | ~1 ms |
| First page of 100 rows | 2 000 ms | 47 ms for the whole test case |
| Navigate one page (warm cache) | 200 ms | ~2.5 ms (20 pages in 49 ms) |
| Queries per navigation | 1 `SELECT *`, 0 `COUNT(`, 0 `PRAGMA` | exactly that |
| Peak memory, whole test suite | — | 4.4 MB |
| Peak memory, perf test process | — | 3.1 MB |

The interactive TUI's resident set was not measured in this pass: driving it needs
a pty, and the numbers above come from the library-level fixture instead.

## Acceptance criteria

| Criterion | Status |
| --- | --- |
| Schema/index/trigger information cached, invalidated on DDL | Done (`SchemaCache`; invalidation lives in the `App`, there is no `App::invalidate_schema()`) |
| Rendering performs no database queries | Done for the browser, schema pane and object list |
| No exact full count on every navigation | Done (`known_total_rows`, `fetch_rows`) |
| Stable pagination ordering | Done (`rowid` tie-breaker unless `WITHOUT ROWID`) |
| Page size/offset arithmetic checked for overflow | Done (`kMaxPageSize`, out-of-range page refused) |
| Query result retention bounded, truncation visible | Done (`QueryLimits`, `truncated`/`rows_dropped`, pane marker) |
| DML execution unaffected by the budget | Done (test: `DELETE` of 250 rows under a 1-row budget) |
| Terminal-cell based column widths | Done (`table_layout`) |
| Fixed column window removed | Done |
| Help and full-value panels scroll | Done |
| Render/navigation tests at 40x10, 80x24, 160x50 | Done (`tests/test_ui_keyboard.cpp`, `[layout]` tag) |
| CJK / combining / emoji coverage | Done (`tests/test_table_layout.cpp`) |
| Cancellable long-running operations | Partial: cooperative cancellation is implemented and tested; the UI cannot request it yet (see open issues) |
| Latency and RSS measured on a documented fixture | Partial: library-level fixture measured; interactive RSS not measured |

## Tests added

- `tests/test_schema_cache.cpp` — caching, invalidation, hit/miss accounting, and
  "navigating pages does not recount or re-describe the table".
- `tests/test_table_layout.cpp` — cell widths, code-point-safe truncation, and
  `plan_columns()` at 40/80/160 cells including "the selection stays visible".
- `tests/test_ui_keyboard.cpp` `[layout]` — wide table at three terminal sizes,
  sideways selection, tiny terminal, row scrolling, help overlay scrolling.
- `tests/test_query_service.cpp` `[budget]` — row budget, byte budget, DML
  unaffected.
- `tests/test_export_service.cpp` `[cancel]` — cancelled import commits nothing,
  cancelled export reports an incomplete file.
- `tests/test_performance_budget.cpp` `[perf]` — the budgets above.

Suite: 137 test cases / 727 assertions, green in the normal build and under
ASan/UBSan.

## Pointers

- `include/dbexplorer/services/schema_cache.hpp`, `src/services/schema_cache.cpp`
- `include/dbexplorer/services/cancellation.hpp`
- `include/dbexplorer/ui/table_layout.hpp`, `src/ui/table_layout.cpp`
- `include/dbexplorer/services/query_service.hpp` (`QueryLimits`),
  `src/services/query_service.cpp` (streaming execution)
- `include/dbexplorer/services/table_data_service.hpp` (`known_total_rows`)
- `src/ui/app.cpp` (`grid_plan`, `render_grid`, `render_help`, `render_inspector`)

## Open issues

1. **Cancellation is not reachable from the keyboard.** Imports and exports run
   synchronously inside the key handler, so no key can arrive while they run.
   Wiring a cancel key means moving the operation to a worker thread that owns the
   connection, with the UI polling the token — that is future work, not a
   half-measure to take now.
2. **Column widths are computed, not adjustable.** There is no manual width
   override per column yet; the planner derives widths from the data.
3. **The browser grid is not covered by the layout tests.** The snapshot exposes
   the results pane's column window; the browser grid uses the same planner but is
   driven by opening a table through the object list.
4. **The schema cache is per-process and never expires.** It is invalidated by DDL
   run through the app; a database changed by another process stays stale until
   `F5`.
5. **Query result paging is not implemented.** The budget bounds retention, but
   the results pane shows the retained rows as one page with no paging keys.
