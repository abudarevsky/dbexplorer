# Phase 1 — CMake project, SQLite connection, basic UI

## Scope delivered

- CMake build for library, application and tests.
- SQLite connection layer with RAII handles, prepared statements and bound
  parameters; a backend-independent `Database` interface so other engines can
  be added later.
- Schema inspection (tables/views, columns, keys, indexes, triggers, row counts).
- FTXUI application: structure sidebar, table data grid, status bar, adaptive
  terminal geometry, keyboard navigation.

## Architecture

```
include/dbexplorer/database/   SqlValue, ResultSet, Database (interface), SqliteDatabase
include/dbexplorer/models/     ObjectInfo, ColumnInfo, ForeignKeyInfo, TableSchema
include/dbexplorer/services/   SchemaService, TableDataService
include/dbexplorer/ui/         App (state + rendering + key handling)
src/                           mirrored implementation
tests/                         Catch2 unit tests (database/services only)
```

Key decisions:

1. **No FTXUI in the core library.** `dbexplorer_core` links only SQLite; the
   UI links the core. `Database` is a pure interface, `make_sqlite_database()`
   is the factory, so PostgreSQL/MySQL backends can slot in later.
2. **Every value passes through `SqlValue`**, a variant over the five SQLite
   storage classes. NULL stays distinct from an empty string all the way to the
   grid.
3. **Identifiers are quoted** (`SchemaService::quote_identifier`), values are
   always bound as parameters — no string concatenation of user data.
4. **No FTXUI child components/focus management.** One `Renderer` plus one
   `CatchEvent` wrapper owns the whole frame and all keys; scrolling is done
   explicitly, which keeps resizing behaviour predictable.
5. **Row counts and pages come from SQL** (`COUNT(*)`, `LIMIT/OFFSET`); the
   whole table is never materialised in memory.

## Build / run / test

```bash
cmake -S . -B build -DCMAKE_PREFIX_PATH=/usr/local
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/dbexplorer /path/to/db.sqlite
```

Notes for this machine:
- CMake was installed from the official universal tarball into
  `~/.local/tools/cmake-3.31.9-macos-universal` (Homebrew had no bottle).
- SQLite comes from the macOS SDK (`find_package(SQLite3)`).
- FTXUI 7.0.3 and nlohmann/json 3.12 from Homebrew. FTXUI 7 renamed
  `ScreenInteractive` to `ftxui::App` (`size()` → `dimx()/dimy()`) and moved
  its headers under `ftxui/component/`.
- Catch2 3.8.1 is vendored as an amalgamation (`third_party/catch2`), because
  Homebrew's catch2 formula depends on building CMake from source.

## Acceptance criteria

| Criterion | Status |
| --- | --- |
| CMake project builds on macOS x86_64 | met |
| SQLite connection (open/create, RAII, error handling) | met |
| Basic FTXUI application with sidebar, data grid, status bar | met |
| Database listing (tables and views, correct kind from `sqlite_master`) | met |
| Table listing in the sidebar | met |
| Basic data viewer (headers, row numbers, NULL rendering, paging data load) | met |
| Unit tests for database operations | met — 12 cases / 43 assertions |
| Real workflow: open a db, browse tables, select one, inspect contents | met |

## Open issues / notes for phase 2

- Sorting, filtering and schema inspection are not wired to the UI yet
  (the services already support sorting and filtering).
- Help overlay (`F1`) is a placeholder; full shortcut documentation lands in
  phase 2.
- `nlohmann_json` is linked but unused until the JSON export in phase 4.
- Grid column widths are recomputed per frame from the current page; with very
  wide tables a horizontal offset window will be needed.
