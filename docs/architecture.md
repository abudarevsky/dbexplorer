# Architecture

## Layers

```
include/dbexplorer/{database,models,services,ui}   public interfaces
src/database      SQLite backend behind database::Database
src/services      schema, data pages, queries, editing, transfer, history
src/ui            FTXUI application — the only code that includes ftxui
tests             Catch2; core tests and UI tests are separate binaries
```

The dependency direction is one-way: `ui` → `services` → `database`. The core
library (`dbexplorer_core`) links only SQLite and nlohmann/json, so `cmake
--preset core-only` configures, builds and tests with FTXUI absent, and the UI
tests binary is the only thing that needs it.

`database::Database` is the seam. `SqliteDatabase` is the real implementation;
`tests/test_fixture.hpp` provides `CountingDatabase`, which records the SQL it is
given, so service tests can assert on statements without a database.

The same seam carries `database::StatementActivityObserver`: a connection reports
every statement it runs, compiles or re-runs to an observer the caller attaches.
The UI installs one for the whole run and arms it only around the work under
measurement, which is how `tests/test_ui_render.cpp` proves that drawing a frame
issues no queries.

## What each layer owns

**database** — SQLite handles, prepared statements, cursors, value conversion.
It knows nothing about screens, files or user intent.

- `Statement` is an RAII wrapper constructed immediately after
  `sqlite3_prepare_v2`, so exactly-once finalisation is structural rather than
  something each error path remembers to do. How ownership crosses an allocation
  or a constructor, and how long a cursor may live, is described in
  [Statement attribution and statement lifetimes](#statement-attribution-and-statement-lifetimes).
- `SqlValue` is the value model. Integer conversion is checked against the
  representable range: a double that rounds onto 2^63 is not an `INT64`.
- `changes_` is a `std::shared_ptr<long long>`, so the count a statement records
  lands in memory that outlives the `Database` object. The policy that decides
  the number is the one below.

**services** — everything the user asked for, expressed as one operation with a
result that says what actually happened.

- `TableDataService` pages rows; `QueryService` runs scripts and reports outcomes;
  `DataEditor` applies cell/row edits inside one transaction;
  `ExportService` and the CSV importer move data across the file boundary;
  `QueryHistory` persists statements to JSON; `SchemaService`/`SchemaCache`
  hold structure.
- Service results carry honest state: `TransferResult`, `QueryOutcome` and
  `DatabaseStatistics` distinguish "not measured" from zero and "not checked"
  from `ok`.

**ui** — `App` holds the state, translates keys, renders frames. The old
single 2,900-line `app.cpp` is now a set of units that say which of those three
things a file does:

| File | Owns |
| --- | --- |
| `src/ui/app.cpp` | state and controller: opening, loading, navigation, snapshot |
| `src/ui/app_keys.cpp` | key routing per view and overlay, and the screen loop |
| `src/ui/app_editor_session.cpp` | cell edits, insert/delete, commit/rollback, export/import, exit |
| `src/ui/app_background.cpp` | the worker owners, the mailbox that brings results back, and the dispatch/apply pairs for SQL, transfers and checks |
| `src/ui/app_render_frame.cpp` | the frame composition and its offscreen draw |
| `src/ui/app_render_grid.cpp` | column planning, header, rows, object sidebar |
| `src/ui/app_render_views.cpp` | browser, schema, editor, statement report, info panel |
| `src/ui/app_render_editor.cpp` | the SQL editor pane |
| `src/ui/app_render_modals.cpp` | help, prompts, confirmation, export menu, history, status bar |
| `src/ui/app_internal.hpp` | the chrome widths and text helpers the drawing units share |
| `src/ui/background_worker.cpp` | one owner per operation class: its thread, its own connection and the progress-handler cancellation flag |
| `src/ui/frame_renderer.cpp` | the offscreen seam: `Screen::Create(Fixed, Fixed)` + `ftxui::Render` |
| `src/ui/render_probe.cpp` | the record/refuse seam over `database::StatementActivityObserver` |
| `src/ui/signal_watcher.cpp` | the `SIGINT`/`SIGHUP` dispositions, installed after the framework's and routed into the guarded quit path |

Every `render_*` function is `const` and reads state that was loaded before the
frame started. `App::render_frame()` is the element tree the screen loop draws and
`App::render_frame_text(width, height)` is that tree rasterised offscreen, which
is what the frame tests assert on; drawing it is instrumented, so a frame that
reached the database would be counted (and can be made to fail) rather than
merely unnoticed.

## Statement attribution and statement lifetimes

### How many rows a statement modified

One policy decides it — `ChangeAttribution` in
`src/database/sqlite_database.cpp` — and every execution path goes through it.
`execute()` drains a `scan()` cursor, so there are exactly two collectors (a
cursor reaching its end, and `RepeatStatement::run()`) and they cannot disagree.

The policy reads backend metadata around the statement itself:

- `sqlite3_stmt_readonly()` is SQLite's own answer to "can this statement modify
  anything". A read-only statement reports zero whatever any counter holds, which
  also keeps another statement's rows out of the count when two scans of one
  connection are interleaved.
- The difference of `sqlite3_total_changes64()` across the statement: the rows
  this connection's INSERT/UPDATE/DELETE wrote, triggers included, and no other
  kind of statement touches that counter. It is zero for DDL, `EXPLAIN`, `VACUUM`,
  `PRAGMA` and transaction control, and exact for `WITH ... INSERT` and
  `... RETURNING`.

Nothing reads the SQL text. `sqlite3_changes()` on its own cannot be used: it
describes only the most recently completed INSERT/UPDATE/DELETE, so after a
SELECT, a DDL statement or transaction control it still holds the *previous*
statement's number. The leading keyword cannot repair that either —
`; CREATE TABLE u(v)`, a leading comment or `WITH ... INSERT` hide the statement
that actually ran behind the token that was read.

The number is written into the shared cell `Database::changes()` reads, and for a
prepared statement also into its own `changes()`, so all three paths report the
same figure. `sqlite3_total_changes64()` needs SQLite 3.14 (2016) or newer.

One consequence is worth stating: rows written by a trigger that the statement
fired are **included** in the count, because that is what the counter measures.
`sqlite3_changes()` excludes them, so a statement that writes one row through a
trigger that updates another reports 2 here and would have reported 1 there.

A statement that writes rows is measured from its own first step, so a write that
happens between scanning and draining belongs to the statement that wrote it. The
attribution assumes no other statement writes on the same connection *during* one
statement's stepping.

### Who owns a statement, and for how long

- A prepared statement is owned by a `Statement` wrapper from the moment it
  exists. It deliberately has no `release()`: ownership is **moved** into the
  object being constructed (`make_unique<ScanCursor>(..., std::move(prepared),
  ...)`), so a failing allocation, a throwing constructor or a string copy that
  runs out of memory finalises the statement on the way out instead of leaking it
  — and with it the connection, because `sqlite3_close_v2` defers a handle that
  still has statements.
- The connection is a `detail::Connection` shared by the database and every
  statement it hands out. `close()` closes the handle and marks it closed; the
  connection's memory survives until the last outstanding statement is
  finalised.
- Lifetime contract for `RowCursor` and `PreparedStatement`, enforced in code and
  tested in `tests/test_sqlite_boundary.cpp` (including under the sanitizer
  presets):
  - destroying one after its database was closed, moved or destroyed is
    **supported**: the statement is finalised while the connection memory it
    needs is still owned;
  - **reading** one after that is **not supported and refused**: `next()` and
    `run()` throw `DatabaseError` with `SQLITE_MISUSE` instead of touching a
    released handle, and the refusal leaves the cursor finished;
  - statements are move-only. Moving the owning `unique_ptr` transfers the
    statement; a moved-from cursor reports no further rows;
  - two statements from one database share the connection: steps are serialised,
    so interleaving is allowed but never parallel.
- `SqliteDatabase::unfinalised_statement_count()` reports SQLite's own account of
  unfinalised statements (`sqlite3_next_stmt`). The boundary tests use it to show
  that a failure path left nothing behind, rather than inferring it from allocator
  growth.
- Moving a `SqliteDatabase` transfers the connection and the shared count cell.
  `Moving a database carries its connection, and the old object refuses work`
  measures that a cursor and a prepared statement handed out **before** the move
  still run on the connection afterwards, and that the moved-from object refuses
  new work with `SQLITE_MISUSE`.

## Threading and data flow

The UI thread runs the loop and owns the editing session; long-running work runs
on dedicated workers — one thread per operation class (SQL, transfer, check),
each owning its own SQLite connection, opened and closed on that thread
(`src/ui/background_worker.cpp`; the three owners are `sql_worker_`,
`transfer_worker_` and `check_worker_` in `include/dbexplorer/ui/app.hpp`). A
fourth thread delivers signals: `SignalWatcher`
(`include/dbexplorer/ui/signal_watcher.hpp`, `src/ui/signal_watcher.cpp`) takes
the `SIGINT`/`SIGHUP` dispositions and runs a delivery thread that forwards them
into the guarded quit event. The main thread never uses a worker connection; a
worker posts its outcome to a mailbox that only the draining (main) thread
applies, so UI state never changes on a worker thread. Cancellation interrupts a
running statement through the connection's `sqlite3_progress_handler` and is
acknowledged before the result is applied. See
[UI and limits](ui-and-limits.md#background-operations).

**Shutdown and task lifetime.** Every worker shutdown wait is bounded
(`App::shutdown_settle_timeout_`, 30 s by default). When a task ignores
cancellation for the whole window the worker is *detached*: `shutdown()`
returns, the thread finishes the task, closes its connection on its own thread
and exits, and its state stays alive on the thread's own reference. A detached
task can therefore still be running after `~App()` has begun, so two rules make
that safe:

- **The worker thread never dereferences an `App`.** The closure the worker runs
  reads the connection it was handed and only what was captured at submit time
  — the mailbox, the worker's cancellation token, the connection's error text,
  a progress-hook copy and, on the two transfer tasks only, a copy of the
  post-transfer hook (`App::set_post_transfer_hook`, null in production) — and it
  delivers through `post_to_main(mailbox, …)`, never through the app
  (`src/ui/app_background.cpp`, SQL dispatch in `submit_sql_job`;
  `src/ui/app_editor_session.cpp`, session settle at 305, import at 534, export
  at 639). A throwing post-transfer hook is caught at the call site and turned
  into a warning on the result, so the task always reaches its
  `post_to_main(mailbox, …)` (`run_post_transfer_hook`).
- **The one `this` a task holds is the applier, and retirement decides whether it
  ever runs.** Each dispatch also builds a `publish` applier from a `[this]`
  lambda (`src/ui/app_background.cpp:265` and `:413`,
  `src/ui/app_editor_session.cpp:301`, `:530` and `:634`), so the posted closure
  does carry a path back to the app. What makes that safe is the order of
  shutdown, not the absence of the pointer: the mailbox is retired first and a
  retired mailbox is never drained, so the applier either runs on the main thread
  before retirement or is discarded unread.
- **The mailbox outlives the app and is retired first.** `App::Mailbox` is a
  shared control block every task holds a copy of; `shutdown_background_workers()`
  — the first statement of `~App()` — retires it before touching a worker. After
  retirement a posted result is counted as dropped and discarded, and whatever is
  already queued is discarded unread, so no closure is ever run against an app
  that is being destroyed. `BackgroundDeliveryRecord` publishes the posted /
  applied / dropped counts, and it is owned by the mailbox, so a test can still
  read them after the app is gone.

The result: no detached thread can reach the `App` or anything it owns, the main
thread is never blocked on a task that ignores cancellation, and a worker
connection is still created and closed on the thread that owns it.

Data reaches the screen as: SQLite statement → `RowCursor` → `database::SqlValue`
(`include/dbexplorer/database/sql_value.hpp`) → service result → `App` state →
`App::render_frame()` → FTXUI element. `App::UiSnapshot`
(`include/dbexplorer/ui/app.hpp`) is **not** part of that rendering path: it is a
read-only copy of the state, a test seam that is how keyboard-level tests assert
on behaviour without a terminal or a frame.

## Invariants that tests protect

- A row is addressed by its complete primary key, never by a page offset and
  never by the hidden rowid — see `docs/editing-and-transactions.md`.
- A page order is claimed only when a unique key makes it total, and an object
  with no such key says so instead of promising one — `row_identity` in
  `src/services/table_data_service.cpp`.
- Every file write goes through one publication rule — see
  `docs/import-export.md`.
- A database is closed in one place; the change count is reset there with
  `set_changes(0)`, not by assigning a null pointer.
- A statement is finalised exactly once, and no statement is stepped after its
  database is gone — see
  [Statement attribution and statement lifetimes](#statement-attribution-and-statement-lifetimes).
- Tests never touch the real home directory; see `docs/development.md`.
