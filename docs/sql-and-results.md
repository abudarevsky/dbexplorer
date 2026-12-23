# SQL and results

## Statement boundaries

The SQL editor holds a multi-line buffer. Statement boundaries belong to the
parser: the editor does not split on semicolons inside strings, comments or
triggers. `Ctrl+E` runs the buffer, `Ctrl+T` shows the query plan for it.

The `Database` API works on **one statement at a time**. Passing something that
contains more than one statement is refused with a message that says so, rather
than running the first statement and quietly ignoring the rest. Blank or
comment-only SQL is refused as "no SQL statement to prepare".

## What an outcome reports

`QueryOutcome` carries the result of the last statement that produced rows, plus:

- `changes` — rows the statement itself modified, decided from backend metadata
  around that statement rather than guessed from its first keyword (the policy is
  described in [architecture.md](architecture.md#statement-attribution-and-statement-lifetimes)).
  `WITH ...` DML, `INSERT ... RETURNING` and a statement that begins with a
  separator or a comment are counted; `SELECT`, `EXPLAIN`, DDL, `PRAGMA` and
  transaction control are not, and never inherit a stale count — the same statement
  run through `execute()`, a cursor or a prepared statement reports the same
  number. The count is read **after the statement has finished stepping**: the
  backend records it when the statement reaches `SQLITE_DONE`, so reading it
  earlier reports a number that is not this statement's own.
  `A one-row budget still lets a million-row UPDATE ... RETURNING finish` pins
  the whole chain: the budget does not cut the statement short, and the
  1,000,003 changes it reports are neither the zero the counter was reset to
  nor the bulk insert that ran before it.
- The cut of the **displayed** result — `truncated`, `rows_dropped`,
  `truncation_reason`. These are reset for every result set a statement installs,
  so a script whose first statement was cut and whose last one fitted the budget
  shows no stale `[truncated]` marker on the pane.
- The cut of the **whole script** — `script_truncated`, `script_rows_dropped`.
  What ran is a separate fact from what is on screen.

### A budget limits retention, nothing else

The cursor is always drained to `SQLITE_DONE`, however much the budget refuses to
keep. A statement's effects, its final error and its change count are therefore
real even when almost none of its rows are retained: under a one-row budget,
`UPDATE t SET v = v + 1 RETURNING id` over 1,000,003 rows reports 1,000,003
changes and leaves every stored value updated
(`tests/test_query_service.cpp`).

Reaching a row or byte budget is **not** a cancellation and does not stand in for
a finished statement. Only an explicit cancellation request may stop a statement
early; that request does not exist yet.

A two-row result shown under a one-row limit reports **one dropped row**, not
"about two" and not zero: the row that trips the budget is fetched, counted and
discarded. Because the statement is drained, the reported remainder is exact —
there is no "at least N" case left to report.

A budget never marks unfinished work successful: `succeeded` is incremented only
once a statement has both executed and drained
(`src/services/query_service.cpp`), so a failure that arrives while draining
past a budget is reported as an error of that statement. Pinned by
`tests/test_query_service.cpp`, "A failure while draining a cut result is not a
success".

### A cursor and the statement it owns

A statement belongs to its cursor (or prepared statement) from the moment it is
prepared: the owner is *moved* into the object being constructed, so a failing
allocation or a throwing constructor finalises it instead of leaking it — and with
it the connection, because `sqlite3_close_v2` defers a handle that still has
statements outstanding. Destruction after the producing database was closed,
moved or destroyed is supported; **reading** such a statement is **refused** with
`DatabaseError` (`SQLITE_MISUSE`) rather than stepping a handle SQLite has
released, and the refusal leaves the cursor finished.

The complete contract — move semantics, the shared connection, serialised steps
and the attribution it assumes — is described in
[architecture.md](architecture.md#statement-attribution-and-statement-lifetimes),
enforced in `src/database/sqlite_database.cpp` and tested in
`tests/test_sqlite_boundary.cpp`, including under the sanitizer preset.

## History

Statements are appended to a JSON history file. The default location is
`$HOME/.dbexplorer/history.json` (`QueryHistory::default_path()` in
`src/services/query_history.cpp`), **not** beside the database; the app uses an
explicit injected path when it has one (`src/ui/app.cpp`), which is how the UI
tests and the interprocess history tests point it at a disposable directory.
Access is guarded by `flock()` on a sibling `.lock` file, so several instances do
one locked read-merge-write instead of racing.

**One cycle behind every write.** `save()` and `append()` are the two public
writes and both run the same locked sequence: take the lock, read the file,
validate and recover it, merge what is on disk into memory, then publish through
a sibling temporary file and a rename. There is no second path that writes the
file. Because the disk is read *inside* the lock, a stale instance that saves
after another instance wrote merges that statement instead of replacing it.

**Nothing is published without the lock and a usable disk state.** The cycle is
fail-closed:

| condition | behaviour |
| --- | --- |
| the lock cannot be opened or taken | nothing is written; the descriptor of a refused acquisition is closed |
| the file exists but cannot be read | problem reported, file left exactly in place, nothing written over it |
| the file cannot be parsed | quarantined to the next free `<path>.corrupt-N`, verified to hold the original bytes, and only then is the new document written |
| the file could not be moved aside (refused rename, no free recovery name) | the unrecovered original is preserved and nothing is published |

The recovery-name search does not stop at a round thousand: taken names are
skipped until a free one is found, so occupied names delay recovery instead of
causing the original to be overwritten. The search is bounded at 10000 candidate
names (`kRecoveryCandidateLimit`); if none is free the cycle refuses publication
and keeps the original, rather than reusing a taken name.

**A refused cycle keeps the session.** The statement stays in `entries()`, the
reason is reported through `last_error()`, and the file is left as it was. A
recovery notice is not a transient error: it survives later successful writes, so
the user keeps being told where a quarantined file went. The lock is held through
an RAII scope, so an interrupted write unwinds without leaving the file locked,
half-published or with debris; a removal the operating system refuses is reported
with the retained temporary path rather than claimed as clean.

**A history problem is a durable notice, not a message.** The app keeps the
history's last problem in its own field (`history_notice_` in `src/ui/app.cpp`)
and renders it on the status line behind whatever else is there, so a query
summary, a relist notice or the next status message cannot replace it. It is
cleared only when a history operation reports no problem any more. The notice
travels with the history overlay as well: opening it (F8) re-reads the file under
the lock — so statements another instance recorded appear — and any problem with
that read is reported there instead of showing an unexplained empty list.

A recovery notice is not transient. When a cycle moves an unusable file aside, the
notice says where the copy went and survives later successful saves, so the user
keeps being told about it. The tests in `tests/test_ui_keyboard.cpp` pin all three
facts: the notice outlives a query summary, the overlay carries it, and a second
successful query does not clear it.

The history is capped at `kMaxEntries`.

**Two processes, one file, proven between processes.** The lock is only interesting
between processes, so `tests/test_query_history.cpp` starts the real helper
executable (`tests/history_process_helper.cpp`, target `dbexplorer_history_writer`)
twice and synchronizes them with FIFO barriers: each process reports that it is
ready and then blocks until the parent releases its gate. No threads, no guessed
sleep — every wait is bounded, and the parent kills and reaps both children even
when an assertion fails. Each child runs with a disposable `HOME` and a private
directory. See [development.md](development.md) for the entries and the exact
commands.

The failure paths of the cycle are pinned by
`tests/test_query_history.cpp`: the reproducible ones use real conditions (a
directory in place of the lock file, a file whose permissions forbid reading, a
corrupted file), and the ones the operating system cannot be asked for use the
opt-in seams in `include/dbexplorer/services/history_faults.hpp` (see
[development.md](development.md)).
