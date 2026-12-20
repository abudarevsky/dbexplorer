# Phase 5 — Polish: objects, statistics, inspection, tests, docs

## Scope delivered

- The sidebar now lists **all** objects (tables, views, indexes, triggers) via
  `SchemaService::list_all_objects()`. Selecting an index or trigger shows its
  original `CREATE` statement instead of a data grid.
- Database information panel (`F9`): file path and size, page size, page count,
  free pages, object counts, foreign key count, rows per table and the result of
  `PRAGMA integrity_check` (green `OK`, or the first problem in red).
- Full value inspection (`Enter` in the data pane) shows the untruncated value of
  the selected cell, so truncation never hides data.
- Horizontal column scrolling with `Ctrl+Left`/`Ctrl+Right`; moving the column
  selection keeps the selection inside the visible window.
- Help screen documents every shortcut, including the new ones.
- Documentation consolidated under `docs/` (one folder per phase).

## Design notes

- `DatabaseService::collect()` gathers statistics with PRAGMA statements and the
  system tables; per-table failures are tolerated so one broken table cannot
  break the panel.
- Views stayed in the data-bearing branch (they can be queried), while indexes
  and triggers render their definition — no fake row count for them.
- The value inspector reuses the overlay machinery rather than adding a new
  focus mode, which keeps key handling in one place.

## Build / run / test

```bash
cmake -S . -B build -DCMAKE_PREFIX_PATH=/usr/local
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/dbexplorer /path/to/database.db
```

Test suite: 38 cases / 129 assertions covering SQL values, schema inspection,
pagination, SQL splitting, query execution, history, data editing, export/import
and database statistics.

## Acceptance criteria

| Criterion | Status |
| --- | --- |
| List tables, views, indexes, triggers | met |
| Database statistics | met |
| Integrity check | met |
| Full-value inspection | met |
| Horizontal scrolling | met |
| Column width adjustment | partial — columns auto-fit and are capped at 48 characters; no manual resize key |
| Create new databases | met — a missing file is created on open (see `src/main.cpp`); tables are created in the SQL editor |
| Foreign key / index inspection | met (phase 2 schema view) |
| Query plan viewer | met |
| Documentation | met |

- Read-only mode (`--readonly`) now blocks every destructive action and says so
  in the status bar instead of opening a dialog that could only fail.

## Known limitations

- CSV import does not create tables; it only maps into an existing table.
- Cell editing writes the typed text as TEXT; there is no typed value picker yet,
  so numeric columns rely on SQLite's type affinity to convert.
- Very wide tables clip columns instead of showing a scroll bar hint.
