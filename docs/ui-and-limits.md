# UI and limits

## Keys

`F1` lists every shortcut inside the program; that list is the authority. The
README repeats it for convenience.

Notable bindings: `F2` SQL editor, `F3` structure, `F6` switch pane, `F4` edit
cell, `n`/`d` insert/delete row, `Ctrl+S`/`Ctrl+Z` commit/rollback, `F7` export,
`p` import, `F9` database info (with `c` to count rows and `i` to run the
integrity check), `Enter` inspect a value, `[`/`]` page size, `Ctrl+F` filter, `Ctrl+C` cancels a running operation (and requests the guarded
quit when nothing runs), `-`/`=`/`+` narrow and widen the selected column, `0`
returns it to its natural width and `*` resets every width.

## Panes and overlays

Key handling is routed by the focused pane and the open overlay, so a grid key
cannot become a browser shortcut from a modal, and hidden browser actions cannot
fire from the info view.

### Result truncation notices

The `[truncated]` marker and its notice describe the result set that is **on
screen**, not the script that produced it. A script whose first statement was cut
and whose last one fitted the budget shows a complete result and says only that an
earlier statement was truncated, with the number of rows it left behind.

A budget limits retention only: it never cancels a statement, so a cut
`UPDATE ... RETURNING` still changes every row and still reports its real change
count. See [SQL and results](sql-and-results.md#what-an-outcome-reports). A running
operation is cancelled with `Ctrl+C` — see [Background
operations](#background-operations).

## Rendering

Cell text is measured in code points, not bytes and not UTF-16 units. Truncated
text is padded to the exact width it reports, so one wide character in one column
cannot shift every column after it. `U+FE0F` is zero width; the emoji and
dingbat ranges are treated as wide.

Drawing a frame does not query the database: schema loading preloads indexes and
triggers, and the frame is built from state loaded before the frame started.

That claim is measured on rendered frames, not only on state:
`App::render_frame_text(width, height)` rasterises the same element tree the screen loop
draws into a fixed-size buffer and returns its text, and
`tests/test_ui_render.cpp` asserts on those frames at 40×10, 80×24 and 160×50 —
cell boundaries, UTF-8 validity across wide/combining/emoji content, clipping,
resize and the reachability of the selected row and column. Every frame is drawn
with the render probe armed (`database::StatementActivityObserver` on the
connection), so a draw that reached the database is counted, and with
`arm_render_instrumentation(true)` it raises instead of passing unnoticed; the
operations that are *meant* to query (opening, schema loading, F5, a DDL relist,
the info panel) are measured in the same file so the seam cannot pass by reporting
nothing. `UiSnapshot` and the cache hit/miss counters still cover the state behind
the frames.

## Background operations

Long-running work — SQL execution, import/export, the integrity check and the
exact-count request — runs on a worker, never on the UI thread:

- One dedicated thread per operation class (SQL, transfer, check), each owning
  its own `sqlite3` connection, opened and closed on that thread. The main
  thread never touches a worker connection.
- A SQL session (`BEGIN` → DML → `COMMIT` across successive UI actions) stays on
  the same live owning connection, so the transaction identity survives between
  actions; grid editing keeps its own session identity.
- Results are posted to a mailbox and applied only on the thread that drains it
  (the main thread). A worker never touches UI state.
- Cancellation is cooperative and visible: `Ctrl+C` while busy interrupts the
  running statement through the connection's `sqlite3_progress_handler` (a
  transfer checks its cancellation token per record, an export checks it once more
  at the last reversible point before publication, and an import checks it once
  more before its `COMMIT`), waits for the worker to settle, and the status line
  says what was cancelled and what was left untouched. The status is derived from
  the transfer result, not from the worker's cancellation flag alone: a
  cancellation that lands after an import committed is reported as the committed
  rows, and one that lands after an export published is reported as the published
  file with its path and row count — never as "nothing was published"; see
  [import-export.md](import-export.md). A SQLite whole-transaction rollback is
  reconciled and reported, never hidden.
- The busy state is on screen at all times: while a worker runs, the status area
  names it and says `Ctrl+C` cancels.
- Quitting while busy cancels and joins every worker before connections and UI
  receivers are destroyed, so the exit path is deterministic.
- The shutdown wait is bounded (30 s per worker). A task that ignores
  cancellation for the whole window is detached and finishes on its own thread,
  closing its own connection there; it never blocks the UI. A detached task
  cannot apply anything to the app: the mailbox is retired before the workers are
  shut down and a result that arrives after retirement is counted as dropped and
  discarded instead of being applied, while the worker's own code reads only its
  captures and its connection. The applier a task holds is built from `this`, so
  the guarantee is the retired mailbox, not the absence of the pointer. See
  [architecture.md](architecture.md#threading-and-data-flow).
- No operation commits or discards another owner's work: SQL and import are
  refused while grid work is pending, and the refusal is visible in the status.

### How the interruption is proven to land mid-operation

"Cancelling a *submitted* task" is not the same claim as "cancelling a *running*
one", so the tests do not stop at the submit-time busy flag.
`tests/test_ui_cancel_midflight.cpp` (tags `[ui][background][cancel][midflight]`,
CTest entry `ui_cancel_midflight_tests`) arms a progress-handler probe on the
worker thread — a test seam that is null in every production path, described
under "Test seams" in `development.md` — so a test can see the running statement
step and act from inside it. Every assertion is then made against state the
interrupted operation could not hide:

- an `INSERT … SELECT` interrupted from its own progress callback persists
  nothing: a **second connection** sees an empty target table, and the status
  reports no changed rows;
- an interruption inside an open session transaction rolls the whole transaction
  back, including the earlier statement of that session: the connection reports
  no open transaction and the second connection sees no rows;
- an interrupted read leaves another owner's pending work where it was: the grid
  edit stays pending, the store still holds the old value, and a later `Ctrl+S`
  commits the new one;
- a cancellation arriving after an import committed reports the committed rows,
  and those rows are counted on a second connection;
- a cancellation arriving after an export published reports the published file,
  and the bytes on disk are unchanged.

None of these waits on a fixed delay: each waits for a progress callback count,
and the cancellation is requested *from* the progress callback, so the interrupt
cannot land before the statement starts nor after it finished. The two boundary
cases above use a second seam — `App::set_post_transfer_hook`, null in production
and documented under "Cancelling a statement that is executing" in
`development.md` — which runs on the transferring thread after the work has
returned, past the commit or the publication. They assert the cancellation was
delivered (the hook ran with the committed/published row count and the worker's
flag is set) instead of assuming that a request reached an idle worker, and then
match the status against the rows or the bytes.

## Measured interactive budgets

Thresholds recorded **before** measurement, on an Intel macOS 15.7.2 machine
with Apple Clang 17, against this repository's release preset:

| Budget | Threshold |
| --- | --- |
| UI input → frame update latency, p95 over a scripted navigation burst, measured at the event loop | ≤ 100 ms |
| TUI process RSS during a burst with retained results | ≤ 250 MiB |
| Cancellation of a long operation, acknowledged after the key | ≤ 2 s |

Fixture — the generator, kept verbatim so the run is reproducible: a generated
1,000,000-row table with roughly 200-byte payloads,

    CREATE TABLE big (id INTEGER PRIMARY KEY, payload TEXT);
    INSERT INTO big(id, payload)
    WITH RECURSIVE s(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM s WHERE n < 1000000)
    SELECT n, hex(randomblob(100)) FROM s;

at the 100×30 geometry every budget was recorded at: the size the pty scenario
runs the real executable in, and the size the offscreen latency frames are drawn
at.

The fixture is generated once per test process and shared by both cases in that
process; the process that generated it owns it and removes the database, its
`-wal`/`-shm`/`-journal` sidecars and its isolated history file when it ends,
including after a failing run (see "Test binaries" in `development.md`).

Method — what each number actually is, how it was taken, and in which process:

- **Latency** (`tests/test_ui_budget.cpp`, tags `[budget][latency]`): a scripted
  48-key burst — row moves, page moves, column scrolls and the width keys. Each
  sample is one interval **inside the test process**: from the start of
  `App::press(key)` (the dispatch the screen loop uses) to the end of the
  `App::render_frame_text(100, 30)` that follows it, i.e. event dispatch plus
  offscreen frame composition by the same rasteriser the screen loop uses. p95 is
  index `ceil(0.95 × n) − 1` of the sorted samples.
  What that interval is **not**: it is not terminal-to-screen latency. Nothing is
  written to a terminal and nothing is read back — no pty, no terminal emulation,
  no display refresh — and 100×30 is the size handed to the offscreen
  rasteriser, not the size of a terminal. It bounds the UI thread's share of the
  round trip; a real screen adds terminal work this number does not contain.
  `n = 48` samples per run, so the p95 of 48 samples is the 46th smallest value;
  each run is one burst, not a repeated experiment. Two runs per preset were taken
  and the table below gives the range they produced. The burst stays on the first
  pages on purpose: a jump to the last page is a database scan, not a frame
  update.
- **RSS** (the CTest test `pty_budget_rss_million_rows`, not a tag in the UI test
  binary): a **separate process**. `dbexplorer_pty_driver` opens a pseudo-terminal,
  runs the real `dbexplorer` executable in it at 100×30 and drives the scenario
  (fixture setup, `F2`, a 20,000-row query whose result is retained, `F6`, 20
  page-downs, 10 row moves, `F10`), then reads
  `getrusage(RUSAGE_CHILDREN).ru_maxrss` for that child. The reported value is
  the child's **high-water mark of RSS over the whole session** — one number per
  run, not a sample taken during the burst and not an average — which is why it
  can serve as an upper bound for the RSS at any moment of it. The test
  process's own RSS does not count, and it is not the process this number
  describes: the fixture-generating test process is a different one. The 250 MiB
  threshold is enforced in the release preset, where it was recorded; the other
  presets report the measurement (the instrumented builds are not what the
  recorded number describes).
- **Cancellation acknowledgement** (`tests/test_ui_budget.cpp`, tags
  `[budget][cancel]`): also inside the test process, and also not a screen
  latency. The timer starts at `App::press(Event::CtrlC)` and stops when that
  call returns — the workers have settled and the outcome is applied to the
  status. It covers the interrupt, the join and the status update; it does not
  cover drawing the following frame. What makes the number meaningful is the
  state before the key: the statement is known to be **executing**, because the
  `sqlite3_progress_handler` installed on the worker thread has counted the steps
  of that statement (the barrier is at least 64 callbacks, i.e. at least 16,384
  virtual machine instructions of the three-scan statement). `background_busy` is
  not that evidence — it is set when the task is submitted, which says nothing
  about whether a step is running. Nothing in this case is synchronised by a
  fixed delay; the only wait is a bounded poll of a condition.

Results, measured 2026-12-23 on the machine above:

| Measurement | Debug | Release | Threshold |
| --- | --- | --- | --- |
| Latency p95 — 48 samples, key press → offscreen frame at 100×30, in the test process | 1.07–1.13 ms (2 runs) | 0.66–0.70 ms (2 runs) | ≤ 100 ms |
| Cancellation acknowledgement — key press → settled status, in the test process | 0.20–0.27 ms (2 runs) | 0.16–0.24 ms (2 runs) | ≤ 2000 ms |
| Child peak RSS — pty child high-water mark over the whole session | 34.5 MiB | 33.8 MiB | ≤ 250 MiB |

The Release column is what the recorded thresholds describe; the Debug column is
context for the same runs, not a budget of its own.

Scope of these numbers, stated plainly: all three were taken on one machine, on
one day. The latency and cancellation rows are two runs of the UI budget binary
per preset, so they are given as the range those runs produced; the RSS row is one
run of the pty scenario per preset. That is a small sample and it says what was
observed here — not what any other hardware does. The thresholds are one to three
orders of magnitude above the measured values, which is why this is enough to show
the budgets hold on this machine and not a claim about a margin.

## Ending a session

`F10`, `q` in the focused structure panel, raw `Ctrl+C` and delivered `SIGINT`
or `SIGHUP` on a live terminal all request a guarded quit. Pending work prompts
for `y` (commit), `n` (discard) or Escape (cancel quit). An unsuccessful commit
keeps the session open. An ordinary `Ctrl+S` saves without quitting.

`SIGHUP` alone does not mean the terminal is gone. Only demonstrated terminal
loss takes the abandon path: when a closed master also reports a hangup
(`POLLHUP`) on terminal input, no answer is possible, so the UI rolls back
pending work, releases the lock and exits without asking. That is the only
signal path that skips the question. `SIGTERM`, `SIGKILL` and power loss stay
outside the guarantee: SIGTERM is not intercepted, and crash recovery relies on
SQLite, not on `~App` running. See the [measured exit contract](development.md#the-exit-contract-as-measured).

## Limits and known gaps

These are recorded because they are true, not because they are convenient to say:

- **One task per worker class, and no cross-owner coordination.** Each worker
  runs one operation at a time and refuses a second one while busy, and SQL and
  import stay refused while grid edits are pending — no operation commits or
  discards another owner's work, and the refusals are visible.
- **Manual widths live in the session only.** `-`/`=`/`+`, `0` and `*` override
  the computed widths per column and per table, but nothing is persisted: a fresh
  session measures every column again.
- **Panel scrolling is keyboard viewport movement, not a document model.** The
  inspector wraps and scrolls a long value to its end, and the help list and the
  info panel scroll to their last line with the hint pinned; the grid window
  still follows the selection on its own. Frames are drawn offscreen at 40×10,
  80×24 and 160×50 and the scrolling is asserted in `tests/test_ui_widths.cpp`.
- **Offset paging drifts under concurrent writers.** Keyset paging is not
  implemented. Page order is taken from a unique key of the object — its primary
  key when no component can be `NULL`, otherwise the hidden key through whichever
  of `rowid`, `_rowid_` or `oid` is still accessible — and the status line says
  when no such key exists and pages can therefore repeat or skip rows. A total
  order does not protect against another writer moving rows across a page
  boundary.
- **`SIGTERM` is not intercepted.** It ends the process through the default
  disposition, without a question or application-managed rollback.
- **NULL and the empty string are indistinguishable in CSV export.**
- **Exact row counts and integrity checks read the whole database**, so they are
  explicit requests rather than the cost of opening a panel.
- **A grid edit cannot perform a cascading delete.** The change count a statement
  reports includes the rows a foreign-key action wrote beside it, so the editor's
  "exactly one row" rule refuses it. SQL can, and the counts follow it.
- **An indirect write drops every remembered count.** A trigger, or a foreign key
  pointing at the written table, spreads a write to tables that can not be named in
  advance, so the cache does not guess: everything it remembers is dropped.
- **The `no-forkpty` branch is not verified.** When the platform has no
  `forkpty`, CMake registers a loudly failing entry instead of dropping the group
  (`CMakeLists.txt:646–653`). Every `pty` run recorded here had `forkpty`
  available (27/27 on this host), so that fallback — its message and its exit
  status — has never been exercised. **Not verified.**
- **Frames are proven offscreen, not on a real terminal elsewhere.** Every frame
  assertion (`tests/test_ui_render.cpp`, `tests/test_ui_widths.cpp`) draws into a
  fixed-size buffer on this Intel macOS host. Rendered-frame behaviour on a real
  Linux terminal is **not verified**, and the macOS arm64 and Linux CI jobs are
  configured but not observed ([development.md](development.md#ci)).
