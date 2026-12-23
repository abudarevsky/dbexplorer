# Development

## Requirements

CMake ≥ 3.21 (the preset schema this project ships is version 3), a C++20
compiler, SQLite3, nlohmann/json and — for the UI — FTXUI. Catch2 is vendored in
`third_party/catch2`.

On macOS: `brew install ftxui nlohmann-json`. Homebrew on Apple Silicon installs
under `/opt/homebrew`, on Intel under `/usr/local`; the presets search both, so
neither machine needs an edit.

## Build and test

Configure before you build: a preset build on an unconfigured checkout has no
binary directory to build into yet. `ctest` does not build either, so rebuild
before trusting any test result.

```bash
cmake --preset debug
cmake --build --preset debug -j
rh=$(mktemp -d "${TMPDIR:-/tmp}/dbx-home.XXXXXX")
(export HOME="$rh"; ctest --preset debug --output-on-failure)
rm -rf "$rh"
```

The `export` runs inside the subshell, so only the `ctest` invocation sees the
disposable `HOME`; the rest of the shell keeps the real one and the temporary
directory is removed after the run.

The disposable `HOME` is not optional. Query history is written under it; running
the suite against a real home leaks files into the temp directory and lets one
run's history show up in another's.

Presets: `debug`, `release`, `sanitize` (ASan + UBSan), `core-only` (no FTXUI),
`no-tests` (application only).

Without presets:

```bash
cmake -S . -B build -DCMAKE_PREFIX_PATH="/opt/homebrew;/usr/local"
cmake --build build -j
ctest --test-dir build --output-on-failure
```

## Test binaries

| binary | needs FTXUI | what it covers |
| --- | --- | --- |
| `dbexplorer_core_tests` | no | database, services, models |
| `dbexplorer_ui_tests` | yes | `App` through `UiSnapshot`, offscreen frames, layout |
| `cli_*` | yes (runs the executable) | `--help` does not create a file; bad arguments exit 2 |
| `dbexplorer_pty_driver` | yes | runs the executable on a real terminal; see "The real-loop regressions" |
| `dbexplorer_history_writer` | no | the second process of the history lock tests; see "The interprocess history regressions" |

`tests/allocation_fault.cpp` replaces the process-wide `operator new` for the core
test binary. It forwards to `malloc` unless a test arms it
(`dbexplorer_test::AllocationFault::arm(n)`), which fails exactly the *n*-th
following allocation and disarms itself. The SQLite boundary tests use it to drive
the failure paths that only a memory error reaches; a test that arms it must not use
Catch2 assertions inside the armed region, because the injected failure can land on
any allocation there.

Filter by tag with Catch2 syntax: `./build/debug/dbexplorer_core_tests "[export]"
--reporter compact`. `[ui]`, `[layout]`, `[render]` and `[history]`-in-UI tests
live in the UI binary.

Every test database is owned: a `dbexplorer_test::TempDatabase` closes its file on
destruction and removes it with the `-wal`/`-shm`/`-journal` sidecars and the derived
history file (the shared list is `remove_temp_database_files` in
`tests/test_fixture.hpp`). The UI budget fixture needs an owner of its own because it
is the one database built once per process: `tests/test_ui_budget.cpp` generates the
1,000,000-row table a single time and both `[budget]` cases measure against it, so a
process-static `MillionRowFixture` holds it and removes it when that process ends —
by destructor and by an `atexit` backstop, so a failing run leaves no ~200 MiB file
behind either.

Files a test creates beyond its database are owned the same way. Export
destinations — the ones a case seeds to prove a cancellation leaves the old bytes
alone, and the one its control case publishes — are held by
`dbexplorer_test::FileGuard` (`tests/test_fixture.hpp`), which removes the file
when the case ends, including after a failed `REQUIRE`. A full `dbexplorer_ui_tests`
run therefore adds nothing to the system temporary directory: measured
2026-12-23, the `dbexplorer_*` listing of the temp directory was identical before
and after a 55/55 debug run. A new test that writes a destination should take the
guard rather than a `std::filesystem::remove` at the end of the case.

### Frames, and proving a frame did not query

`App::render_frame_text(width, height)` draws the frame the screen loop draws into
a fixed-size buffer and returns its text, so a test asserts on what a user would
see at 40×10, 80×24 or 160×50 rather than on state behind the screen. Every frame
is drawn with the render probe armed: `database::StatementActivityObserver` on the
connection reports each statement, so a draw that queried is counted, and with
`arm_render_instrumentation(true)` it throws `RenderQueryViolation` instead. The
operations that *are* supposed to query — opening, schema loading, F5, a DDL
relist, the info panel — are measured separately, in the same test file, so the
seam cannot pass by reporting nothing.

### Cancelling a statement that is executing

`tests/test_ui_cancel_midflight.cpp` (CTest entry `ui_cancel_midflight_tests`,
Catch2 tag `[midflight]`, CTest label `cancel`, 6 cases) proves the interruption
lands *inside* a running statement rather than around one, and asserts the
outcome against state a second connection or the filesystem holds — not against
the status line alone.

The seam it needs is
`dbexplorer::database::detail::set_thread_progress_probe`
(`include/dbexplorer/database/progress_probe.hpp`): a thread-local
`std::function<void()>` that the SQLite progress trampoline in `SqliteDatabase`
calls on the stepping thread, before it reads the cancellation flag. It is null
in every production path — nothing under `src/` sets it, the trampoline's null
check is the entire production behaviour, and no public API, result or status
string changed. A test installs it through `App::set_worker_gate`, which runs on
the worker thread before each task; the gate clears any earlier probe first, so a
stale hook can never step under a later task.

The contract the seam asks of its user, restated in the header: the callback runs
on the thread that is stepping the statement, must not block, must not touch that
connection (it is mid-step) and must not throw. Tests use it to count progress
callbacks and to request the cancellation from inside the statement, which is
what makes "interrupted while executing" observable instead of inferred; the
UI budget's `[budget][cancel]` case uses the same hook only as a barrier proving
the statement is executing before `Ctrl+C` is measured.

**Known residual (low severity, accepted).** A worker thread that ran a
`[midflight]` case keeps its installed probe after that case ends: the gate clears
an earlier probe at the start of the next task, so a later task on the same thread
steps under a probe that has already been disarmed rather than under a stale one,
and production code never installs a probe at all. Recorded as harmless rather
than fixed; it is a property of the test seam, not of the application.

The second seam covers the *other* end of the same question: a cancellation that
is genuinely too late. `App::set_post_transfer_hook` (`include/dbexplorer/ui/app.hpp`,
`src/ui/app_background.cpp`) installs a callback that runs on the transferring
thread after a transfer's work has returned — past the import's `COMMIT` or the
export's publication rename — and before the outcome is read and posted back to
the main thread. It is null in every production path: the two transfer tasks
(`App::import_csv`, `App::run_export_to`) copy the hook at submit time and call
it only when one is installed, so no production behaviour, result field or status
string changed. The argument is the row count the transfer ended with. A test
that installs it can deliver `App::request_cancellation()` to a worker that is
still busy with committed or published work, which is the only deterministic way
to reach that window: the two `[midflight][boundary]` cases assert both that the
hook ran and that the worker's cancellation flag is set before they look at the
status text.

The hook's contract is stated at its declaration (`include/dbexplorer/ui/app.hpp`,
`App::set_post_transfer_hook`) and is a set of requirements on the hook: it runs
on the transferring thread and may only call the thread-safe
`App::request_cancellation()`; it runs after the transfer's work has returned and
before the outcome is posted; it receives the row count the transfer ended with;
and it must not block and must not throw. A hook that blocks holds that worker.
A hook that throws is caught at the call site (`run_post_transfer_hook`,
`src/ui/app_editor_session.cpp`): the exception becomes a warning on the transfer
result and the outcome is still posted and reported, because the worker's own
task guard would otherwise swallow it and the result it was carrying — committed
rows, a published file — would never reach the user. The `[midflight]` case
"A post-transfer hook that throws still reports the transfer outcome" drives a
throwing hook and asserts the committed rows are still reported; without the call
site's guard that case fails with the status stuck on "Importing …".

## The real-loop regressions
`dbexplorer_ui_tests` drives `App` in process. To check whether the executable
keeps unsaved work, the `pty` group runs it on a pseudo-terminal.

| piece | what it is |
| --- | --- |
| `tests/pty_driver.cpp` | a dependency-free driver: `forkpty`, ANSI stripping, bounded waits, guaranteed reaping of the child |
| `dbexplorer_add_pty_test(...)` | one CTest entry per scenario, labelled `pty`, `RUN_SERIAL`, 120 s timeout, private database and HOME |

The driver takes `--app --database --home --workdir --width --height --setup
--steps`, and any number of `--query <sql> --expect <value>` pairs and
`--check integrity|journal-absent|writer-lock` flags. Steps are `|`-separated:

| step | meaning |
| --- | --- |
| `wait:<text>` | match visible text from bytes read since the last pre-action drain, or from startup before the first action |
| `see:<text>` | search the full captured transcript, including earlier frames |
| `send:<text>` | type it, as if typed |
| `key:<name>` | a single character (`q`, `n`), `ctrl<letter>`, `esc`, `enter`, `up`, `down`, `left`, `right`, `tab`, `backspace`, `f1`..`f12` |
| `signal:<name>` | send `HUP`, `INT` or `TERM` to the program |
| `alive[:ms]` | nothing may end the program during this observation window (default 2000 ms); it is a liveness claim, not a status print |
| `exited[:expect]` | the program must end; `expect` is `clean` (default), a number, or `signal` |
| `eof` | the master end is closed |
| `hold:<sql>,<ms>` | start a helper transaction on the same file and wait for lock acquisition |
| `released` | wait for the lock holder to exit successfully before retrying |

Before each `send`, `key`, `signal` or `eof`, the driver drains queued output
until a 20 ms poll is quiet (2 s overall bound), then records the raw byte offset.
`wait` searches only from that offset, after stripping ANSI codes and collapsing
spaces. This excludes already queued output, not unrelated later redraws; use
transition-specific text that fits the screen. `wait` and `exited` each have a
10 s bound. `pty_driver_rejects_stale_queued_output` requires rejection of
`wait:STALE` even though the full transcript contains `READY`, 7000 filler
characters and `STALE` from before the input. A setup error or a different
failed step is not a pass.

Function keys are sent with the terminfo sequences (`ESC O P`..`ESC O S` for F1-F4,
`ESC [ n ~` with `n` in `15 17 18 19 20 21 23 24` for F5-F12). `ESC 2` is not a
sequence the application can see, and an earlier version of this driver sent it;
that is why the encoding is pinned by a test (`pty_key_encoding`, backed by
`tests/pty_key_check.sh`) rather than by the scenarios alone.

Every run gets its own directory (`pty-<pid>` under `--workdir`, or the system
temporary directory) which is removed on the way out, including when a step fails,
and starts from a database that does not exist yet, so a test cannot depend on
what an earlier run left behind. `ctest -L pty` runs exactly this group. Where
`forkpty` is unavailable the group is **not** skipped: an explicitly failing test
says so, because a silently absent group would look like a passing one.

Negative controls run in the other direction and are expected to fail: a scenario
whose program exits non-zero, dies on a signal, never renders, or whose executable
is missing must be **rejected** by the driver (`WILL_FAIL` tests). A driver that
reported success in those cases would make every other scenario meaningless.

Run the registered checks after building Release (with disposable `HOME`):

```bash
ctest --test-dir build/release -N -L pty --no-tests=error
ctest --test-dir build/release -L pty --no-tests=error --output-on-failure
```

`--no-tests=error` is part of every label command in this document. Plain CTest
prints `No tests were found!!!` for a label that matches nothing and still exits
**0**, which would let a vanished label read as a passing verification step. With
the flag the run exits **8** instead; the `-N` listing is unaffected by the flag
and shows `Total Tests: 0` for the same case, which is the count the CI label
step checks. Measured 2026-12-23 on a core-only directory: the plain run exited 0,
the guarded run exited 8.


### Deterministic I/O fault injections

`tests/test_export_faults.cpp` refuses exactly one filesystem operation of an
export at a time through the seams in
`include/dbexplorer/services/transfer_faults.hpp` — `OpenTemporary`,
`AttachStream` (fdopen), `Write`, `Flush`, `Close`, `Publish` and `Cleanup` — and
asserts what the service actually did: the bytes at the target, whether anything
was published, the number of open descriptors, and either the removal of the
owned temporary or a cleanup-error report naming the exact retained path. One
entry is a control: an inert seam must still publish and leave no debris, so the
injection points are not themselves what makes the other tests pass.

Each scenario is one CTest entry labelled `fault`, invoking the core test binary
with a single case name. They are compiled into `dbexplorer_core_tests`, so a
normal unfiltered CTest run executes them as well.

| CTest entry | behaviour it pins |
| --- | --- |
| `export_fault_fdopen` | an fdopen refusal closes the descriptor *and* unlinks the created temporary |
| `export_fault_write` | a write refusal removes the temporary and leaves the target bytes alone |
| `export_fault_flush` | a flush refusal is treated as a failure before publication |
| `export_fault_close` | a close refusal removes the temporary and gives the descriptor back |
| `export_fault_publish` | a refused publication leaves the target untouched and removes the temporary |
| `export_fault_cleanup_after_publish` | a refused unlink **after** publication is reported as published-with-cleanup-error, with the retained path, never as "nothing was written" |
| `export_fault_cleanup_on_error` | a refused cleanup on a failure path is reported with its exact retained path |
| `export_fault_inert_control` | the seams themselves do not break a successful export |

The same idea covers the query-history persistence cycle
(`tests/test_query_history.cpp`, seams in
`include/dbexplorer/services/history_faults.hpp`): `LockOpen`, `LockAcquire`,
`RecoveryRename`, `TemporaryOpen`, `Write`, `Flush`, `Close`, `Publish` and
`Cleanup`. Each seam either refuses the operation with an errno or interrupts it
with an exception, and every case drives **both** public writes (`save()` and
`append()`) through the refused point. Each one ends in one of three checked
outcomes: the original bytes still in place, a verified recovery copy, or no
publication with the statement still in memory.

| CTest entry | behaviour it pins |
| --- | --- |
| `history_fault_refused_lock` | a refused lock open/acquire publishes nothing, keeps the statement in memory and leaves no descriptor behind |
| `history_fault_refused_recovery` | a refused recovery rename leaves the unrecovered original in place and publishes nothing |
| `history_fault_refused_write` | a refused temporary-open/write/flush/close/publish leaves the published file byte-identical and leaves no temporary |
| `history_fault_interrupted_write` | an interrupted write unwinds without publishing, without debris, and hands the lock back |
| `history_fault_refused_cleanup` | a refused cleanup is reported with the exact retained temporary path |

```bash
ctest --test-dir build/release -N -L fault --no-tests=error
ctest --test-dir build/release -L fault --no-tests=error --output-on-failure
```

The after-progress cancellation contract (import commits zero and releases its
session; export publishes nothing and preserves the old target) is pinned by two
deterministic cases inside `core_tests`, cancelled from the `on_progress` hook
rather than by a sleep.

The import-cancellation regressions (`[export][cancel][import][regression]` in
`core_tests`, `[ui][background][cancel][import][regression]` in `ui_tests`) run
as part of `core_tests`, `ui_tests` and `ui_background_tests`; they need no extra
CTest entry. They pin: cancellation at the first, middle and final record (the
last one is the case that used to commit) commits zero rows on a connection
separate from the importer's; a cancellation that lands after `COMMIT` is
reported as committed rows through a connection that requests it at that exact
statement; and the UI status text matches the persisted rows in both directions.

The export-cancellation regressions (`[export][cancel][regression]` in
`core_tests`, `[ui][background][cancel][export][regression]` in `ui_tests`) run
inside the same two binaries and need no extra CTest entry. They pin, on the
filesystem rather than on the message: page CSV and page JSON and streamed table
exports publish nothing when cancellation is already requested, when it arrives
mid-page from the progress hook, and when it arrives on the final row; an
existing destination keeps its previous bytes and no temporary is left behind;
and a cancellation that lands after publication (injected through the `Cleanup`
fault seam, which fires once the target is visible) is reported as the published
file with its path and row count.

### The interprocess history regressions

The query history lock is only meaningful between processes, so the `process`
group starts a second real process instead of a thread.

| piece | what it is |
| --- | --- |
| `tests/history_process_helper.cpp` | one worker process: opens the shared history, reports readiness on a FIFO, blocks on a gate FIFO, then interleaves `append()` and `save()`; `--hold` keeps the exclusive lock, `--no-gate` writes immediately |
| `dbexplorer_history_writer` | the target that builds it, linked against `dbexplorer_core` only, so a core-only build gets the same coverage |
| the test cases in `tests/test_query_history.cpp` | fork/exec the helper twice, drive the barriers with `poll()`-bounded waits and reap the children even when an assertion fails |

Each case gets a private temporary directory holding the history file, four FIFOs
and the two report files, and every child runs with `HOME` pointed at it.

| CTest entry | behaviour it pins |
| --- | --- |
| `history_process_overlap` | two processes released together append 90 statements each and save; every statement of both survives, the shared one is recorded once and the file stays under the cap |
| `history_process_second_ordering` | the barrier parks the second process until the wall clock has moved on, so a repeated statement really carries a newer timestamp and the later occurrence is the one that stays |
| `history_process_stale_save` | an instance that loaded an empty history and then parks cannot lose the statements a newer process published |
| `history_process_lock_serializes` | while one process holds the exclusive lock, another publishes nothing; releasing it lets that statement land |
| `history_process_stale_recovery` | a stale instance whose file was corrupted in between quarantines it to `.corrupt-1`, publishes its own document and reports the recovery |

`DBEXPLORER_HISTORY_PROCESS_HELPER` overrides the helper location for a manual
run; the normal build compiles the path into the test binary.

```bash
ctest --test-dir build/debug -N -L process --no-tests=error
ctest --test-dir build/debug -L process --no-tests=error --output-on-failure
```

### The exit contract, as measured

At 100×30, the real-loop scenarios distinguish the following paths:

| trigger | behavior and evidence |
| --- | --- |
| Raw `Ctrl+C` (`0x03`) | FTXUI's forced handling is disabled for Ctrl+C and Ctrl+Z. The application handles Ctrl+C as guarded quit. With pending grid edits or an open SQL transaction, the tests observe the prompt and liveness before answering. `y` commits, `n` discards. Escape cancels the question; re-quitting and answering `y` persists the original row. |
| Delivered `SIGINT` or `SIGHUP` on a live terminal | After loop startup, `SignalWatcher` forwards both to the same guarded quit event. `pty_delivered_sigint_asks_before_exiting` answers `n`; `pty_delivered_sighup_asks_before_exiting` keeps the master open and answers `y`. Both observe the pending grid prompt before answering. |
| Terminal master closed | On SIGHUP, `App::run` checks for `POLLHUP` on terminal input. With that independent evidence of disconnection, the UI releases pending work and exits without asking. The two master-closure tests check normal exit, unchanged fixture rows, integrity, journal absence and writer-lock reacquisition. They do not simulate every possible I/O error. |
| `SIGTERM`, `SIGKILL`, power loss | No interactive guarantee. SIGTERM is not intercepted. Crash recovery relies on SQLite, not on `~App` running. |

A clean quit needs no question. `pty_sql_view_saves_without_exiting` observes
continued operation after SQL `Ctrl+S`, runs the insert script again, then
answers `y` at quit and checks both rows from an independent connection.
`pty_sql_quit_prompt_escape_then_commit` tests cancellation of the **question**,
separately from leaving the SQL editor with Escape.

A failed quit-save cancels exit. `pty_quit_prompt_save_fails_deferred_fk` observes
the constraint error, then explicitly rolls back with `n` on a second quit.
`pty_quit_prompt_save_fails_busy` observes the lock error, waits for a separate
reader to exit, then re-quits and commits the same row. Both require the process
to remain alive, another prompt, clean exit and independent database checks.
These are distinct from a failed `COMMIT` in a script or failed ordinary `Ctrl+S`.

**History (2026-12-21–22):** Earlier builds let FTXUI end the loop on raw
Ctrl+C or override an early SIGINT handler. A subsequent build treated SIGHUP
alone as terminal loss. Those were failures, not the current exit policy.

## The delivery gate

Every phase runs the same gate, from a clean build of each preset:

| preset | expected |
| --- | --- |
| `debug` | all suites pass |
| `release` | all suites pass |
| `sanitize` | all suites pass |
| `core-only` | core suites pass |
| `no-tests` | application only: no registered tests, no test executable or Catch2 target |

Current CTest inventory (2026-12-23, measured on fresh gate directories at the
T19 Phase 17 delivery gate; it supersedes the earlier T07/T09/T10/T12/T13
measurements):
the UI-enabled presets register **55 entries** — `core_tests`, `ui_tests`,
the four separately visible UI suites `ui_background_tests` (`[background]`),
`ui_cancel_midflight_tests` (`[midflight]`, labelled `cancel`),
`ui_widths_tests` (`[widths]`) and `ui_budget_tests` (`[budget]`), which select
inside the same `dbexplorer_ui_tests` binary,
**13 `fault` entries** (the 8 export injections and the 5 query-history
injections above), **5 `process` entries** (the interprocess history group
above), **27 `pty` entries** (20 application scenarios, the
`pty_budget_rss_million_rows` fixture run, 5 driver endpoint controls — four
`WILL_FAIL` fakes plus the stale-queued-output rejection check — and the
`pty_key_encoding` pin) and 4 `cli_*` checks. `core-only` registers
**19 entries**: `core_tests`, the same 13 `fault` entries and the same 5
`process` entries, because none of them need a UI; its `pty` selection is
empty. `no-tests` registers no tests and
builds no test executable or Catch2 target. A fresh no-tests build must contain no
`dbexplorer_core_tests`, `dbexplorer_ui_tests` or `libdbexplorer_catch2.a`
artifact. `ctest -N` after each configure is the inventory of record; a missing
or zero-test label selection is not a pass. CTest cannot express that in the exit
code of a run alone — it exits 0 on an empty selection — so every documented label
run carries `--no-tests=error`, which exits 8 when the selection is empty, and the
inventory listing (`Total Tests:`) is read for the count.

Long runs exceed an interactive timeout; launch them detached and poll a log file
rather than waiting on the foreground.

## CI

`.github/workflows/ci.yml` runs the presets on macOS arm64 and Intel, including a
sanitiser job, a core-only job and a no-tests job. **These jobs are configured,
not observed**: no run has been recorded for this repository. Do not read the
workflow as evidence that either architecture passes.

What the jobs check, all of it *after* configure and build, so a check can never
pass merely because it ran before the build directory existed:

- **Core-only**: configures with `-DCMAKE_DISABLE_FIND_PACKAGE_ftxui=TRUE` and
  installs no FTXUI. After the build, `scripts/check-core-only-deps.sh` verifies
  the expected artifacts exist (a missing artifact fails the check) and greps the
  *generated* compile commands and per-target `link.txt` files for ftxui. It does
  not grep the CMake cache: the cache names ftxui in
  `CMAKE_DISABLE_FIND_PACKAGE_ftxui` itself, so a cache grep proves nothing.
- **Registered label regressions** (`pty`, `fault`, `process`): each applicable
  job asserts the label selects a non-empty test inventory — an empty selection
  is a failure, not a pass — and then runs it with `--no-tests=error`, so the run
  itself fails too if the inventory empties between the two commands. UI jobs run all three; the
  core-only job runs `fault` and `process` (its `pty` selection is legitimately
  empty: the pty driver needs the UI executable).
- **No-tests**: asserts the application-only output — the executable exists, no
  test executable or Catch2 library was generated, `ctest -N` registers zero
  tests, and no test target appears in the build system's target list.

The dependency check has a negative control: it must fail when an expected
artifact is missing. Run it the same way CI does, against a copy of a built
core-only directory with one artifact removed:

```bash
cmake --preset core-only -DCMAKE_DISABLE_FIND_PACKAGE_ftxui=TRUE
cmake --build --preset core-only -j
scripts/check-core-only-deps.sh build/core-only          # must pass
neg=$(mktemp -d "${TMPDIR:-/tmp}/dbx-core-only-neg.XXXXXX")
cp -R build/core-only "$neg/core-only"
rm "$neg/core-only/libdbexplorer_core.a"
scripts/check-core-only-deps.sh "$neg/core-only"         # must fail (exit 1)
rm -rf "$neg"
```

## Troubleshooting

- *`ctest` reports failures that a manual run does not* — stale binaries; rebuild.
- *Temp files named `dbexplorer_*` accumulate* — the suite was run without an
  isolated `HOME`, or a test's guard was destroyed before the assertion. Owned
  destinations are described under "Test binaries"; cleanup covers the current
  run only: files left by an earlier run (for example a
  `dbexplorer_*_budget_1m` database from before the budget fixture was owned) are
  never touched by a later one and have to be deleted by hand. **Known
  environment issue on the recorded host:** the system temporary directory holds
  495 `dbexplorer_*` entries — 160 of them `dbexplorer_*_budget_1m` databases —
  totalling 15.9 GiB, measured 2026-12-23. They predate the owned budget fixture
  and the `FileGuard` export destinations; a run on the current tree adds nothing
  (the temp listing was identical before and after a 55/55 debug run, see
  "Test binaries"). They were deliberately left in place. To clear them, with no
  `dbexplorer` process running:

  ```bash
  find "${TMPDIR:-/tmp}" -maxdepth 1 -name 'dbexplorer_*' -delete
  ```
- *A file-permission test fails as root or on a read-only volume* — the tests
  strip write bits from a directory and restore them; that needs a writable temp
  directory.
