# Phase 14 — transfer safety, cardinality and error handling

Scope: L05, L06, L12, L13 — the CSV/JSON export and CSV import guarantees that
were still incomplete after phase 9/11.

## Task 14.1 — canonical protection, exclusive temporary output, publication guard (L05)

### Current behavior

- `export_guard_paths()` (new, in `export_options`) lists every path an export may
  not replace: the database file **and its canonical (symlink resolved) name**, each
  with the `-journal`, `-wal`, `-shm` and `-journal-journal` suffixes, plus the
  caller's protected paths. `alias.db -> real.db` in WAL mode makes SQLite create
  `real.db-wal`; the old code only guarded the suffixes of the supplied path and
  allowed an export over the real WAL. Sidecars are protected before they exist.
- `AtomicOutput::open()` creates the temporary file with
  `open(O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC)` and tries the next name if it is taken,
  so a pre-existing or pre-created file is never truncated.
- Publication moved into `publish_output()` (`export_options`), used by every export:
  - it re-checks the target against the guard paths **at the publication boundary**,
    because an export can run for a long time and the target may have been swapped
    for a link to the database meanwhile;
  - without overwrite permission it `link()`s instead of `rename()`ing, so a target
    that appeared during the export is refused ("it appeared while the export was
    running") instead of replaced.
- **One cancellation contract.** A cancelled export publishes nothing: the temporary
  output is removed and the target keeps its previous content. The result still
  reports how many rows had been read. Previously the partial file was kept and
  described as "incomplete".

### Regressions

`tests/test_export_service.cpp`: `A cancelled export publishes nothing and leaves
the old file`, `A cancelled export over no target leaves no file behind`, `A symlinked
database protects the sidecars of the real file`, `Publication refuses a target that
appeared during the export`, `Publication refuses a forbidden target even with
permission`. The pre-existing cancellation case was renamed to match the new
contract.

## Task 14.2 — one-column CSV round trip (L06)

The CSV writer emitted nothing for an empty value, so a one-column table holding
`[NULL, '', 'x']` produced two blank lines, the reader skipped them as "not a
record", and the import brought back one row instead of three.

- A record whose only field is empty is now written quoted (`""`), which the
  reader parses as one empty field instead of skipping the line.
- Wider records keep their unquoted empty fields (`,x`): only a line that would
  otherwise be blank needs quoting.
- Both writers (the page export and the streamed table export) go through one
  `csv_record_line()` helper, so they cannot drift apart.

Remaining ambiguity, documented rather than solved: CSV has no way to tell NULL
from the empty string, so both import as NULL under the default empty-field
policy. Rows no longer disappear; the value distinction is a property of the
format. A blank line is still not a record — that is what makes the quoting
above necessary.

## Task 14.3 — CSV bounds, source positions and attempted counts (L13)

### Bounds cover every consumed byte

`csv_record.cpp` counted only payload bytes when appending, so a record of 4096
commas was accepted as 4097 fields under a 16-byte limit. Now every byte the
reader consumes for a record is charged to `max_record_bytes` — delimiters,
quote characters and newlines inside a quoted field included — and a new
`CsvReadOptions::max_fields` bounds the field vector itself. Field-overflow and
record-overflow messages are separate and keep their record/field positions.

### Source positions survive a skipped column

With `allow_missing_columns`, unknown headers were dropped and row width was
compared against the *matched* column count, so a correctly shaped record
(`unknown,value` header, `WRONG,RIGHT` row) was rejected as ragged. The reader
now keeps a per-source-position mapping (`sources`, with `nullopt` for a skipped
column), width is validated against the full source header, and each value is
bound to the column its position names. Strict rejection of unknown columns stays
the default.

### Attempted counts and statement reuse

- `rows_attempted` is incremented when a record is accepted for insertion, before
  the insert runs, so a file whose second record violates a constraint reports two
  attempted records and zero committed — not one and zero.
- The import prepares its `INSERT` once through the new `Database::prepare()` and
  rebinds it per record; previously every record recompiled the same statement.

### New database API: prepared statements

`PreparedStatement` (`include/dbexplorer/database/prepared_statement.hpp`) is
prepared once and `run()`s with a new parameter set. Every run resets and clears
bindings first, so no value from the previous record can survive, and a failed
step leaves the statement usable. `SqliteDatabase::prepare()` applies the same
single-statement rules as `execute()`; a trailing `;` or comment is fine.

One bug fixed on the way: the shared single-statement check takes SQLite's
"first unused character" pointer, which is **null** when the whole text was
consumed. Passing it straight into a `std::string_view` parameter called
`strlen(nullptr)` and crashed the database-statistics test; the parameter is now a
`const char*` that is checked before the view is built.

### Structured overwrite refusal

`TransferResult::overwrite_requested` says whether an export stopped only because
the target exists and no overwrite was authorized. The UI asks for confirmation
from that field instead of searching the status text for "confirm to overwrite",
so a message that merely reads similarly can never become a confirmation the
user could accept.

## Task 14.4 — JSON export fails as a transfer, not an exception (L12)

`write_json()` used to parse the text of `format_double()` back into JSON, and
`format_double()` writes `inf` / `-inf` / `nan` for values JSON has no room for.
`SELECT 1e999` therefore threw `nlohmann::json::parse_error` out of a service that
the UI only guards with `catch (DatabaseError)`. Invalid UTF-8 in a TEXT column
could throw the same way from `dump()`.

- A nonfinite REAL stops the export before anything is written, naming the row and
  the column ("Row 2, column 'v' holds infinity, which JSON cannot represent;
  nothing was written"). It is never silently rewritten as NULL — that would change
  the data — and never published as a file a reader could not parse.
- TEXT is validated as UTF-8 before serialising; a value that is not valid UTF-8
  fails the same way and the message says CSV keeps the bytes.
- `dump()` is wrapped as well, so anything the library still refuses becomes a
  normal failed transfer instead of an exception crossing the UI boundary.
- CSV is unaffected: it writes the value's text and has no number format to
  violate, so `inf` survives there.

The validator rejects over long encodings, surrogates, truncated sequences and
anything beyond U+10FFFF; `café`, `中文` and combining marks still export normally.

## Task 14.5 — phase gate

All four presets build and pass: `debug` 6/6, `release` 6/6, `sanitize` 6/6,
`core-only` 1/1. Core tests: **145 cases / 717 assertions**; UI tests: **44 cases
/ 295 assertions**.

Acceptance items and where they are covered:

| Requirement | Covered by |
| --- | --- |
| `alias.db -> real.db` refuses `real.db-wal`/`-shm`/`-journal` and alias names, existing or not, without touching bytes | `A symlinked database protects the sidecars of the real file` |
| Declined overwrite keeps the target | `Declining an overwrite leaves the target intact` |
| Target created during the export is not clobbered | `Publication refuses a target that appeared during the export` |
| Forbidden target refused even with permission | `Publication refuses a forbidden target even with permission` |
| Failure preserves the old target and leaves no debris | `A failed export never replaces the destination`, `An export into a directory that cannot be written fails cleanly`, the two cancellation cases |
| Single-column `[NULL, '', 'x']` round trips as three records | `A single empty column round trips without losing rows`, `A streamed single-column export keeps every row` |
| Delimiter/quote heavy over-limit input fails before unbounded growth | `Delimiters and quotes count toward the record limit`, `A record with too many fields is refused` |
| Reordered and skipped headers map by source position | `A reordered header maps every value to its own column`, `A skipped unknown column keeps the source positions` |
| Width measured against the source header | `A ragged record is measured against the source header` |
| Attempted vs committed counts | `Every supplied record counts as attempted, even a rejected one` |
| The INSERT is compiled once | `An import compiles its INSERT once` |
| Infinity and invalid UTF-8 fail as transfers | `Infinity is a failed JSON export, not an exception`, `Text that is not UTF-8 fails the JSON export by name` |

Two acceptance details are covered by construction rather than by a test, and are
stated here rather than implied:

- *Pre-existing temporary files*: temporary names carry the process id and an
  exclusive-creation counter, so a test cannot predict one to pre-create; the
  guarantee itself is `O_CREAT|O_EXCL`, which fails rather than truncates whatever
  is at that name.
- *Mid-operation cancellation*: the token has no callback, so the test cancels from
  another thread while the export runs. It asserts the invariant that holds either
  way — a cancelled export publishes nothing and leaves no debris, a completed one
  holds all 200 000 rows — instead of betting on which side the race lands.

## Delivery history — T07 (blocker V09 follow-up, 2026-12-22)

Phase-14 behaviour was complete but its *reporting* was not. Three fixes, no new
feature:

- **Refusals are refusals.** `TargetCheck` gained a `TargetRefusal`
  (`DatabaseFile`, `ProtectedPath`, `Exists`, `Unwritable`, `None`) and
  `TransferResult::overwrite_requested` is set for `Exists` only. Before, every
  failed check — including an open database, a sidecar, a symlink to the database
  or a caller-protected path — set it, so the UI asked "overwrite?" about a target
  it was not going to write. `App::run_export_to()` confirms only for an ordinary
  existing destination and otherwise says `Export refused: …`. The publication-time
  guard is unchanged; the fix is the classification, not the check.
- **Temporary ownership is airtight.** `AtomicOutput` closes the descriptor *and*
  unlinks the created file when `fdopen` fails (it closed the descriptor and leaked
  the file), and every failure path — write, flush, close, publication,
  cancellation, destructor — either removes the owned temporary or records that
  removal was refused.
- **The outcome contract separates publication from cleanup.** `publish_output()`
  returns a `PublicationResult`: `Published`, `PublishedWithCleanupError`,
  `Refused` or `Failed`. A refused unlink after a successful link is
  "published output with a cleanup error" plus the exact retained path — never
  "nothing was written", and the valid target is never deleted or reverted to hide
  the leftover. `describe_transfer_outcome()` renders it from those fields, not
  from warning text.

Verification: 8 deterministic fault-injection CTest entries labelled `fault`
(`tests/test_export_faults.cpp`, seams in `include/dbexplorer/services/transfer_faults.hpp`
— opt-in, `nullptr` in production) plus one control that an inert seam still
publishes and leaves no debris. Two deterministic after-progress cancellation cases
cancel from the new `on_progress` hook inside the loops, replacing the thread race
described above: the import commits zero rows and releases its session, the export
publishes nothing and preserves the old target. Gate: `debug` 40/40,
`release` 40/40, `sanitize` see the current inventory in `docs/development.md`.

## Delivery history — T08 (Phase 14 delivery gate and documentation, 2026-12-22)

Fresh-output gate run verbatim (the script in the task spec) on new directories
with an isolated HOME: `debug` 40/40, `release` 40/40, `sanitize` 40/40,
`core-only` 9/9, `no-tests` registers 0 tests and its build contains no
`dbexplorer_core_tests`, `dbexplorer_ui_tests`, `libdbexplorer_catch2.a`
artifact and no matching target in `--target help`. Gate exit status 0.

Fresh inventories agree with `docs/development.md`: UI-enabled presets register
40 entries (`core_tests`, `ui_tests`, 8 `fault`, 26 `pty`, 4 `cli_*`);
`core-only` registers 9 (`core_tests` plus the 8 `fault` entries); `no-tests` 0.

Targeted runs on the fresh debug directory: `ctest -N -L fault` lists exactly 8
entries (`export_fault_fdopen/write/flush/close/publish/cleanup_after_publish/
cleanup_on_error/inert_control`) and the filtered run passes 8/8. The `pty`
label inventory is 26 in both fresh debug and fresh release; the label was not
re-run here because the unfiltered 40/40 runs above already executed every pty
scenario.

Documentation reconciliation against source and tests:

- `docs/import-export.md` already described the refusal kinds, the
  `Exists`-only overwrite question, CSV byte accounting, the
  `PublicationResult` contract and the `on_progress` cancellation contract
  accurately; the Importing section was corrected — unknown/duplicated header
  names are refused by default and only skipped (keeping source position) with
  `allow_missing_columns` — and the default record/field/field-count limits
  (8 MiB / 1 MiB / 1024) were stated.
- `docs/development.md` inventory counts (40/9/0, 8 `fault`, 26 `pty`) match
  the fresh inventories above; no change needed.
