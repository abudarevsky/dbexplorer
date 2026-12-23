# Phase 7 — Harden the SQLite boundary and value fidelity

Status: **implemented, verified**. Findings addressed: R03, R09, R10.

## Architecture decisions

- **One close path.** `SqliteDatabase::close()` releases the `unique_ptr`, whose
  deleter is the single owner that calls `sqlite3_close_v2`; repeated closes and
  the destructor are no-ops, and a moved-from object never touches the handle.
- **Literal paths, explicit flags.** Read-only opens use `SQLITE_OPEN_READONLY`
  on the literal filesystem path instead of a synthesised `file:...?mode=ro` URI.
  URI construction needed every reserved character (`#`, `?`, `%`, spaces)
  escaped; getting that wrong silently opens a different database. `SQLITE_OPEN_CREATE`
  is only set for writable opens, so a read-only open can never create a file.
- **Extended result codes are enabled on open.** SQLite only reports
  `SQLITE_CONSTRAINT_UNIQUE`, `SQLITE_BUSY_SNAPSHOT`, … when asked; without
  `sqlite3_extended_result_codes(handle, 1)` every constraint failure collapsed to
  `SQLITE_CONSTRAINT`. `DatabaseError` keeps the code as seen and exposes
  `primary_code()`; `name_for()` prefers the exact extended name, otherwise
  reports `SQLITE_BUSY (extended 2309)`, and unknown codes stay visible as
  `SQLITE_CODE_<n>`.
- **Single-statement API is enforced.** Blank or comment-only SQL is a clear
  `DatabaseError` (not a silent no-op), trailing `;` and comments are accepted,
  and any executable SQL after the statement is rejected rather than dropped.
  Parameter counts must match exactly (`SQLITE_MISMATCH`), and every
  `sqlite3_bind_*` return code is checked.
- **Value fidelity.** TEXT is read with an explicit byte length (embedded NULs
  and non-ASCII survive), an empty BLOB is bound through a real zero-length
  pointer — SQLite maps a NULL payload pointer to SQL NULL, so empty BLOBs used
  to be stored as NULL — and float→integer conversion checks finiteness, range
  and integrality before casting.
- **PRAGMA setup is checked**: if `foreign_keys` or `busy_timeout` cannot run, the
  handle is closed and the failure propagates instead of leaving a half-configured
  connection.

## Code / test pointers

- `src/database/sqlite_database.cpp` (open/close/execute/bind/column reading)
- `src/database/sql_value.cpp` (guarded conversions),
  `src/database/database_error.cpp` (name tables built from SQLite constants)
- `tests/test_sqlite_boundary.cpp`: round trips, parameter counts, lifecycle and
  move invariants, blank/trailing SQL, read-only opens on awkward paths,
  numeric guards, extended-code diagnostics, BUSY from a second writer.

## Commands

```bash
export PATH="$HOME/.local/tools/cmake-3.31.9-macos-universal/CMake.app/Contents/bin:$PATH"
cmake -S . -B build -DCMAKE_PREFIX_PATH=/usr/local
cmake --build build -j
ctest --test-dir build --output-on-failure     # 71 test cases, 324 assertions
./build/dbexplorer_tests   # historical: that target no longer exists; see docs/development.md

cmake -S . -B build/sanitize -DCMAKE_PREFIX_PATH=/usr/local -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build/sanitize -j
ctest --test-dir build/sanitize --output-on-failure    # passed, same suite
```

Also re-checked by hand on `examples/make_demo.sh` output copied to a directory
with a space and a file name containing `#`, `?` and `%`, opened with
`--readonly`.

## Acceptance criteria

| Criterion | Status |
| --- | --- |
| Round trips preserve NULL, empty text, empty/nonempty BLOBs, embedded NUL, int64 boundaries, non-ASCII | met |
| Too many/few parameters, closed connection, trailing SQL, failed opens have deterministic outcomes | met |
| Boundary and non-finite numeric conversions are safe | met (no UB, guarded casts) |
| Read-only opens work on relative/absolute paths with spaces, `#`, `?`, `%`, refuse writes, never create a missing database | met |
| Lifecycle and numeric tests pass under ASan/UBSan as well as the normal gate | met |
| Diagnostic tests cover BUSY, LOCKED and extended constraint failures | met for BUSY and both constraint cases; LOCKED is covered by name lookup only — a real `SQLITE_LOCKED` needs shared-cache mode, which this application does not use |

## Open issues

1. `SQLITE_LOCKED` is only tested through `name_for()`; producing it needs
   shared-cache connections that DBExplorer never opens.
2. The single-statement rule rejects multi-statement scripts on purpose. The SQL
   editor already splits statements before calling `execute`, so browsing is
   unaffected; a scripted multi-statement run stays future work (Phase 10).
