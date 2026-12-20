# Phase 6 — Contain unsafe mutations and preserve pending work

Status: **implemented, verified**. Findings addressed: R01, R02, R13, R14.

## Architecture decisions

- **Row identity is the whole primary key.** `services::RowIdentity` carries every
  key component in declared PK order; `DataEditor::row_identity()` returns
  `std::nullopt` when the table has no primary key or a key component may be NULL
  without a covering UNIQUE index. The "first INTEGER column" guess is gone.
- **Exactly-one-row rule inside a savepoint.** Every mutation runs in a
  `database::SavepointScope` and requires `changes() == 1`; otherwise it is rolled
  back before the error is reported, so earlier pending edits survive. Key edits
  re-verify uniqueness of the new key.
- **Transaction ownership is explicit.** `database::TransactionSession` opens a
  transaction only when the connection has none, tags it with a `SessionOwner` and
  refuses a second owner. `Database::in_transaction()` reports real backend state
  (`sqlite3_get_autocommit`), so a COMMIT that rolled itself back is not
  misreported. A session only ever touches a transaction it owns.
- **SQL and CSV import are refused while a grid edit transaction is open**
  (`App::grid_transaction_blocks`, `TransactionSession` in
  `ExportService::csv_to_table`). Coordinated multi-owner transactions remain
  future work; refusing is the safe interim rule.
- **Cleanup is nonthrowing:** `App::~App` calls `DataEditor::discard_pending()`,
  and the savepoint/session destructors swallow backend errors.
- **One editable-text model.** `services::TextBuffer` is UTF-8 aware; the SQL
  editor, filter prompt and text prompts each own one, so the filter's Backspace
  can no longer erase from `sql_buffer_`. Cursor movement never splits a
  character. Phase 10 extends this seam.
- **Quit goes through the screen.** `handle_event` dispatches and then calls
  `maybe_exit()` once, so the confirmation dialog is covered too. `y` exits only
  after a successful commit, `n` only after a successful rollback, Escape cancels.

## Code / test pointers

- `src/database/transaction.cpp`, `include/dbexplorer/database/transaction.hpp`
- `src/services/data_editor.cpp`, `src/services/text_buffer.cpp`
- `src/services/schema_service.cpp` (`WITHOUT ROWID`, `has_unique_index_on`),
  `src/database/sqlite_database.cpp` (`in_transaction`)
- `src/ui/app.cpp`: `maybe_exit`, `grid_transaction_blocks`, identity capture in
  `delete_selected_row`, guards in `execute_query`/`import_csv`
- Tests: `tests/test_row_identity.cpp`, `tests/test_transaction.cpp`,
  `tests/test_text_buffer.cpp`, `tests/test_export_service.cpp` (import
  ownership), `tests/test_fixture.hpp` (RAII unique temporary databases).

## Commands

```bash
export PATH="$HOME/.local/tools/cmake-3.31.9-macos-universal/CMake.app/Contents/bin:$PATH"
cmake -S . -B build -DCMAKE_PREFIX_PATH=/usr/local
cmake --build build -j
ctest --test-dir build --output-on-failure     # 62 test cases, 216 assertions
./build/dbexplorer_tests

# sanitizer configuration (documented here, required from Phase 7 on)
cmake -S . -B build/sanitize -DCMAKE_PREFIX_PATH=/usr/local -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build/sanitize -j
ctest --test-dir build/sanitize --output-on-failure    # passed
```

UI exercised on `./examples/make_demo.sh <tmp>/demo.db` through a pty driver
(100x30): open table, edit a cell (F4) and commit to the file, quit with an empty
transaction, Ctrl+C.

## Acceptance criteria

| Criterion | Status |
| --- | --- |
| Composite-key and duplicate-unkeyed fixtures never change more than the chosen row; unsupported identity refused | met |
| Edit A, fail insert of B, then commit: A survives; rollback restores the original | met |
| Missing/ambiguous target leaves no mutation behind | met (savepoint + `changes() == 1`) |
| Failure on a locked database, failed COMMIT or deferred-FK error leaves the transaction usable or explicitly rolled back; `has_pending_changes()` agrees with the backend; cleanup does not throw | met (see open issues for the locked-database fixture) |
| `sqlite3` confirms one row changed and earlier pending edits survive | met via unit tests; manual check on the demo database |
| SQL execution and CSV import cannot join the grid's transaction | met |
| Filter Backspace does not touch `sql_buffer_`; cursor and caret agree across multibyte characters | met (`tests/test_text_buffer.cpp`, character-based rendering in `render_editor`) |
| A rejected COMMIT does not exit; a confirmed save/rollback does; Ctrl+C and EOF behave consistently | partly met — see open issues |
| Temporary-database fixtures do not leave files, descriptors or open handles between tests | met (`tests/test_fixture.hpp` removes the file, `-wal`, `-shm`, `-journal`; closes the connection) |
| No global mutable state introduced | met (only an atomic counter for unique test file names) |
| Documented sanitizer configuration passes on this platform | met |

## Open issues

1. **Ctrl+C is delivered as SIGINT, not as an FTXUI event.** Observed: the
   process exits with signal 2 before `Event::Custom("\x03")` handling can run,
   so the confirmation dialog is skipped. No committed data is at risk and SQLite
   rolls the open transaction back at process death, but pending edits are lost
   silently. Fixing it needs a signal-safe path into the UI loop; deferred rather
   than papered over, and F10/`q` remain the supported quit keys.
2. **The locked-database acceptance case is covered only by the session and
   savepoint unit tests.** Creating a real `SQLITE_BUSY` fixture needs a second
   writer plus a short `busy_timeout`, which belongs with the Phase 12 test
   hardening pass.
3. **Deferred foreign keys.** A failed COMMIT keeps the transaction open and the
   work pending (the UI reports it and offers the dialog again); deferring the
   foreign-key check to COMMIT is Phase 8 work.
