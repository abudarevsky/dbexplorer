# Phase 9 — exports are safe and honest about fidelity

Status: **implemented, verified**. Findings addressed: R08, R12 and the export
parts of R16.

## Architecture decisions

- **The database is never an export target.**
  `services::check_export_target()`
  (`include/dbexplorer/services/export_options.hpp`) refuses any target that
  resolves to the open database file or one of its sidecars (`-journal`, `-wal`,
  `-shm`). Comparison uses `std::filesystem::equivalent` first, so a symlink or
  hard link to the database is recognised as the same file, and falls back to
  `weakly_canonical` when the target does not exist yet. The check runs before a
  single byte is written, so a refused export cannot modify anything.
- **Overwrites are confirmed, not assumed.** An existing target is refused with
  "confirm to overwrite it" unless `ExportOptions::overwrite_existing` is set.
  The UI recognises that one warning, opens the confirmation dialog
  (`ConfirmAction::OverwriteExport`) and replays the export with permission only
  after the user accepts. Declining leaves the file untouched.
- **Writes are atomic.** `AtomicOutput` (in `src/services/export_service.cpp`)
  writes to a temporary sibling `<target>.dbexplorer-tmp-<pid>-<n>`, checks the
  stream after every write and after flush/close, and only then `rename`s the
  file into place. Any failure removes the temporary file and leaves the old
  destination intact; the destructor is a safety net so an early return cannot
  leave debris either.
- **Fidelity is stated, not implied.**
  - CSV has no type information: NULL and empty text are both empty fields,
    REALs are written with `std::to_chars` (shortest representation that reads
    back as the same double) and BLOBs as the SQLite literal `x'<hex>'`, which a
    SQLite reader can turn back into the original bytes.
  - JSON keeps types: NULL is `null`, REALs are emitted from the round-trip
    text, and BLOBs become `{"$dbexplorer_blob_hex": "<hex>"}` — a documented,
    reversible encoding instead of the old `"<BLOB n bytes>"` placeholder.
  - Duplicate column labels are **refused** in JSON rather than silently
    collapsed into one key; CSV keeps both columns and still works.
- **One scan per export.** `Database::scan()`
  (`include/dbexplorer/database/row_cursor.hpp`) returns a lazy `RowCursor` that
  owns its prepared statement. `ExportService::table_to_csv()` opens one
  `SessionOwner::Export` transaction, prepares `SELECT * FROM <table>` **once**
  and streams rows into a 64 KiB buffer, so there is no `COUNT(*)`, no schema
  lookup and no re-read per chunk, and memory stays bounded by the buffer.
  `SqliteDatabase::execute()` is now implemented on top of `scan()`, so the
  materialising and streaming paths cannot diverge.
- **Read-only exports use a deferred transaction.** `TransactionSession::begin()`
  takes `read_only`, which issues `BEGIN DEFERRED`: the export gets a consistent
  snapshot without taking the write lock away from other connections.

## Code / test pointers

- `src/services/export_options.cpp`,
  `include/dbexplorer/services/export_options.hpp`
- `src/services/export_service.cpp` (`write_csv`, `write_json`, `table_to_csv`,
  `AtomicOutput`), `include/dbexplorer/services/export_service.hpp`
- `src/database/row_cursor.cpp`, `include/dbexplorer/database/row_cursor.hpp`
- `src/database/sqlite_database.cpp` (`scan`, `ScanCursor`, `execute`)
- `src/database/transaction.cpp` (`begin(owner, read_only)`)
- `src/ui/app.cpp` (`run_export_to`, `ConfirmAction::OverwriteExport`)
- `tests/test_export_service.cpp` (safety, fidelity, cursor and snapshot cases)

## Build / run / test

```bash
cmake -S . -B build -DCMAKE_PREFIX_PATH=/usr/local
cmake --build build -j
ctest --test-dir build --output-on-failure      # 99 test cases, 438 assertions
./build/dbexplorer path/to/database.db

# sanitizer gate
cmake -S . -B build/sanitize -DCMAKE_PREFIX_PATH=/usr/local -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build/sanitize -j && ctest --test-dir build/sanitize --output-on-failure
```

Both gates pass; the suite runs clean under ASan/UBSan.

## Acceptance criteria

| Criterion | Status |
| --- | --- |
| Exporting to the database or its aliases is refused without modifying any bytes | Done — the database path, `-journal`/`-wal`/`-shm` and a symlink alias are all refused; the file's bytes are unchanged in the test |
| Declining an overwrite preserves the target | Done — the service refuses and the UI's decline path only reports that the export was cancelled |
| A simulated write failure never reports success or replaces the destination | Done — a read-only directory makes the temporary open fail; the old file survives and no temporary file is left behind |
| Tests cover duplicate labels, binary payloads, high-precision REALs, empty tables and format limits | Done |
| Export status helpers agree with outcomes | Done — `failed()` is exactly "there were warnings", checked for both a good and a refused export |
| A multi-batch export has no repeated count query | Done — a counting `Database` wrapper proves one `SELECT *`, zero `COUNT(` and zero `sqlite_` statements |
| Each snapshot row is emitted once under a concurrent writer | Done — the deferred-transaction snapshot is verified directly: a scan inside the transaction does not see a row another connection commits meanwhile |
| Temporary output is removed on failure | Done — asserted by listing the directory after a failed export |

## Open issues

1. The overwrite confirmation is triggered by matching one warning string inside
   the UI. A structured reason enum on `TransferResult` would be sturdier.
2. Exports are refused while a grid-edit transaction is open (the export session
   cannot join another owner's transaction). Acceptable, but the message could
   say what to do instead.
3. CSV BLOB values use SQLite literal syntax that a generic CSV reader will show
   as text; documented, but a companion `.sql` export would round-trip better.
4. The temporary file name is not randomised beyond pid and a per-process
   counter, so two concurrent processes exporting the same target could still
   collide; single-instance use makes this moot for now.
