# Phase 2 — Pagination, sorting, filtering, schema inspection

## Scope delivered

- Pagination: `PgUp`/`PgDn`, `Ctrl+Up`/`Ctrl+Down` (first/last page),
  `[` / `]` for page size (25/50/100/250/500), page indicator in the status bar.
- Sorting: `Enter` or `s` on the data pane cycles ascending → descending →
  none for the selected column; the sorted column is marked `^`/`v` in the
  header and reported in the status bar.
- Filtering: `Ctrl+F` opens an inline prompt; the filter is a case-insensitive
  `LIKE '%term%'` over every column, applied as bound parameters. Row counts and
  page indices refer to the filtered set.
- Schema inspection: `F3` opens a structure view with columns (type, PK position,
  NOT NULL, defaults), foreign keys with their actions, indexes with their
  columns, triggers with their events and the original `CREATE` statement.
- Help screen (`F1`) documenting every shortcut; it takes over the frame so it
  is never clipped.

## Design notes

- View state is a small state machine in `ui::App`: `Panel` (structure/data),
  `View` (browser/schema) and `Overlay` (none/help/filter). Key handling is
  split into `handle_browser_event`, `handle_schema_event` and
  `handle_filter_event` so each mode stays readable.
- Sorting and filtering are passed to `TableDataService` as a `PageRequest`;
  identifiers are quoted and values bound, so neither can inject SQL.
- The schema view caches its line count (`schema_line_count_`) to clamp
  scrolling correctly; `render_schema()` is therefore non-const.
- Bug found while testing: `PRAGMA index_list` returns five columns, not six —
  index details were silently dropped. Parsing now only relies on the three
  guaranteed columns.

## Build / run / test

```bash
cmake -S . -B build -DCMAKE_PREFIX_PATH=/usr/local
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/dbexplorer /path/to/db.sqlite
```

## Acceptance criteria

| Criterion | Status |
| --- | --- |
| Pagination without loading whole tables | met (LIMIT/OFFSET + COUNT) |
| Sorting by column | met |
| Filtering / searching | met |
| Schema inspection (columns, types, PK, FK, indexes, triggers, DDL) | met |
| Help screen documenting all shortcuts | met |
| Tests | met — 13 cases / 51 assertions |

## Open issues / notes for phase 3

- No SQL editor yet; `F2` is not bound.
- `Ctrl+F` filtering only matches text columns meaningfully because blobs and
  numbers are compared through SQLite's LIKE on their text form.
- The schema view re-queries indexes and triggers on every frame; cache them
  next to `table_schema_` if the database gets large.
