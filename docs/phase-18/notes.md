# Phase 18 — Documentation reconciliation and reproducible acceptance (L18)

> **Reading the numbers below.** Every test count in this file (54, 32, 45, 50 …)
> is the count of the run that section describes, kept as delivery history. The
> inventory of record is in
> [development.md](../development.md#the-delivery-gate) and was re-measured on
> 2026-12-23: 55 UI-enabled, 19 core-only, `pty` 27, `fault` 13, `process` 5,
> `cancel` 1. The correction round that produced the current number is at the end
> of this file.

## Task 18.1 — Build provenance

- `CMakeLists.txt` advertised `cmake_minimum_required(VERSION 3.20)` while
  `CMakePresets.json` ships preset schema version 3, which needs 3.21. A fresh
  checkout following the documented commands failed before its first message. The
  minimum is now 3.21 in both places, with a comment saying why they move together.
- The presets hard-coded `CMAKE_PREFIX_PATH=/usr/local`, which is where Intel
  Homebrew installs and *not* where Apple Silicon does. The prefix is now
  `/opt/homebrew;/usr/local`, so neither architecture needs an edit.
- FTXUI's tested range is now checked at configure time: when the package reports
  a version outside 7.x, CMake warns that nothing here has been verified against
  it. This is deliberately a warning — the range is "what was run", not "what is
  supported".
- `.github/workflows/ci.yml`: the core-only job installed FTXUI, so it could not
  have proved a core-only build. It now installs only nlohmann-json and fails if
  the generated build references ftxui anywhere, which is the actual claim and
  holds on a machine that *does* have FTXUI. The workflow header now states that
  the jobs are configured, not observed.

## Tasks 18.2 and 18.3 — Maintained docs and corrected claims

`docs/README.md` was a list of phase notes. It is now an index of maintained
guides, with the phase notes below it labelled as delivery history:

| Guide | Covers |
| --- | --- |
| `docs/architecture.md` | layers, the `Database` seam, what each layer owns, threading, the invariants tests protect |
| `docs/development.md` | requirements, presets, the isolated `HOME`, test binaries, the gate, CI status, troubleshooting |
| `docs/editing-and-transactions.md` | row identity, the one editing transaction, savepoints, refusals, count invalidation |
| `docs/sql-and-results.md` | statement boundaries, what a query outcome reports, history and its three file states |
| `docs/import-export.md` | CSV records, import mapping, atomic output, publication, cancellation, JSON fidelity |
| `docs/ui-and-limits.md` | keys, pane routing, code-point rendering, and the limits that are still open |
| `docs/dependencies.md` | versions, licences, verified host, untested platforms |

False and stale claims corrected rather than deleted:

- `App::invalidate_schema()` does not exist. The phase 11 note named it twice;
  it now describes what the code does.
- `./build/dbexplorer_tests` is quoted in the phase 6, 7, 8 and 11 notes. That
  target no longer exists; each quote is labelled historical instead of being
  quietly rewritten, since the notes are a record.
- The phase 10, 11 and 12 notes each carry a dated correction block naming what
  review later found wrong with their "complete"/"Done" labels — positional edits,
  missing cancellation, non-isolated fixtures — and pointing at the phase that
  fixed it.
- The README described all options as ON by default; `DBEXPLORER_SANITIZERS` is
  OFF and the table now says so. Its CMake minimum, its `-DCMAKE_PREFIX_PATH`
  example and its `F9` key row are corrected to match the program.

## Task 18.4 — Fresh builds and concurrent runs

Every preset was configured and built into a **fresh** output directory after
`build/` was removed, so no stale target could carry the run: debug, release,
sanitize and core-only all configure, build and pass.

The `no-tests` preset builds the application with zero test artifacts, checked by
searching the output directory for test binaries.

Six test processes were then run at once — three core, three UI, two isolated
home directories. **That found two real defects**, which is what this task is for:

1. `A cancelled import commits nothing` wrote its CSV to
   `<tempdir>/cancel_import.csv` — a fixed name in a shared directory. Two
   processes truncated each other's file, and the reader saw an empty file. Four
   more export tests had the same pattern (`noclobber_debris.csv`,
   `cancel_export.csv`, `cancel_export_missing.csv`, `readonly_export_dir`,
   `cancel_midway.csv`). All are now derived from the fixture's own unique name.
2. `No temporary history files are left behind` counted every `.tmp-` file in the
   shared temporary directory, so it failed on *another process's* in-flight
   temporary. The assertion is now scoped to the fixture's own file. This test
   never leaked anything; it was blaming its neighbours.

After both fixes, three rounds of six concurrent processes pass: 6814 assertions
in 162 core cases and 344 in 52 UI cases, every round.

## Verification status, stated plainly

| Item | Status |
| --- | --- |
| Fresh Debug / Release / sanitize / core-only configure+build+test | observed, pass |
| `no-tests` build contains the app and no test binaries | observed, pass |
| Repeated and concurrent runs under isolated homes | observed, pass |
| macOS arm64 | **not run** — the CI job exists, no result has been recorded |
| Linux, Windows | **not run** |
| Interactive terminal behaviour at fixed sizes | frames are drawn offscreen and asserted in `tests/test_ui_render.cpp` (T17); a live terminal is still only covered by the pty driver |

The last three rows are configured-but-unrun or unavailable. They are not waived
and must not be read as passing because a workflow file mentions them.

## Task 18.5 — Delivery gate

All four presets configured and built into fresh directories with `build/` removed
first, then tested:

| preset | result |
| --- | --- |
| `debug` | pass |
| `release` | pass |
| `sanitize` | pass |
| `core-only` | pass |

Concurrent runs after the gate: three rounds of six processes, all passing —
6814 assertions in 162 core cases and 344 in 52 UI cases, every round.

Files added to the temporary directory by the run: **0**. The 103 `dbexplorer_*`
files present in `$TMPDIR` all date from an earlier session, before the task 15.3
fixture fixes; nothing in this run created one.

---

## Task T21 — CI and fresh-checkout commands actually verify (blocker V12, CI half)

Delivered 2026-12-23 on the verified Intel host: macOS 15.7.2 (24G325),
x86_64, CMake 3.31.9 (`~/.local/tools/cmake-3.31.9-macos-universal`),
ftxui 7.0.3 from `/usr/local` (Intel Homebrew). The pre-existing `build/` tree
was moved aside to `build/pre-t21/`; every build below is fresh.

### What changed

- `.github/workflows/ci.yml` — the core-only FTXUI check used to grep
  `build/core-only/*` in a step **before** Configure, where a fresh checkout
  has no files: missing files, suppressed errors, a pass that verified nothing.
  The check now runs **after** configure and build via
  `scripts/check-core-only-deps.sh`, which:
  - fails when an expected artifact is missing (`libdbexplorer_core.a`,
    `dbexplorer_core_tests`, `dbexplorer_history_writer`,
    `CTestTestfile.cmake`, `compile_commands.json`),
  - inspects the **generated** compile dependencies
    (`compile_commands.json`) and link dependencies (per-target `link.txt`
    files) for ftxui — not a blanket cache grep; the cache legitimately names
    ftxui in `CMAKE_DISABLE_FIND_PACKAGE_ftxui` itself,
  - fails if any UI artifact (`dbexplorer`, `dbexplorer_ui_tests`) was
    generated, and verifies the cache says `DBEXPLORER_BUILD_UI:BOOL=OFF`.
  The core-only job also configures with
  `-DCMAKE_DISABLE_FIND_PACKAGE_ftxui=TRUE`, so discovery is disabled rather
  than merely unused. `CMakeLists.txt` now reads that variable in the
  UI-disabled branch and reports it (`FTXUI discovery disabled for this
  core-only configuration ...`), so the flag no longer produces a
  "Manually-specified variables were not used" CMake warning; re-ran the
  core-only configure/build/test after the change: 19/19 pass, dependency
  check OK, and the debug/release/no-tests reconfigures are warning-free.
  Dependency prefixes stay portable (`/usr/local;/opt/homebrew` in the base
  preset; the FTXUI 7.x range is checked at configure time in
  `CMakeLists.txt`, warning outside it).
- The same workflow now:
  - runs the registered label regressions (`pty`, `fault`, `process`) after the
    main CTest run in every applicable job, asserting each label selects a
    non-empty inventory (`^Total Tests: [1-9]`) — an empty selection fails the
    job instead of silently skipping; UI jobs run all three labels, the
    core-only job runs `fault` and `process` (its `pty` selection is
    legitimately empty: the driver needs the UI executable),
  - adds a **no-tests** job: configure, build, then assert application-only
    output — `dbexplorer` exists, no test executable/history-writer/pty-driver/
    Catch2 library generated, `ctest -N` registers `Total Tests: 0`, and no
    test target appears in `--target help`.
- No trailing whitespace remains in the workflow (the review's whitespace
  finding); the file parses as YAML and ends with a newline.
- The `App::load_schema()` nodiscard warnings are not reproducible on the
  current tree: the cache warm-up references carry `[[maybe_unused]]`
  (`src/ui/app.cpp:348–349`), and all four fresh builds below compiled with
  **zero compiler warnings** (the only warning-class line in the full log was
  the CMake unused-variable notice for `CMAKE_DISABLE_FIND_PACKAGE_ftxui`,
  since fixed above).
- `docs/development.md` — the CI section now describes the after-build checks,
  the no-silent-skip label runs and the no-tests job; it documents the negative
  control (below). The delivery-gate table gained the `no-tests` row. T20's
  configure-before-build and subshell-HOME corrections were already in place
  and were not reworded; every command in the guide was re-run as written
  (below).

### Commands and results (all observed on this host)

Fresh `build/debug` via the guide's block, verbatim (`cmake --preset debug`;
`cmake --build --preset debug -j`; disposable-HOME subshell `ctest --preset
debug --output-on-failure`):

| run | result |
| --- | --- |
| `debug` full CTest | **54/54 pass** |
| `release` (fresh, guide presets) + `ctest --test-dir build/release -N/-L pty` | inventory 27; **27/27 pass** |
| `ctest --test-dir build/release -N/-L fault` and `-L fault` | inventory 13; **13/13 pass** |
| `ctest --test-dir build/release -N/-L process` and `-L process` | inventory 5; **5/5 pass** |
| `core-only` configured with `-DCMAKE_DISABLE_FIND_PACKAGE_ftxui=TRUE`, built, tested | **19/19 pass** |
| `scripts/check-core-only-deps.sh build/core-only` | **pass** — 4 generated link lines and all compile commands free of ftxui |
| `no-tests` configure+build+CI assertion block (verbatim) | **pass** — app present, `Total Tests: 0`, no test artifact or target |

Full log: `build/t21-local-gate.log` (driver script kept beside it at
`build/build.pre-t21-driver.sh`); driver exit status 0.

### Negative controls (the checks must be able to fail)

| control | command | observed |
| --- | --- | --- |
| missing expected artifact | copy of `build/core-only` with `libdbexplorer_core.a` removed, then `scripts/check-core-only-deps.sh <copy>` | exit 1: `missing expected artifact: ... (was the build run?)` |
| tainted link line | same copy with `-Lftxui` appended to `CMakeFiles/dbexplorer_core_tests.dir/link.txt` | exit 1: `generated link line references ftxui: ...` |
| empty label selection | the CI label loop with `label=pty` against `build/core-only` | exit 1: `label 'pty' selected no tests` |

The documented negative control in `docs/development.md` (CI section) was run
as written: positive check exit 0, artifact-removed check exit 1.

### Not verified

macOS arm64, Linux and every remote CI job remain **configured, not observed**:
no CI run has been recorded for this repository. The sanitizer preset was not
re-run in this task (it is part of the T22 final gate). The `sanitize`-job
claim in the workflow is unchanged: no result has been recorded for it either.

## Task T22 — Final acceptance re-run and the review gate

Delivered 2026-12-23 on the verified Intel host (macOS 15.7.2, x86_64, Apple
Clang 17, CMake 3.31.9, ftxui 7.0.3). This session ran no implementation change
beyond one reflowed inline code span in this file.

### Fresh-output gate, run verbatim

New directories under `build/blocker-gate.V5reg1`, CMake's local bin directory put
on `PATH` before a disposable `HOME` was installed, and the same `-B` directory
configured, built and tested:

| check | result |
| --- | --- |
| `debug` | 54/54 pass |
| `release` | 54/54 pass |
| `sanitize` | 54/54 pass |
| `core-only`, `-DCMAKE_DISABLE_FIND_PACKAGE_ftxui=TRUE` | 19/19 pass |
| `no-tests` | app built, `Total Tests: 0`, no test artifact and no test target |

The inventories written by the gate (`test-inventory.txt` per directory) recorded
54 UI-enabled entries, 19 core-only, 27 `pty`, 13 `fault`, 5 `process` — that run's
count, superseded by the correction round below, which added
`ui_cancel_midflight_tests` (see the note at the top of this file).

### Registered regressions and concurrency

- Fresh-Release inventories `ctest -N -L pty|fault|process`: 27, 13, 5; the
  core-only `pty` selection is empty, as designed. Targeted runs: Release
  `pty` 27/27, `fault` 13/13, `process` 5/5; core-only `fault` 13/13,
  `process` 5/5.
- Two full Release CTest invocations at the same time, each with its own
  disposable `HOME`: 54/54 and 54/54, both exit status 0.
- `scripts/check-core-only-deps.sh` against the fresh core-only directory: pass.
  Negative control (copy with `libdbexplorer_core.a` removed): exit 1.
- The maintained `docs/development.md` commands run verbatim (`cmake --preset
  release`, `cmake --build --preset release -j`, subshell-`HOME`
  `ctest --preset release --output-on-failure`): 54/54, exit 0.
- Direct binaries on the fresh Release tree: core 232 cases / 7898 assertions,
  UI 110 cases / 3225 assertions.

### Review gate

The AGENTS.md pre-commit review was run in a session separate from the
implementation sessions, against the complete tracked diff and every new file.
One low-severity finding was raised and fixed here (this file's dependency-prefix
code span was split across two lines, so the prefix path rendered with a spurious
space); the corrected area was re-checked. No findings remain open.

**Nothing is committed.** The decision to commit belongs to the user, and macOS
arm64, Linux and every remote CI job remain configured but unobserved.

## Task T23 — Background worker shutdown is lifetime-safe (audit follow-up)

### The finding

`BackgroundWorker::shutdown()` detaches its thread when the settle window
expires, and nothing kept the `App` alive behind it: submitted jobs captured
`this`, read worker members through the app's pointers and delivered through a
mailbox that lived inside the app. A task that ignored cancellation for the
whole window could therefore reach an `App` that was already being destroyed.
This was raised as a source finding, not a reproduced crash.

### What changed

- `App::Mailbox` (`include/dbexplorer/ui/app.hpp`, `src/ui/app_background.cpp`):
  the mailbox moved out of the app's own storage into a shared control block
  that every submitted task carries a copy of, so it outlives the app.
  `shutdown_background_workers()` — the first statement of `~App()` — retires it
  before touching a worker: a result that arrives afterwards is counted as
  dropped and discarded, and whatever is already queued is discarded unread, so
  no closure is ever run against a destroying app.
- Tasks no longer carry `App*`. Each job captures the mailbox, the worker's
  cancellation token, the connection's error text and a `publish` applier built
  on the main thread; `this` exists only inside that applier, which the mailbox
  runs on the main thread or drops. The transfer progress hook is copied at
  submit time instead of being read from the app on the transferring thread.
- `BackgroundDeliveryRecord` publishes posted/applied/dropped counts and is
  owned by the mailbox, so they stay readable after the app is gone.
- `BackgroundWorker` gained `wait_stopped()`, a barrier on the thread's own
  completion, and its ownership contract now states plainly that a detached task
  may outlive the caller and must not depend on it.
- `App::set_shutdown_settle_timeout()` injects the bounded deadline a test needs
  instead of waiting out the production 30 s.

### Verification (this host, Intel macOS 15.7.2, Apple Clang 17)

- `cmake --build build/debug -j4`: exit 0.
- Subshell-`HOME` `ctest --test-dir build/debug --output-on-failure`: 54/54,
  exit 0. UI binary: 118 cases / 3301 assertions, exit 0; no test removed.
- `cmake --preset sanitize`, `cmake --build build/sanitize -j4`, same `ctest`:
  54/54, exit 0 (ASan+UBSan), including the two new cases.
- New regressions in `tests/test_ui_background.cpp`, `[shutdown][regression]`:
  a worker held past an injected 20 ms deadline finishes on its own thread and
  closes its connection there (`wait_stopped`), and a worker held past the
  deadline while its app is destroyed delivers into a retired mailbox —
  `applied() == 0`, `posted() == 0`, `dropped() == 1`. Both drive barriers,
  never sleeps.
- Negative control: with `mailbox_->retire()` disabled the second case fails
  deterministically (`wait_for_dropped` times out, exit 42), so the test can
  fail.

Maintained docs updated in the same change: `docs/architecture.md`
("Threading and data flow" → shutdown and task lifetime) and
`docs/ui-and-limits.md` ("Background operations").

## Correction round — T18 reopened (2026-12-23, later the same day)

The records above were accepted, then reopened: an independent read-only review
of the working tree found five things the accepted claims did not cover, and the
phase-18/T18 closure was retracted for those items. T18 was reopened and corrected in
seven delegated tasks (`T18-R1` – `T18-R7`), then re-gated. This section is the
delivery record for that round; the scope records are
`specs/wip/tasks.md` and the T18/T22 entries in
`specs/wip/blocker-fix-tasks.md`.

### What was found and how each was closed

| finding | task | what changed | how it was verified |
| --- | --- | --- | --- |
| 1. a cancelled import could commit rows while the UI reported nothing was committed | `T18-R1` | the import checks cancellation before its `COMMIT`; a cancellation that lands after the commit is reported as `TransferResult::cancelled_after_commit`, with the committed row count | `tests/test_export_service.cpp` `[export][cancel][import][regression]` cases (726, 1290, 1395, 1437); the standalone probe |
| 2. a cancelled export could publish a file the UI described as unpublished | `T18-R2` | cancellation is honoured at the last reversible point (`cancelled_after_publish`); the status messages are derived from the result, not from the worker's flag | `tests/test_export_service.cpp:1538`, `:1566`, `:1600`, `:1634` (publishes nothing) and `:1670` (a post-publication cancellation is reported as the published file) |
| 3. worker shutdown could outlive the app | `T18-R3` | the mailbox became a retire-first shared control block; regressions under `[shutdown][regression]` | `tests/test_ui_background.cpp`; negative control recorded with it |
| 4. the 1M-row budget fixture was unowned and left a ~200 MiB database behind | `T18-R4` | process-static fixture with destructor and `atexit` cleanup | full-suite runs with identical `dbexplorer_*` temp listings before and after |
| 5. cancellation was proven around a statement, not inside one | `T18-R5`, `T18-R7` | thread-local progress-probe seam (null in production) plus `tests/test_ui_cancel_midflight.cpp`; the boundary cases were rewritten on a post-transfer seam after the review found the first version vacuous | 15 `[cancel]` cases, 152 assertions, rc 0 — measured on `build/debug` 2026-12-23 |

`T18-R6` closed the hygiene findings from the gate report: export destinations in
UI tests are held by `FileGuard`, the `-Wsign-compare` warning is gone and every
documented label command carries `--no-tests=error`, so an empty selection exits 8
instead of 0. The warning-free claim is measured in the **final** gate, not in the
earlier one: `build/reopen-audit/gate-final-report.md` with its build logs under
`build/reopen-audit/final-gate3/logs/` (round 3) carry `grep -c warning` = 0 in
every build log. The earlier round's `build/reopen-audit/gate-report.md` is where the warning
was recorded (finding F5, one `-Wsign-compare` warning per UI build, "builds are
not warning-free"); that report evidences the fresh-directory re-verification
below, not the warning-free claim.

**`T18-R5` is parent-verified, not registry-accepted.** That worker returned no
structured self-verification report, so no acceptance could be recorded against
its task ID; the parent verified it directly instead.

### Re-verification

The corrected tree was gated from fresh directories, three times. The first round
is `build/reopen-audit/gate-report.md` with logs and exit codes in
`build/reopen-audit/gate2/`, the second is preserved at
`build/reopen-audit/final-gate/report-round2.md` with evidence in
`build/reopen-audit/final-gate/`, and the final round 3 is
`build/reopen-audit/gate-final-report.md` with its evidence in
`build/reopen-audit/final-gate3/`. All three report: 55/55 on fresh `debug`, `release`
and `sanitize`; 19/19 `core-only`; `no-tests` builds with zero registered tests
and no test artifact or target; the core-only dependency check passing and its
missing-artifact negative control failing as intended; `pty` 27, `fault` 13 and
`process` 5 targeted runs; two simultaneous Release runs 55/55 each; the
`docs/development.md` commands run verbatim. The standalone cancellation probe
`build/reopen-audit/transfer-probe.cpp` exits 0. Round 2's only non-zero
exit code was its verbatim `cmake --build --preset core-only`, and that failure was
stale local build state rather than the tree: the directory was removed, a fresh
`core-only` configure/build/CTest passes 19/19, and it does not reproduce in round 3.

The independent read-only review raised 7 findings. The high one (vacuous boundary
tests) and the medium one (a flag-only export branch) were closed by `T18-R7`, and
the re-review of those corrections confirmed both closed and its four low findings
were closed by `T18-R9` (a documented post-transfer seam contract whose call site
turns a throwing hook into a result warning, the `docs/architecture.md` captures
list, the evidence citations and the F1 record). Nothing is committed.

### Still open or not verified after this round

- macOS arm64, Linux and every CI job: configured, not observed.
- The `no-forkpty` fallback and rendered-frame behaviour on a real Linux terminal:
  not verified (recorded under "Limits and known gaps" in
  [ui-and-limits.md](../ui-and-limits.md)).
- 495 leftover `dbexplorer_*` temp entries (~15.9 GiB) from runs before `T18-R4`,
  deliberately not deleted; cleanup command in
  [development.md](../development.md#troubleshooting).
- The mid-flight progress probe stays installed but disarmed on a worker thread
  until the next gate call clears it; accepted as harmless. The canonical
  description is in [development.md](../development.md), "Cancelling a statement
  that is executing".
