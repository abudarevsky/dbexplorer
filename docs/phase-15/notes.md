# Phase 15 notes — history persistence and test side-effect isolation

Findings closed here: **L09** (history persistence is not an interprocess
operation) and the remainder of **L17** (tests that touch the user's environment).
Phase 14 closed the transfer-safety findings; this phase is about what the
application writes *outside* the database, and about what the test suite writes
outside the test.

## Task 15.1 — History is one locked read-merge-write (L09)

`QueryHistory` already merged what it found on disk before writing, and wrote
through a sibling temporary file plus a rename. That is enough to survive a crash
and enough to survive *sequential* instances. It was not enough for two instances
running at the same time:

```
instance A: read file (2 statements)
instance B: read file (2 statements)
instance A: write 3 statements
instance B: write 3 statements   ← A's new statement is gone
```

The rename is atomic, so no reader ever sees a half-written file; atomicity is not
the same as mutual exclusion. Two writers each producing a complete file still
lose one of them.

What changed in `src/services/query_history.cpp`:

- **A lock file.** Every read-modify-write cycle holds `flock()` on
  `<history>.lock` for its whole duration: exclusive for reads that lead into a
  write, shared for a plain read. `flock()` is per open file description, so it
  serialises separate *processes* on one machine, and it also serialises two
  `QueryHistory` objects inside one process. `acquire_lock()` returns early when
  the lock is already held, so `append()` can hold it across the merge and the
  write without deadlocking against the nested `merge_from_disk()`/`save()` calls.
- **`append()` is now one operation.** It takes the lock, merges, applies the
  statement and writes, then releases. It returns `bool`: the statement is always
  kept in memory, but the caller can tell that nothing reached the disk.
- **Missing, unreadable and corrupt are three different states.** Before, any file
  that could not be opened was treated as "no history yet", and the next save
  replaced it — destroying data the process was never allowed to see. Now:
  - *missing* — success, empty history;
  - *unreadable* (permissions, I/O) — reported, the file is **left exactly where
    it is**, and `append()` refuses to replace it: the statement stays in memory
    for this session and the notice says so;
  - *unparseable* — reported and moved aside to `<history>.corrupt-N`.
- **Recovery copies keep their own name.** The old code renamed to a fixed
  `.corrupt`, so a second broken file silently replaced the first recovery copy.
  The name now carries a number and the first free one is used, so every original
  stays recoverable.

The cap (`kMaxEntries = 200`) and the duplicate rule are unchanged and still apply
after the merge, so overlapping instances cannot push each other's statements past
the documented limit — they collide on the oldest entries instead.

## Task 15.2 — A history problem stays on screen (L09)

A history failure used to be copied into the status line and then immediately
overwritten by the query summary ("1 rows returned in 0.4 ms"), so the user who
lost a statement never learned about it. `App` now keeps `history_notice_`, set by
`note_history_problem()` after every history operation:

- it is rendered as part of the status line (`| ! <message>`) and is **not**
  replaced by the next summary;
- it clears by itself as soon as a history operation succeeds;
- it never blocks database use — the query that produced it has already run.

`UiSnapshot` gained `history_notice` and `status_line` (the rendered line, notice
included) so a test can assert on what the user would see.

## Task 15.3 — Tests leave the temporary directory as they found it (L17)

Measuring the suite showed **1 526 leftover files** in `$TMPDIR` after a full run:
one history file and one lock file per UI test, plus a temporary export file per
export test. Both were real defects, not test-only cosmetics.

- *The UI history path* was built with `unique_temp_path(database.stem() +
  "_history.json")`, which wrapped an already-unique name in another unique name.
  The result was unpredictable, so no fixture could clean it up. It is now derived
  directly from the database file name — still unique per process and per run
  (the database name carries pid, clock and counter) — and `TempDatabase` removes
  it when the test ends.
- *`FileGuard` and `TempDatabase`* now remove what a service writes beside a file
  it owns: `-wal`, `-shm`, `-journal`, `.lock` and `.corrupt-N` recovery copies
  (`remove_service_sidecars()`). A guard that removed only the one path it was
  given could never clean a directory it had made messy.
- *`temp_file("name").path()`* in the publication tests deleted each file at the
  end of its own statement and then rewrote it unguarded. The guards are now held
  for the lifetime of the test.
- **Product bug found while measuring:** an export without overwrite permission
  published by `link()`, which adds a *name* rather than moving one, so
  `<target>.dbexplorer-tmp-…` stayed in the directory forever pointing at the same
  inode as the finished export. `publish_output()` now unlinks the temporary after
  a successful link. Every export test in the suite was leaving one behind.

After the change a full core+UI run adds **zero** files to the temporary
directory, and the pre-existing debris (all of it matching the generated
`dbexplorer_<pid>_<clock>_<counter>_` pattern) has been removed.

## Task 15.4 — Overlap is actually exercised

`Concurrent instances all keep their statements` starts eight `QueryHistory`
objects on one path, each loading and appending from its own thread. Each one
holds the lock across its read-merge-write, so all eight statements are present
afterwards; before the lock, some were overwritten. The test is labelled
`[concurrent]` and is a real overlap, not a sequential pair described as one.

The `Two independent processes` acceptance case is covered by the same mechanism:
`flock()` on a lock file is the interprocess primitive, and a second process takes
the same lock the threads take. What is *not* simulated is a process that is
killed while holding the lock — the kernel releases it when the descriptor
closes, which is the reason `flock()` rather than a stale pid file was chosen.

After-progress cancellation (a token requested from another thread while a large
export runs) was added in Task 14.5 and is part of the gate.

## What is deliberately not done

- **No cross-machine lock.** `flock()` covers instances on one machine, which is
  what a `~/.dbexplorer/history.json` on a local disk means.
- **The history file is still JSON, not a database.** A lock file plus atomic
  rename keeps the format readable by hand, which matters when a file has to be
  recovered.
- **`append()` still rewrites the whole file.** The cap is 200 statements; an
  append-only log with compaction would be more work than the problem needs.

## Task 15.5 — Delivery gate

All four presets were rebuilt from the Phase 15 sources and run:

| Preset | Result |
| --- | --- |
| `debug` | 6/6 tests passed |
| `release` | 6/6 tests passed |
| `sanitize` | 6/6 tests passed |
| `core-only` | 1/1 test passed |

The first gate run was discarded: `ctest` does not build, and the release and
sanitize binaries were older than the Phase 15 changes, so it had re-tested code
that no longer existed. The numbers above are from a run after those three
presets were rebuilt.

Suites at the gate: core **742 assertions in 149 test cases**, UI **299
assertions in 45 test cases**. A full core+UI run now adds no files to the
temporary directory.

## Delivery history — T09 (blocker V05 follow-up, 2026-12-22)

The locked read-merge-write above was still two behaviours wearing one name:
`save()` wrote the in-memory list over whatever was on disk without reading it,
cleared `last_error_` on the way in and published even when `acquire_lock()` had
failed; `append()` called `merge_from_disk()` and ignored its `false`, and only
refused for an *unreadable* file, so a corrupt file that could not be quarantined
was overwritten. What changed:

- **One cycle, one lock.** `save()` and `append()` are now the two public doors
  to `persist_cycle()`: locked read → merge → validate/recover → write. The disk
  is read inside the lock, so a stale instance that saves merges instead of
  dropping what another instance wrote, and there is no path that publishes
  without the lock. The lock is held through an RAII scope, so an interrupted or
  throwing write hands it back.
- **Fail-closed publication.** No lock, an unreadable file, or an unusable file
  that could not be moved aside all mean *no publication*: the original bytes stay
  where they are and the statements of the session stay in memory. Missing,
  unreadable and corrupt remain three distinct outcomes.
- **Recovery is searched, not capped at a round thousand.** Taken
  `<history>.corrupt-N` names are skipped until a free one is found (bounded by
  `kRecoveryCandidateLimit`), and the copy is verified to exist with the original
  size before the cycle continues. A refused rename is a refusal, not a taken
  name, so the branch is reported instead of retried.
- **A recovery notice outlives the write that produced it.** `last_error_` is no
  longer cleared by a successful write: it is set to the session's recovery
  notice, which is non-empty after a successful quarantine and survives later
  saves. A refused cleanup is reported with the retained temporary path rather
  than being dropped.

Verification: 5 deterministic fault-injection CTest entries labelled `fault`
(`tests/test_query_history.cpp`, seams in `include/dbexplorer/services/history_faults.hpp`
— opt-in, `nullptr` in production), covering refused lock open/acquire, refused
recovery rename, refused temporary-open/write/flush/close/publish, an interrupted
write and a refused cleanup. Each drives both public writes. The reproducible
failures are real: a directory in place of the lock file, a directory without
write permission (an actual quarantine refusal), a file whose permissions forbid
reading, and a file corrupted after load. The 1000-occupied-name case is exercised
for real, and the recovery-failure branch is forced through the seam because it
cannot be produced by occupying names alone.

Fresh-output gate on new directories with an isolated HOME: `debug` 45/45,
`release` 45/45, `sanitize` 45/45, `core-only` 14/14, `no-tests` registers 0
tests with no test artifact or target. Inventories agree with
`docs/development.md`.

Not done here (delivered by the T10 note below): the durable UI notice was still
copied into the status line by `App`, and the interprocess coverage was still
threads rather than two synchronized processes.

---

## T10 — durable UI notice and real interprocess coverage

- **The notice is the app's own, not the status message.** `App` keeps the
  history's last problem in `history_notice_` and renders it on the status line
  behind whatever else is there, so a query summary, a relist notice or the next
  status message cannot replace it. It is cleared only when a history operation
  reports no problem. The history overlay (F8) renders the same notice and re-reads
  the file under the lock before showing it, so a statement another instance
  recorded appears and a merge problem is reported at that moment rather than as an
  unexplained empty list. `UiSnapshot` exposes both the notice and the overlay's
  copy, so a test can check what the user would actually see.
- **Two processes, synchronized by IPC.** `tests/history_process_helper.cpp`
  (target `dbexplorer_history_writer`, linked against `dbexplorer_core` only) is
  started twice by `tests/test_query_history.cpp`: each process reports readiness
  on a FIFO and blocks on a gate FIFO until the parent releases it. No threads and
  no guessed sleeps drive the overlap; every wait is `poll()`-bounded, the children
  carry a disposable `HOME` and a private directory, and the parent kills and reaps
  them even when an assertion fails.

Verification: 5 CTest entries labelled `process` —
`history_process_overlap`, `history_process_second_ordering`,
`history_process_stale_save`, `history_process_lock_serializes`,
`history_process_stale_recovery` — plus 4 UI cases tagged `[history]` in
`tests/test_ui_keyboard.cpp` covering the load, merge, recovery and post-summary
notices. Negative control: with `flock()` disabled in `acquire_lock()`, the overlap
case loses statements and `history_process_lock_serializes` fails, so the group is
not passing for an unrelated reason. The in-process `[history][concurrent]` case is
kept as an in-process check and no longer stands in for the interprocess one.

Gate after the change: `debug` 50/50, `release` 50/50, `sanitize` 50/50,
`core-only` 19/19 (`process` 5, `fault` 13, `pty` 0), `no-tests` builds the
application only with no test or helper target.

---

## T11 — Phase 15 delivery gate and documentation (2026-12-22)

Fresh-output gate run verbatim on new directories (`build/blocker-gate.HhArXP`)
with an isolated HOME and the local CMake 3.31.9 on PATH; no build tree was
reused. Measured results:

| preset | CTest result | inventory of record |
| --- | --- | --- |
| `debug` | 50/50 passed | 50 entries |
| `release` | 50/50 passed | 50 entries |
| `sanitize` | 50/50 passed | 50 entries |
| `core-only` | 19/19 passed | 19 entries |
| `no-tests` | no tests | 0 entries; `dbexplorer` present, no test binary, no Catch2 library and no test target in `--target help` |

UI-enabled inventory (50) = `core_tests` + `ui_tests` + 13 `fault` + 5
`process` + 26 `pty` + 4 `cli_*`. Core-only (19) = `core_tests` + 13 `fault` +
5 `process`; its `pty` selection is empty (0 tests, as expected without FTXUI).

Targeted runs on the same fresh directories: `ctest -N -L process` lists the
five `history_process_*` entries and `ctest -L process --output-on-failure`
passes 5/5 (debug, 3.6 s); `-N -L fault` lists the 13 registered fault entries
(8 export, 5 history) in both debug and core-only; `-N -L pty` lists the 26
entries in debug and none in core-only.

Documentation reconciled in the same pass:

- `docs/sql-and-results.md` — the history section now states the bounded
  recovery-name search (10000 candidates, `kRecoveryCandidateLimit`; exhaustion
  refuses publication) and was re-checked line by line against
  `src/services/query_history.cpp` (fail-closed `persist_cycle()`, descriptor
  returned on a refused lock acquisition, RAII `LockScope`, recovery notice
  surviving later saves), `src/ui/app.cpp` (`history_notice_` rendered on the
  status line and in the F8 overlay) and the FIFO-barrier process tests in
  `tests/test_query_history.cpp`.
- `docs/development.md` — the delivery-gate inventory now matches the measured
  fresh inventories (50 / 50 / 50 / 19 / 0, with the `process` group counted).
