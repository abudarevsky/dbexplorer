# Phase 17 — Cache, rendering and responsive operations

Findings closed by this phase: **L14** (cached counts and browser state do not
follow local mutations, and ordering is not derived from actual keys) and **L15/L16**
(responsiveness, separation, and the Unicode layout contract).

## Task 17.1 — Counts follow what the database did (L14)

`SchemaCache` memoised `COUNT(*)` per table and offered only whole-cache
invalidation, so a write left a number on screen that was already wrong: the direct
probe in the review was a count of **1 after an insert into a table holding 2**.
Worse, inserting row 51 into a 50-row table left that row unreachable until F5,
because the pager computed its page count from the stale total.

Two things changed.

**Invalidation now follows the write, not just the structure.** `SchemaCache`
gained `invalidate_rows(table)` and `invalidate_row_counts()`. The App drops every
cached count after a committed edit, after a rollback, after a CSV import, and after
a SQL script that changed anything. Whole-cache rather than per-table invalidation
is deliberate in three of those four places: a trigger can write to a table other
than the one being edited, and a script can write anywhere. Guessing which tables a
write touched would be a second source of truth about the same thing.

**Filtered counts are cached by their inputs.** The old comment said a filtered
count "cannot be cached" because it depends on the filter text — which is an
argument for keying it by the filter, not for recounting on every page. The cache
now remembers a filtered count under `table + filter`, bounded to 64 entries so a
session that types through many filters cannot grow it without limit. The
measurement stays in `TableDataService::count_rows()`, the only thing that knows
what a filter means here; the App asks for a memoised value, measures once on a
miss, and remembers it. Paging a filtered result no longer repeats the same
`COUNT(*)`.

A filtered count is *not* served from the unfiltered total — `row_count(table)` and
the memo are separate, and `invalidate_rows()` drops both for that table.

Tests: `A committed insert reaches the new last page without a refresh` (50 rows,
insert, commit, total 51, PageDown shows the 51st row, discard, PageUp back to 50)
and `A remembered filtered count is dropped with the table it belongs to`.

## Task 17.2 — Ordering from the keys that exist (L14)

Paging adds `rowid` as a tie-breaker so equal sort values cannot repeat or vanish
between pages. That was applied unconditionally, with one guard for
`WITHOUT ROWID`:

```cpp
if (!schema.without_rowid) sql += ", rowid " + direction;
```

Three cases defeat it:

- **A view has no rowid.** The query then fails outright, or orders by nothing at
  all while the pager still assumes a total order.
- **A real column named `rowid`** (or `_rowid_`, `oid`) shadows the hidden key, so
  the tie-breaker becomes a column that need not be unique — a stable-looking
  `ORDER BY` over an ambiguous key.
- **`WITHOUT ROWID`** was excluded from the tie-breaker entirely, leaving the
  primary key unused even though it is exactly the unique key the table has.

`row_identity(schema)` now picks the tie-breaker: `rowid` for an ordinary table,
the primary key columns in key order for a `WITHOUT ROWID` table or a shadowed
`rowid`, and nothing when no unique key is reachable. `TableSchema` gained
`is_view`, read from `sqlite_master.type` alongside the CREATE statement.

When no tie-breaker exists the result carries `order_is_stable = false` and the App
says so in the status line — *"Sorted, but this object has no unique key to tie
equal values together, so pages can repeat or skip rows"*. The rows are still
returned; what is refused is the claim.

**Limits of offset paging, stated rather than implied.** Even with a total order,
`LIMIT/OFFSET` reads rows by position, so a row inserted or deleted by *another
connection* between two page reads shifts every later row by one: a row can be
seen twice or skipped. Nothing in this application can prevent that, and the
overflow checks (`kMaxPageSize`, the `page * page_size` overflow guard) bound the
damage, not the drift. A keyset cursor — paging by "greater than the last key seen"
— would fix it and is not implemented; the honest statement is that pages are
consistent while this connection is the only writer.

Tests: `Sorting reaches every row exactly once across pages` (20 rows, 5 groups of
4, four pages, every row seen once and in sorted order), `A column named rowid is
not mistaken for the hidden key` (unstable without a key, stable through the
primary key once one exists) and `WITHOUT ROWID and views are ordered by what they
actually have`.

## Task 17.3 — Rendering queries nothing (L15)

The claim "rendering performs zero queries" was not true. `render_schema()` drew
indexes and triggers by calling `schema_cache_->indexes_for()` and
`triggers_for()`, both of which load lazily — so the *first frame* after selecting a
table, or after any invalidation, ran `PRAGMA index_list`/`index_info` and a
`sqlite_master` query while drawing. On a slow disk or a locked database that is a
stall inside a frame, and it also meant the cost of drawing depended on how much
schema the table happened to have.

`load_schema()` now loads columns, indexes and triggers together, outside the frame.
Drawing reads what is already there.

**Instrumentation at the boundary.** `UiSnapshot` now carries `cache_misses` and
`cache_hits`, so a test can watch metadata traffic instead of assuming. The claim
is only worth anything if something measures it:

`Drawing the schema view does not query the database` opens the schema view on a
table with an index and a trigger (misses go up — that is the load), moves around
inside the view and back out, and requires the miss count to be **unchanged**; then
F5, the one action allowed to re-measure, must raise it.

Still open at that point, and not claimed as done: the App was still one large
translation unit rather than separate state/controller, grid, editor and modal
units. That split is mechanical but wide, and doing it half-way would leave two
ways to do the same thing. It was done afterwards in T17.3 — see
[architecture.md](../architecture.md#what-each-layer-owns).

## Task 17.5 — Cells that measure characters, not bytes (L16)

**Truncated wide text broke every column after it.** `fit_to_cells()` cut the text
to leave room for an ellipsis, then returned it unpadded:

```cpp
out = truncate_to_cells(text, cells - 1) + "~";
return out;   // "界界" in 2 cells came back as "~" — one cell
```

A two-cell glyph does not fit in the space the ellipsis leaves, so the result was
one cell short and every later column sat one cell to the left. The truncated
prefix is now padded to the exact width, so a fitted cell is exactly as wide as it
claims whatever the content.

**The SQL caret highlighted four bytes.** The editor highlighted `substr(column, 4)`
— four characters in ASCII, and the first two bytes of a CJK glyph otherwise, which
it cut in half and left the rest of the line starting mid-character. It now
highlights one code point, measured by the new `table_layout::code_point_length()`,
so the highlight is the character under the caret and the text after it starts on a
boundary.

**Width ranges were missing the emoji blocks.** `U+2600`–`U+27BF` (misc symbols,
dingbats — the heavy black heart) and `U+2B00`–`U+2BFF` were counted as one cell,
as was the variation selector `U+FE0F` that asks for emoji presentation. Both
ranges are now wide and `U+FE0F` is zero width.

**Documented limits, tested rather than assumed.** A combining acute takes no cell;
a zero-width joiner and a variation selector take none; a joined emoji sequence
(`❤‍🔥`) is measured as the sum of its parts — four cells here where the terminal
draws two. Recognising whole grapheme clusters needs a table this project does not
carry. The count over-reports rather than under-reports on purpose: an over-wide
cell costs some space, an under-wide one shifts every column after it.

**Retained results page now.** PageUp/PageDown in the results pane moved nothing —
the handler had no case for them, and the pane is not a database page but one list
already in memory. They now move the viewport by a screenful, and `render_grid()`
keeps the selection visible, so a 200-row result is reachable end to end.

**Not delivered at that point, and not claimed:** manual per-column widths. Auto-planning keeps
the selected column visible and gives it room, but the user cannot set a width.
It needs a prompt, a persisted per-table setting and a place in the cache
invalidation story; adding it half-done would mean a width the editor sets and the
grid ignores.

**Correction (T19) — a false claim removed from this file.** The paragraph that
used to stand here said that the plan's frame tests could not be written because
ftxui 7.0.3 has no offscreen screen. It was wrong, a review probe disproved it, and
it is removed rather than left on the page with a note under it: no long-term
reader should meet that sentence even quoted.

What the probe found, recorded so the mistake is not repeated: ftxui 7.0.3 *does*
rasterise offscreen — `ftxui::Screen::Create(Dimension::Fixed(w),
Dimension::Fixed(h))` returns a buffer, the **free function**
`ftxui::Render(Screen&, const Element&)` draws into it (it is not a member of
`Screen`, which is why a search for `ScreenDummy`/`ScreenVirtual` found nothing),
and `Screen::ToString()` gives the text. What was actually missing was a seam, not
a capability: the frame composition lived inside the `Renderer` lambda of
`App::run()`.

It is now `App::render_frame()` — the same tree the screen loop draws — and
`App::render_frame_text(width, height)` rasterises it through
`src/ui/frame_renderer.cpp`. `tests/test_ui_render.cpp` asserts on those frames
at 40×10, 80×24 and 160×50, and `App::render_probe_` (a
`database::StatementActivityObserver` on the connection) records or refuses every
statement a draw reaches, so "the frame issues no queries" is measured rather
than assumed. `App` itself is split into state/controller, keys, editor session,
frame composition and four drawing units; see
[architecture.md](../architecture.md#what-each-layer-owns) and
[ui-and-limits.md](../ui-and-limits.md#rendering).

## Task 17.4 — What opening the info panel costs (L15, part)

F9 ran `PRAGMA integrity_check` — a read of the whole database file — and a
`COUNT(*)` over every table, every time the panel was opened. On a large database
that is a multi-second stall presented as "information".

`DatabaseService::collect()` now takes `Options { exact_row_counts, check_integrity }`,
both false by default. The cheap part — page counts, object counts, the file size,
the table list — is metadata SQLite already keeps. The expensive parts are separate
requests, bound to `c` and `i` in the panel, and remembered for the session so F5
refreshes what was asked for rather than silently downgrading it.

An unmeasured count is reported as **-1 and drawn as "not measured (press c to
count)"**; integrity is **"not checked"**, dimmed rather than red. The old code
drew `-1` as "unreadable", which claimed a failure that had not happened, and a
missing integrity result was drawn as if it were a problem.

Tests: `Statistics say what was measured and what was not` and `Opening the info
panel does not scan the database` (the panel reports `not checked` until `i` is
pressed). The pre-existing statistics test asserted the automatic check and was
changed to request it.

### Not delivered then: background operations and cancellation

> **Superseded by T18 (2026-12-23).** Background operations, worker-owned
> connections, progress-handler cancellation, the busy state and the guarded
> shutdown below are now implemented and tested
> (`src/ui/background_worker.cpp`, `tests/test_ui_background.cpp`); the current
> behaviour is described in
> [ui-and-limits.md](../ui-and-limits.md#background-operations). The list that
> follows is the reasoning recorded when this half was still open.

The rest of this finding was **not done** at that point, and the notes did not
pretend otherwise.
Every database operation still runs on the UI thread; there is no worker, no
cancel key and no busy state, so nothing can be interrupted while it is running.

What it would take, and why it was not attempted here:

- A worker thread owning its **own** connection (a SQLite connection is not
  thread-safe, and the grid editor's transaction belongs to the UI connection).
- Results delivered back to the UI thread, with the shutdown path draining or
  cancelling in-flight work before the process exits.
- `sqlite3_progress_handler()` so a long *step* can be interrupted — checking a
  token only between returned rows does not stop a scan that never returns a row.
- A cancellation contract that survives a partially applied statement, which is
  exactly the territory Phases 13 and 14 spent effort making honest.

The database-layer interrupt hook on its own would be unusable: with no worker
there is no thread left to press the key. Adding it as dead code would be a
speculative framework, which the plan explicitly rules out, so this half is
recorded as open rather than half-built.

## Task 17.6 — Delivery gate (superseded by T19 below)

This was the first gate attempt. It was green for what it built, but the phase was
reopened: the "not delivered" list at the end of this section is history, not the
current state — the App decomposition and the frame tests landed in T17.3, and
background operations, cancellation, manual widths and the recorded budgets landed
in T18. The gate that closes the phase is [T19](#task-t19--phase-17-delivery-gate-and-documentation).

Every preset rebuilt from scratch before running (`ctest` does not build).

| preset | result |
| --- | --- |
| `debug` | 6/6 suites pass |
| `release` | 6/6 suites pass |
| `sanitize` | 6/6 suites pass (ASan + UBSan) |
| `core-only` | 1/1 suites pass |

Core: 162 test cases, 6814 assertions. UI: 52 test cases, 344 assertions.

Delivered in this phase: counts that follow a write, ordering taken from the keys
that exist, rendering that queries nothing, cell widths measured in characters, a
results viewport that pages, and an info panel that does not scan the database to
open itself.

Not delivered at that gate, recorded above rather than quietly dropped: background
operations and cancellation (17.4), the App decomposition (17.3), manual column
widths and frame-level rendering tests at fixed terminal sizes (17.5). Each of
those has since been delivered; see T19.

## Task T19 — Phase 17 delivery gate and documentation

The fresh-output gate from the task's verification contract was run **verbatim**
twice from the repository root with CMake 3.31.9 on `PATH`, each time into a new
`build/blocker-gate.XXXXXX` directory with an isolated `HOME` inside it. Both runs
were green; the second is the gate of record because its exit status was captured
(`GATE_EXIT=0`). The gate removed its isolated `HOME` on the way out; both
directories are retained as ignored build evidence.

| preset | CTest entries | result | wall time |
| --- | --- | --- | --- |
| `debug` | 54 | 54/54 passed | 94.2 s |
| `release` | 54 | 54/54 passed | 88.2 s |
| `sanitize` (ASan + UBSan) | 54 | 54/54 passed | 116.6 s |
| `core-only` (FTXUI discovery disabled) | 19 | 19/19 passed | 10.8 s |
| `no-tests` | 0 | application built; no `dbexplorer_core_tests`, no `dbexplorer_ui_tests`, no `libdbexplorer_catch2.a`, no test target in `--target help` |

First run: `build/blocker-gate.Z4cfCz` (same numbers, 93.1 / 90.8 / 117.2 / 9.6 s),
its exit status not captured — its log shows every assertion passing and no error
text. Its directories are the ones the targeted runs below were taken from.

Label inventories (`ctest -N -L <label>`, fresh directories, both runs):

| preset | `pty` | `process` | `fault` |
| --- | --- | --- | --- |
| `debug`, `release`, `sanitize` | 27 | 5 | 13 |
| `core-only` | 0 (empty selection) | 5 | 13 |

Targeted runs on the retained fresh directories, after the unfiltered runs, each
under an isolated `HOME`; every command exited 0:

| command | result |
| --- | --- |
| `ctest --test-dir <gate>/release -L pty` | 27/27 passed (68 s) |
| `ctest --test-dir <gate>/debug -L pty` | 27/27 passed (71 s) |
| `ctest --test-dir <gate>/sanitize -L pty` | 27/27 passed (81 s) |
| `ctest --test-dir <gate>/{release,debug,sanitize} -L process` | 5/5 passed each |
| `ctest --test-dir <gate>/{release,debug,sanitize} -L fault` | 13/13 passed each |
| `ctest --test-dir <gate>/core-only -L process` | 5/5 passed |
| `ctest --test-dir <gate>/core-only -L fault` | 13/13 passed |

The inventory changed in this phase and is now recorded in
[development.md](../development.md): 50 → **54** UI-enabled entries. The three
new entries are the separately visible `ui_background_tests`, `ui_widths_tests`
and `ui_budget_tests` selections over the same UI binary, and the `pty` group grew
by the `pty_budget_rss_million_rows` fixture run (26 → 27). `core-only` is
unchanged at 19 and `no-tests` at 0.

A spot re-measurement of the recorded budgets on the fresh release directory
agrees with the numbers in [ui-and-limits.md](../ui-and-limits.md): latency p95
0.71 ms over the 48-key burst (recorded 0.74 ms) and cancellation acknowledged in
0.23 ms (recorded 0.18 ms), both far inside their thresholds.

Documentation reconciled in this task, against the source and tests rather than
against these notes:

- [architecture.md](../architecture.md) — the unit table now lists
  `app_background.cpp`, `background_worker.cpp` and `signal_watcher.cpp` beside
  the render units, so the file inventory matches `src/ui/`; the threading section
  already described the T18 worker model and was checked against
  `src/ui/app.cpp` (three workers: `sql`, `transfer`, `check`).
- [ui-and-limits.md](../ui-and-limits.md) — the rendering section no longer says
  tests assert on state "rather than on rendered pixels"; it now describes the
  offscreen frame assertions and the armed render probe. Widths, scrolling, the
  cancel/busy contract and the recorded budgets were checked against
  `tests/test_ui_widths.cpp`, `tests/test_ui_background.cpp` and
  `tests/test_ui_budget.cpp`.
- [development.md](../development.md) — the inventory paragraph above.
- This file — the disproved offscreen-rendering claim is removed and labelled as a
  correction (T19), the two "not delivered" sections are marked as the state at
  the time and superseded, and the reopened 17.6 gate is marked superseded by this
  one.

No commit was made and the separate pre-commit review gate (T22) has not been run.
