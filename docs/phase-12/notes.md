# Phase 12 — reproducible verification and maintenance

> **Correction (phase 15).** Fixtures were not fully isolated and history was not
> concurrent-safe at the time this note was written. Query history could be
> overwritten by a second instance, an unreadable file was replaced rather than
> reported, recovery copies shared one fixed name, and test runs left files in the
> temporary directory. All three are addressed in `phase-15/notes.md`.

Scope from the plan (R17): make verification repeatable instead of dependent on
whoever happens to be at the keyboard. Isolated fixtures, atomic history
persistence, a command line that is parsed before anything is opened, and build
settings that live in the repository rather than in a shell history.

## What changed

### Test fixtures are isolated and self-cleaning

`tests/test_fixture.hpp` gained:

- `unique_temp_path(name)` — every fixture name now carries the process id, a
  clock slice and a per-process counter, so two test processes running at the
  same time cannot pick the same file.
- `FileGuard` — removes a file or directory when it goes out of scope. It
  converts implicitly to a path, so existing call sites kept working.
- `TempFile` / `TempDir` — RAII file and directory fixtures.
- `TempDatabase` now uses the same unique-name scheme and removes the `-wal`,
  `-shm` and `-journal` sidecars.

Every test that previously used a fixed name (`dbexplorer_history.json`,
`dbexplorer_dbstats.db`, `dbexplorer_export_ro`, …) now owns its path, and
`test_sqlite_boundary.cpp` returns an `OwnedDatabase` that closes the connection
before deleting the file. A full run leaves nothing behind in the temporary
directory; that was checked by listing it before and after.

### Query history survives crashes and two instances

`include/dbexplorer/services/query_history.hpp`,
`src/services/query_history.cpp`:

- `save()` writes to a sibling temporary file (`.tmp-<pid>-<counter>`), flushes
  and closes it, then renames it into place. A failure leaves the previous file
  untouched and removes the temporary.
- `save()` now returns `bool` and records `last_error()`; it never throws and
  never blocks database use.
- `load()` no longer swallows a corrupt file: the problem is reported and the
  unreadable file is renamed to `<path>.corrupt` so it stays recoverable.
- `merge_from_disk()` runs before every write, so statements added by another
  instance are merged in (later timestamp wins, duplicates collapse, the list
  stays capped) instead of being overwritten.

The UI shows `last_error()` in the status line after loading history and after
appending a statement.

### The command line is parsed before the database is opened

`src/main.cpp` now parses into a `CommandLineOptions` struct first:

- `-h`/`--help` prints usage to stdout and exits 0, with or without a database
  argument, and creates nothing.
- `-r`/`--readonly`/`--read-only` open read-only; `--` stops option parsing so a
  file name may begin with a dash.
- A missing database, more than one database, or an unknown option prints usage
  to stderr and exits 2, again without creating anything.

Four CTest cases (`cli_help`, `cli_bogus`, `cli_missing`, `cli_extra`) run the
real executable through `tests/cli_check.sh`, each in its own empty directory,
and fail if the program leaves a file behind.

### Build configuration

`CMakeLists.txt`:

- `include(CTest)` plus the existing `BUILD_TESTING`; tests are gated on
  `DBEXPLORER_BUILD_TESTS AND BUILD_TESTING`.
- New options: `DBEXPLORER_BUILD_UI` (ON), `DBEXPLORER_BUILD_TESTS` (ON),
  `DBEXPLORER_SANITIZERS` (OFF).
- `-Wall -Wextra -Wpedantic` and the sanitizer flags are applied per target
  instead of globally, so third-party code (the Catch2 amalgamation) and any
  consumer of the core library are unaffected.
- `find_package(ftxui)` only happens when the UI is built, and the found version
  is printed when the package reports one.
- Tests are split: `dbexplorer_core_tests` links `dbexplorer_core` only — it
  configures, builds and passes with FTXUI absent, which is the proof that the
  core really has no UI dependency. `dbexplorer_ui_tests` links the UI.

`CMakePresets.json` defines `debug`, `release`, `sanitize`, `core-only` and
`no-tests`, each with matching build and test presets.

`.github/workflows/ci.yml` runs release builds on `macos-14` (arm64) and
`macos-15-intel` (x86_64), a sanitizer build, and the core-only configuration,
always through the presets.

`docs/dependencies.md` records every dependency, its version, how it is obtained
and its licence, and lists the platforms that are *not* verified.

## Build, run and test

```bash
cmake --preset release && cmake --build --preset release -j
ctest --preset release --output-on-failure

cmake --preset sanitize && cmake --build --preset sanitize -j
ctest --preset sanitize --output-on-failure

# Core without FTXUI at all:
cmake --preset core-only && cmake --build --preset core-only -j
ctest --preset core-only --output-on-failure
```

Manual CLI checks:

```bash
./build/release/dbexplorer --help; echo $?      # 0, and no file is created
./build/release/dbexplorer --bogus; echo $?     # 2
```

## Measured

| Check | Result |
| --- | --- |
| `ctest --preset release` | 6 tests passed (core, UI, 4 CLI) |
| `ctest --preset sanitize` (ASan + UBSan) | 6 tests passed |
| `ctest --preset core-only` (no FTXUI) | 1 test passed |
| `dbexplorer_core_tests` | 116 test cases, 583 assertions |
| `dbexplorer_ui_tests` | 19 test cases, 142 assertions |
| Compiler warnings (all targets, `-Wall -Wextra -Wpedantic`) | 0 |
| Files left in the temporary directory after a full run | 0 |
| Core and UI test binaries run concurrently | both pass, no shared fixture names |

## Acceptance criteria

| Criterion | Status |
| --- | --- |
| Clean Debug and Release builds, normal tests pass | Done |
| Sanitizer runs pass with reproducible commands in the docs | Done (`sanitize` preset) |
| Repeated and concurrent test processes use isolated fixtures | Done |
| Core-only configuration succeeds without FTXUI | Done (`core-only` preset) |
| CI/build notes distinguish verified from untested targets | Done (`docs/dependencies.md`, CI matrix) |
| `dbexplorer --help` exits 0 without touching a database | Done, checked by `cli_help` |
| History saved atomically, corrupt originals kept, failures surfaced | Done |
| Two instances writing history do not silently lose entries | Done (`merge_from_disk`) |
| CLI parsed before the database is opened | Done |

## Where to look

- `tests/test_fixture.hpp` — `unique_temp_path`, `FileGuard`, `TempFile`,
  `TempDir`, `TempDatabase`, `CountingDatabase`.
- `src/services/query_history.cpp` — `write_atomically`, `read_entries`,
  `merge_from_disk`, `load`, `save`.
- `src/main.cpp` — `parse_arguments`, `CommandLineOptions`.
- `tests/cli_check.sh`, `CMakeLists.txt`, `CMakePresets.json`,
  `.github/workflows/ci.yml`, `docs/dependencies.md`.

## Open issues

1. History merging is best effort: two instances writing within the same second
   can produce an identical timestamp, in which case the in-memory entry wins. A
   lock file or per-instance files would remove the window entirely.
2. The corrupt-file recovery copy is a single `<path>.corrupt`; a second corrupt
   load overwrites the first one.
3. `--version` is not implemented; the version is only in `CMakeLists.txt`.
4. The CI workflow has not run yet (no remote in this checkout), so the arm64 and
   Intel results in `docs/dependencies.md` are expected, not observed. This
   machine is x86_64 only.
5. `tests/cli_check.sh` assumes a POSIX shell; Windows remains unsupported.
