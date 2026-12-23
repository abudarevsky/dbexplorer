# Phase 8 — CSV import is validated and atomic

Status: **implemented, verified**. Findings addressed: R04, R05, R06.

## Architecture decisions

- **One CSV parser.** `services::CsvRecordReader`
  (`include/dbexplorer/services/csv_record.hpp`) reads *logical* records from a
  stream: CRLF/LF/CR endings, newlines inside quoted fields, doubled quotes, a
  final record without a newline, blank lines skipped. Malformed quoting is
  reported with a record **and field** position; record and field sizes are
  bounded by `CsvReadOptions`. `parse_csv_line()` is now a thin wrapper over the
  same reader, so there is no second, weaker parser to drift.
- **Read failures are not EOF.** A stream in a failed state raises
  `CsvError::Kind::ReadFailure`; the import reports it instead of importing a
  truncated file.
- **Header validation before any mutation.** Every header field must name an
  existing column; unknown and duplicated names are rejected (no guessing, no
  shifting of later values). The source-index → destination-column mapping is
  kept explicitly, so reordered headers map correctly.
- **No type inference.** Every field is bound as text and SQLite's own declared
  affinity applies, so `007`, `1-2` and 23-digit integers keep their exact
  spelling in TEXT columns and follow documented SQLite rules elsewhere (a value
  too large for INTEGER becomes REAL — never a silent `0`).
  `CsvImportOptions::empty_field` makes the NULL/empty-text policy explicit;
  the default `AsNull` matches what the exporter writes for NULL.
- **All-or-nothing.** The import owns a `TransactionSession` tagged
  `SessionOwner::CsvImport`; parse, width, constraint, read and commit failures
  all roll the file back. `TransferResult` separates `rows_attempted` from
  `rows` (committed), and `failed()` now means "there were warnings" instead of
  the inverted test it had. Pending grid edits are refused before mutation
  rather than joined.
- **Width is strict.** A record whose field count differs from the header is
  rejected with its line number; the file is not imported.

## Code / test pointers

- `src/services/csv_record.cpp`, `include/dbexplorer/services/csv_record.hpp`
- `src/services/export_service.cpp` (`csv_to_table`),
  `include/dbexplorer/services/export_service.hpp` (`CsvImportOptions`,
  `TransferResult`)
- `src/ui/app.cpp` (`App::import_csv` reports attempted rows on rollback)
- Tests: `tests/test_csv_record.cpp`, `tests/test_export_service.cpp`
  (reordered/duplicate headers, multiline fields, affinity, empty-field policy,
  duplicate rollback, ragged record, malformed record, truncated file, pending
  edits).

## Commands

```bash
export PATH="$HOME/.local/tools/cmake-3.31.9-macos-universal/CMake.app/Contents/bin:$PATH"
cmake -S . -B build -DCMAKE_PREFIX_PATH=/usr/local
cmake --build build -j
ctest --test-dir build --output-on-failure     # 89 test cases, 389 assertions
./build/dbexplorer_tests   # historical: that target no longer exists; see docs/development.md
# sanitizer gate
cmake --build build/sanitize -j && ctest --test-dir build/sanitize --output-on-failure
```

## Acceptance criteria

| Criterion | Status |
| --- | --- |
| `unknown,value` rejected before mutation; reordered valid headers map correctly | met |
| Multiline quoted fields import as one value | met |
| TEXT fields `007`, huge integers and `1-2` preserved exactly | met |
| Empty text, NULL policy, non-ASCII, CRLF and invalid records covered | met (non-ASCII and CRLF in the reader tests, policy in the import tests) |
| valid/duplicate/valid commits zero rows | met |
| Existing edits preserved or import refused before mutation | met (refused, `TransactionSession`) |
| No lock remains after any failure | met (`in_transaction()` is false and writes work after every failure path) |
| A source read error cannot look like successful EOF | met (`CsvError::Kind::ReadFailure`, plus the bad-stream check after the loop) |

## Open issues

1. The import is not cancellable from the UI yet; the option hook for that will
   come with the Phase 10 SQL editor work if it is wanted.
2. Column matching is exact and case sensitive. A case-insensitive fallback is a
   product decision, not a defect fix, so it was not added silently.
3. Imports go through per-row `INSERT`s inside one transaction. A large file is
   therefore slower than a bulk API would be; correctness first, throughput is
   not part of this phase.
