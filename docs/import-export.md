# Import and export

## CSV records

Parsing and writing are separate roles. Input is parsed by `CsvRecordReader`
(`include/dbexplorer/services/csv_record.hpp`, `src/services/csv_record.cpp`):
quoted fields, embedded separators, embedded quotes and embedded newlines, with
the record bounds and error positions described under "Importing". Output is
written by `csv_record_line()` (`src/services/export_service.cpp`).

One rule exists because a reader depends on it: a record with a single empty
field is written as `""`. The reader skips blank lines, so writing a bare newline
would lose the row entirely. NULL and an empty string both export as empty; that
ambiguity is documented and accepted — losing a row is not.

## Importing

The first row is the header. Column names must match existing table columns: by
default an unknown or duplicated name is refused rather than guessed, because
dropping a column used to shift every remaining value into the wrong place. With
`allow_missing_columns` set, an unknown column is skipped but keeps its position,
so later columns never shift left and every value is bound to the column its
source position names. Each row is validated against the full source header width
before it is bound, and every attempted row is counted before the statement runs,
so a failure part-way reports how far it got.

The importer prepares its statement once and reuses it, resetting and clearing
bindings between rows. A statement that takes a different number of parameters
than it is given is refused with both counts in the message.

The import is all-or-nothing: it owns its transaction
(`SessionOwner::CsvImport` in `src/services/export_service.cpp`), and every
failure path — a malformed record, a binding or statement error, a cancellation
— rolls the whole file back, so a refused import never commits a subset.

A cancellation is therefore checked in two places: between records, as usual,
and once more after the last record and before `COMMIT`. The per-record check
runs *before* a record is read, so a cancellation raised on the final record —
including one requested from that record's progress callback — would otherwise
reach end of file unseen and commit a file the user had just stopped.

Once `COMMIT` has run the rows are no longer the importer's to discard. A
cancellation that lands after it is reported as what happened: `rows` carries
the committed count and `TransferResult::cancelled_after_commit` is set, while
`cancelled` stays false because that field always means nothing was committed.
The UI builds its message from the result (`apply_import_result` in
`src/ui/app_editor_session.cpp`), so a committed import is never described as
"nothing was committed" — a claim that invites a retry which duplicates the
stored rows.

Values are bound as text and the column's SQLite affinity decides the stored
type, so `"007"`, `"1-2"` and integers beyond int64 keep their exact spelling in
TEXT columns (`CsvImportOptions` in
`include/dbexplorer/services/export_service.hpp`). An empty field is NULL by
default — that is what the export writes for NULL, so an export/import round
trip is lossless — and `CsvImportOptions::empty_field = AsEmptyText` imports
empty fields as empty strings instead.

By default a record may not exceed 8 MiB, a field 1 MiB, and a single record may
not exceed 1024 fields (`CsvReadOptions`). Every consumed byte is charged
exactly once — payload, quote characters, delimiters, CRLF and line endings
alike — and every charge, including the exits a file can end on, passes the one
bound check. The messages distinguish field overflow, record overflow and
field-count overflow.

## Exporting

Exports stream; the whole table is not held in memory to write a page of it.

### Fidelity

The two formats keep different amounts of information
(`ExportService` in `src/services/export_service.cpp`):

- CSV has no type information: NULL and the empty string are both written as an
  empty field, BLOBs are written as the SQLite literal `x'<hex>'` and REALs at
  shortest round-trip precision. Reading such a file back needs those rules; a
  plain CSV reader will not reproduce the types.
- JSON keeps types: NULL is `null`, BLOBs are
  `{"$dbexplorer_blob_hex": "<hex>"}` (reversible) and REALs are written at
  round-trip precision. Duplicate column names are refused rather than silently
  collapsing into one key. JSON additionally requires valid UTF-8 and finite
  REALs (below).

### Refusal kinds

`check_export_target()` returns a `TargetCheck` with a `TargetRefusal`, and the
transfer result carries the same kind in `TransferResult::refusal`:

| kind | meaning | may the user answer it? |
| --- | --- | --- |
| `DatabaseFile` | the target is the open database file or resolves to it (symlink, hard link), or is one of its `-journal`/`-wal`/`-shm`/`-journal-journal` sidecars | no |
| `ProtectedPath` | the target is one of the caller's protected paths | no |
| `Exists` | an ordinary file is already there and no overwrite was authorized | yes — the only one |
| `Unwritable` | the target's existing directory cannot be written into | no |
| `None` | the check passed | — |

`TransferResult::overwrite_requested` is set for `Exists` only
(`TargetCheck::asks_for_overwrite()`), so a forbidden target is never presented
as a permission question. `App::run_export_to()` asks for confirmation only when
that field says so, and otherwise reports the refusal
(`Export refused: …`) or the failure. The publication-time guard re-checks the
forbidden paths independently and is unchanged by this: a refusal at publication
time still stops the write.

### Writing the file

`AtomicOutput` opens a temporary file with `O_CREAT | O_EXCL | O_CLOEXEC` and
tries candidate names until one is exclusive, then `fdopen`s it. From the moment
the file exists the writer owns it, and every way out — success, write, flush,
close, publication or cancellation failure, destructor — either closes the
descriptor and removes the temporary, or records in `AtomicOutput::cleanup()`
that removal was refused with the exact path. An `fdopen` failure closes the
descriptor *and* unlinks the file that descriptor pointed at.

### Publishing and the outcome contract

Publication rules live in `publish_output()` rather than inside `AtomicOutput`,
so they can be tested without running an export. It returns a
`PublicationResult`, which keeps publication and cleanup apart:

- With overwrite permission, the temporary is renamed over the target.
- Without it, the temporary is **linked** and then unlinked: `link()` fails with
  `EEXIST` instead of replacing anything, and the unlink leaves no debris behind.
- The target, its sidecars and any caller-protected paths are refused as export
  targets (`PublicationOutcome::Refused`), as is any other failure to make the
  file visible (`PublicationOutcome::Failed`).
- `PublicationOutcome::PublishedWithCleanupError` means the target holds the new
  content **and** a temporary could not be removed. `TransferResult` then reports
  `published = true`, `cleanup_failed = true`, `retained_temporary` (the exact
  path) and `cleanup_error`. It is never described as "nothing was written", and
  the published file is never deleted or reverted to disguise the leftover.
- Before publication — including the token check `AtomicOutput::finish()` makes
  at that last reversible point — a failure or a cancellation leaves the previous
  target intact: descriptors are closed and the owned temporary is removed. If
  the operating system also refuses that removal, the error and the retained path
  are reported rather than a promise that the directory is clean.

`describe_transfer_outcome()` renders those fields as one sentence; the UI uses
it instead of matching warning text.

### Cancellation

An export reads its token in three places, so a stop is always a stop and never a
claim about a file that exists:

1. **Before the first row** — `write_csv`, `write_json` and `table_to_csv` all
   return a cancelled result before the transaction, the temporary or a byte is
   created.
2. **Between rows** — every page and streamed row is preceded by a check, and the
   `on_progress` hook runs after each row so a caller can cancel at a row it has
   seen.
3. **At the last reversible point** — `AtomicOutput::finish()` checks the token
   after the stream is closed and *before* `publish_output()` runs. That is the
   case a per-row loop cannot see: a cancellation raised on the final record, or
   by the final row's progress callback, leaves nothing left to check.

A cancelled export therefore discards its temporary and publishes nothing — there
is no partial file and the existing file is untouched. The message distinguishes
"the existing file was left untouched" from "no file was written".

Once the publication step has run it is irreversible, so a cancellation that
arrives there is reported as what happened: the file is published, `published`
stays true, `cancelled` stays false and `TransferResult::cancelled_after_publish`
is set with a warning naming the path and the row count. `describe_transfer_outcome()`
renders that as "Cancelled after the file was published: Wrote N row(s) to …",
and `App::apply_export_result()` derives its message from the result, so it can
never say "nothing was published" about a file that exists. The same rule covers
a cancellation the service never saw because it landed after the publication
rename and after the worker had stopped checking its token: `apply_export_result()`
takes the "nothing was published" branch only when `published` is false, and
reports the file plus the late request when the flag is set anyway.

For an import, a cancellation that beats the `COMMIT` commits nothing at all:
the loop stops, the file is rolled back and the status says nothing was
committed. A cancellation that arrives after the commit cannot be honoured; the
status then names the rows that are actually in the table instead of claiming
the import was undone.

Every transfer loop reports progress through an `on_progress` hook
(`ExportOptions::on_progress`, `CsvImportOptions::on_progress`) before the next
cancellation check, so a caller — the UI or a test — can stop an operation at a
row it has seen. Page exports report it too: the hook runs after every row the
page buffer has taken. The registered regressions cancel from inside that hook:
the import commits zero rows and releases its session, the export publishes
nothing and preserves the old target. No sleep is involved.

### Fault seams

`TransferFaultSeams` (`include/dbexplorer/services/transfer_faults.hpp`) is an
opt-in hook carried in the options; production passes `nullptr` and no global
state is touched. It can refuse `OpenTemporary`, `AttachStream` (fdopen),
`Write`, `Flush`, `Close`, `Publish` and `Cleanup` for a named path. The tests in
`tests/test_export_faults.cpp` use it to prove the ownership rules above; see
`docs/development.md` for the CTest entries.

## JSON export

Values must be valid UTF-8 and finite. A non-finite REAL or invalid UTF-8 TEXT
aborts the export with the row and column in the message rather than writing
something a reader will reject. A failure inside the JSON library is reported as
`JSON export failed: …` instead of escaping the operation.
