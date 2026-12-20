# DBExplorer

A terminal database browser for SQLite files, in the spirit of a lightweight
DBeaver / TablePlus. Keyboard driven, C++20, built on FTXUI, SQLite3,
nlohmann/json and Catch2.

```
dbexplorer ~/databases/application.db
dbexplorer new.db --readonly
```

## Features

- **Browser**: sidebar with tables, views, indexes and triggers; structure view
  with columns, types, primary keys, foreign keys, indexes, triggers and the
  original DDL.
- **Data grid**: row numbers, pagination, sorting, filtering, horizontal and
  vertical scrolling, distinct colours for NULL / numbers / strings / blobs,
  full-value inspection.
- **SQL editor**: multi-line buffer, script execution, execution time, affected
  row count, per-statement error reporting, query history persisted as JSON and
  an `EXPLAIN QUERY PLAN` viewer.
- **Editing**: insert rows, edit cells, delete rows — all inside one explicit
  transaction with commit / rollback and confirmations before destructive
  actions.
- **Transfer**: CSV and JSON export (page or whole table, streamed), CSV import.
- **Inspection**: database statistics and `PRAGMA integrity_check` in one panel.

## Build

Dependencies: CMake ≥ 3.20, a C++20 compiler, SQLite3, FTXUI and nlohmann/json
(`brew install ftxui nlohmann-json` on macOS). Catch2 is vendored in
`third_party/catch2`; see `docs/dependencies.md` for versions, licences and
platforms that have *not* been verified.

```bash
cmake --preset release          # or: debug, sanitize, core-only, no-tests
cmake --build --preset release -j
ctest --preset release --output-on-failure
./build/release/dbexplorer /path/to/database.db
```

Without CMake presets:

```bash
cmake -S . -B build -DCMAKE_PREFIX_PATH=/usr/local
cmake --build build -j
ctest --test-dir build --output-on-failure
```

Options (all `ON` unless stated):

| Option | Effect |
| --- | --- |
| `DBEXPLORER_BUILD_UI` | builds the FTXUI interface and the `dbexplorer` executable; `OFF` configures, builds and tests the core with no FTXUI installed |
| `DBEXPLORER_BUILD_TESTS` | builds the test executables (also gated by CMake's `BUILD_TESTING`) |
| `DBEXPLORER_SANITIZERS` | compiles with AddressSanitizer and UndefinedBehaviorSanitizer |

Tests are split to match: `dbexplorer_core_tests` links the core only,
`dbexplorer_ui_tests` needs FTXUI, and four `cli_*` tests run the executable to
check that `--help` succeeds without creating a database and that bad arguments
are refused.

## Command line

```
dbexplorer <database.db> [options]
  -r, --readonly, --read-only   open read-only
  -h, --help                    print usage and exit
  --                            treat everything after as a file name
```

Options are parsed before any database is opened, so `--help` never creates a
file. A missing or unknown argument exits with status 2 and prints usage.

## Keys

| Key | Action |
| --- | --- |
| `F1` | Help (lists every shortcut) |
| `F2` | SQL editor |
| `F3` | Table structure |
| `F4` | Edit the selected cell |
| `F5` | Refresh |
| `F6` | Switch pane (structure/data, SQL editor/results) |
| `F7` | Export the focused page or query result (CSV / JSON) |
| `F8` | Query history |
| `F9` | Database info and integrity check |
| `F10` / `q` | Quit |
| `Esc` | Back or cancel |
| arrows | Navigate |
| `Enter` | Inspect the full value of a cell |
| `PgUp` / `PgDn`, `Home` / `End` | Page and row movement |
| `Ctrl+Up/Down`, `Ctrl+Left/Right` | First/last page, scroll columns |
| `[` / `]` | Page size |
| `s` | Sort by the selected column |
| `Ctrl+F` | Filter |
| `Ctrl+E` | Execute SQL |
| `Ctrl+S` / `Ctrl+Z` | Commit / roll back pending changes |
| `n` / `d` | Insert row / delete row |
| `p` | Import CSV |

## Layout

```
include/dbexplorer/{database,models,services,ui}   public interfaces
src/database      SQLite backend behind the Database interface
src/services      schema inspection, data pages, queries, editing, transfer
src/ui            FTXUI application (the only FTXUI dependent code)
tests             Catch2 tests, including keyboard-level UI tests
docs              per-phase notes, build commands and acceptance criteria
```

Database logic never depends on FTXUI: `dbexplorer_core` links only SQLite and
json, so another backend can implement `database::Database` later.

See [docs/](docs/README.md) for the phase-by-phase notes.
