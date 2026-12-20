# Phase 4 — Data editing, transactions, CSV/JSON export

## Scope delivered

- Insert a row (`n`): a new row of NULLs is created inside a transaction.
- Edit a cell (`F4`): a prompt is pre-filled with the current value; an empty
  answer writes SQL NULL.
- Delete a row (`d` or `Del`): a confirmation dialog shows the row's first
  values before anything is deleted.
- Save (`Ctrl+S`) commits, `Ctrl+Z` asks before rolling everything back.
- Quitting with pending changes asks first: `y` commits, `n` discards, `Esc`
  cancels the quit. The destructor also rolls back a still-open transaction so a
  database is never left with a write lock.
- Export (`F7`): current page as CSV, current page as JSON, or the whole table
  as CSV, with an editable destination path.
- Import (`p`): CSV into the selected table, in one transaction, matching header
  names to real columns.
- Export is streamed: whole-table CSV is written in 500-row chunks so a large
  table is never materialised in memory.

## Design notes

- `DataEditor` owns the transaction lifecycle (`begin`/`commit`/`rollback`) and
  counts pending operations, which is what the status bar and the quit dialog
  use to warn the user. Edits are bound parameters; identifiers are quoted.
- Editing is only allowed when the table has a primary key. Without one, row
  identity would have to be guessed, and the app refuses with an explanation
  instead of updating an arbitrary row.
- `ExportService` keeps CSV parsing/generation local (RFC 4180 quoting) and uses
  nlohmann/json for JSON. NULL becomes an empty CSV field and JSON `null`.
  Bugs found and fixed while testing: embedded quotes were doubled twice, and
  `PRAGMA`-free assumptions about `index_list` (phase 2).
- CSV import keeps text as text unless the field is unambiguously numeric, so
  values such as `007` are not silently changed.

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
| Insert rows | met |
| Edit cells | met |
| Delete rows | met |
| Save changes | met (`Ctrl+S`) |
| Transaction management | met (explicit transaction per editing session) |
| Commit and rollback | met |
| Confirmation before destructive operations | met |
| CSV export | met |
| JSON export | met |
| CSV import | met |
| Tests | met — commit/rollback, update/delete, quoting, streaming, import |

## Notes for phase 5

- Indexes and triggers were still missing from the sidebar.
- No database level statistics or integrity check.
