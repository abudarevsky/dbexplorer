# Phase 13 — bind edits to displayed data and preserve session truth

Delivery history for the current task ([`specs/wip/implementation-plan.md`],
gitignored). Findings being closed are described in
[`../../specs/done/implementation-review-2026-12-21.md`](../../specs/done/implementation-review-2026-12-21.md)
(L01–L04, L10, L17).

## Task 13.1 — identity-bound edits and one-transition DDL relist (L01)

### Current behavior

The browser page is bound to an object **by name and kind**, never by its
position in the sidebar.

- `App::find_object()` locates an object in the current list. `refresh_objects()`
  (F5) and `refresh_objects_after_script()` (after any script that ran at least
  one statement) capture the displayed object's name and kind *before* rebuilding
  the list, then either rebind or clear.
- `App::clear_browser_selection()` drops page, row identity, cursor, schema,
  definition, sort column and the applied filter in one transition and reports why
  (for example `alpha is no longer in the database; …`). The filter *text* stays in
  its buffer so it can be re-applied.
- `App::rebind_browser()` re-derives the page, key identity, schema and definition
  for the object now selected. A sort column or applied filter the relisted object
  cannot support is dropped with an explicit note instead of silently changing the
  page's meaning.
- The relist notice is returned to `App::execute_query()` and is **not**
  overwritten by the ordinary "N rows changed" summary.
- Mutations are refused when the captured identity is not the displayed object:
  `App::identity_matches_current()` guards cell editing (`F4`), row deletion
  (`d`/`Del`), the edit prompt's answer and the delete confirmation, and
  `DataEditor::update_value()` / `delete_row()` throw when
  `RowIdentity::table` differs from the target table. The editor check runs before
  any transaction is opened, so a refusal leaves no pending state.

Limitation: SQLite exposes no stable object identity to the SQL layer, so a relist
can only rebind by name. `ALTER TABLE alpha RENAME TO gamma` therefore clears the
browser and names the vanished object; the user picks `gamma` again. A recreated
table (`DROP` + `CREATE`) *is* rebound, because the name matches again.

Fixed while verifying this task: the browser never focused its object list
(`Panel::Structure` was unreachable), so switching tables was impossible. `F6`,
already documented as the pane switch, now toggles between the object list and the
data pane in the browser view (`src/ui/app.cpp`, `handle_browser_event()`).

### Regressions

`tests/test_ui_keyboard.cpp`:

- `Dropping the displayed table clears the page instead of retargeting an edit`
  (the L01 reproduction: `beta` sits at alpha's index and is not modified)
- `A recreated table rebinds the browser to the new object`
- `Renaming the displayed table clears the browser instead of keeping stale rows`
- `A sort column that no longer exists is dropped, not silently reused`
- `F6 focuses the object list and moving it rebinds the page`

`tests/test_data_editor.cpp`:

- `An identity captured for another table is refused`

`tests/test_data_editor.cpp` is now registered in `CMakeLists.txt`, so the five
existing editor cases and the new one run in the default test target (the rest of
the L17 test-seam work stays with task 13.5).

### Verification

`debug`, `release`, `sanitize` and `core-only` presets configured, built and
`ctest`-tested in a disposable `HOME`: 6/6, 6/6, 6/6 and 1/1 passed. Direct runs:
core 122 cases / 606 assertions, UI 24 cases / 178 assertions.

## Task 13.2 — transaction truth and whole-rollback reporting (L02)

### Current behavior

- `DataEditor::reconcile_after_statement()` runs after every mutation and on every
  failure path, and re-reads `Database::in_transaction()` instead of trusting the
  session flag:
  - transaction gone → pending state dropped and `rollback_notice()` records the
    loss (`SQLite rolled the whole transaction back: N pending change(s) were
    lost. A savepoint cannot contain ON CONFLICT ROLLBACK or RAISE(ROLLBACK).`);
  - session open but nothing pending (a mutation that failed before changing
    anything) → the session is closed, so no write lock or phantom "unsaved change"
    is left behind.
- `App::mutation_failure_suffix()` builds the only message a failure may produce:
  the loss notice when the backend rolled back, "earlier pending changes are
  untouched" only when there really were pending changes, and nothing otherwise.
  The old code printed "untouched" even when nothing was pending.
- `commit_changes()` closes an empty edit session instead of answering "Nothing to
  save" forever, and a failed COMMIT reports the connection's real state ("still
  open" / "no open transaction") rather than assuming one.
- The status line shows `connection: transaction open, not owned by the grid
  editor` when the connection holds a transaction the editor does not own.

### Regressions

`tests/test_data_editor.cpp`: `An ordinary constraint failure keeps the pending
edits`, `ON CONFLICT ROLLBACK ends the whole transaction and is reported`,
`RAISE(ROLLBACK) from a trigger ends the whole transaction`,
`A failed first mutation does not leave an empty session`.
`tests/test_ui_keyboard.cpp`: `A failed first insert leaves no session blocking
SQL`, `A backend whole-transaction rollback is reported as a loss`.

## Task 13.3 — cell-edit fidelity (L04)

### Current behavior

An edit prompt acts on the cell it was opened for, and answers against the **stored**
value rather than the display string:

- The target (table, row identity, key values, column, stored value and the pre-filled
  text) is captured in `App::pending_cell_edit_` when the prompt opens. On submit the
  app re-checks that the displayed object, the selected column and the row's key values
  still match; if the page moved under the prompt, the answer is refused.
- **Unchanged prompt writes nothing.** Accepting the pre-filled text no longer stores
  the display string, so a BLOB placeholder and a rounded REAL can never reach the
  database ("Value unchanged: nothing was written").
- **BLOB cells are refused when the prompt opens**, with the blob size in the message,
  instead of being rewritten as text.
- Empty text means NULL by design — except for a key column, where it is refused
  ("the row would lose its identity").
- Typed text is bound as text and the column's SQLite affinity decides the stored type;
  no type is inferred from the content.
- `database::operator==(SqlValue, SqlValue)` compares storage class and value exactly,
  which is what "did this value really change" has to use.

### Regressions

`tests/test_ui_keyboard.cpp`: `An untouched BLOB edit is refused and the bytes stay`,
`An untouched REAL edit writes nothing`, `A typed edit stores the text, and empty
stores NULL`, `A key column cannot be emptied into NULL`.
`tests/test_sql_value.cpp`: `Exact value comparison ignores display rounding`.

## Task 13.4 — modal and view routing (L10)

### Current behavior

- `App::handle_inspect_event()` is a real overlay handler: it scrolls on arrows and
  PageUp/PageDown/Home/End, closes on Escape/Enter/F4/`q`, and **consumes every other
  key**. Previously the inspector only intercepted scrolling, so `d` behind it opened a
  delete confirmation for the grid underneath.
- Every view now has an explicit route before the browser grid sees anything:
  `DatabaseInfo` → `handle_database_info_event()` (which existed but was never
  dispatched), `Schema` → `handle_schema_event()`, `Editor` → `handle_editor_event()`,
  otherwise the browser. `F5` and `F9` are handled per view instead of globally.
- `CtrlS`/`CtrlZ` are global only while the editor session is open (settling pending
  work belongs to no view); in the browser they report "Nothing to save" /
  "Nothing to roll back" instead of doing nothing. `CtrlF` moved to the browser handler.
- Escape on a confirmation dialog now says "Cancelled" instead of leaving silence.

### Regressions

`tests/test_ui_keyboard.cpp`: `The inspector consumes keys instead of reaching the
grid`, `The database-info view handles its own keys`, `Typing in the SQL editor never
edits the browser grid`, `Every overlay blocks the grid underneath`.

## Task 13.5 — UI test seam (L17, UI part)

### Current behavior

- `App` takes an optional `history_path`; every UI test points it at a temporary file,
  so running the suite no longer writes the real `~/.dbexplorer` history. (Running the
  suite under a disposable `HOME` is still required for the core suite.)
- `App::press()` runs the same exit check the screen loop does
  (`dispatch_event` + `settle_exit`), so tests observe quit semantics instead of
  assuming them. `exit_callback_` is only wired by `run()`.
- `UiSnapshot` now exposes `pending_changes`, `session_open`, `exit_pending` (a quit
  waiting for its y/n answer), `exit_requested` (sticky) and `confirm_action`, so a
  test can assert on real state rather than on the status line.

### Regressions

`tests/test_ui_keyboard.cpp`: `A quit with pending work waits for an answer and
discards on n`, `A quit can commit the pending work first`, `Escape cancels the quit
and keeps the pending work`, `A clean quit is granted immediately`, `Query history
goes to the isolated file, not the user's`.

## Task 13.6 — guarded exit on every supported path (L03)

### Current behavior

- **SQL transactions guard the exit.** `App::request_exit()` checks the grid session
  first and then the connection: a script that ran `BEGIN` without `COMMIT` opens
  `ConfirmAction::QuitWithOpenTransaction` ("y = COMMIT it, n = roll it back and
  quit"). Before, F10 exited straight away and SQLite rolled the work back with no
  word about it.
- `App::settle_connection_transaction()` is the single place that ends such a
  transaction. It re-reads the connection afterwards and reports what happened
  ("Committed the open SQL transaction", "Rolled back…", or the failure message with
  the transaction still open), reloads the page, and only then grants the exit.
- The SQL view can settle the transaction it opened: `CtrlS` commits, `CtrlZ` asks
  first (`ConfirmAction::RollbackOpenTransaction`) and declining leaves it alone.
- `UiSnapshot` gained `connection_transaction_open` and `editor_owns_transaction`, so
  a test checks the connection instead of the status line.
- **Signal handling (corrected 2026-12-22).** Earlier versions installed a
  watcher before FTXUI overwrote the SIGINT disposition, then treated every
  SIGHUP as terminal loss. The loop now installs the watcher after startup;
  both signals request guarded quit on a live terminal. See the
  [measured contract](../development.md#the-exit-contract-as-measured).
- **Honest limits.** `SIGKILL` and a power loss cannot be caught. A terminal that is
  *gone* can be noticed but not answered, so it follows the loss policy: roll back,
  release the lock, end. `SIGTERM` is not intercepted at all (see
  `docs/ui-and-limits.md`). EOF on stdin is not a key event in raw mode, so no exit
  path is claimed for it; the app is driven by keys, and the exits are the guarded
  ones above plus the loss policy.

### Regressions

`tests/test_ui_keyboard.cpp`: `Quitting with an open SQL transaction asks instead of
dropping it`, `Quitting can commit the open SQL transaction`, `Escape leaves an open
SQL transaction alone`, `The SQL view settles the transaction it opened`,
`A real SIGINT is delivered to the watcher, not to the process`.

## Task 13.7 — phase gate

Full gate green on all four presets in a disposable `HOME`:

| Preset | Result |
| --- | --- |
| `debug` | 6/6 CTest |
| `release` | 6/6 CTest |
| `sanitize` | 6/6 CTest |
| `core-only` | 1/1 CTest |

Counts after phase 13: core 127 test cases / 640 assertions, UI 44 test cases / 295 assertions.

The maintained topic documents (`docs/architecture.md`, feature pages,
`docs/development.md`) do not exist yet; building them from these phase notes is
phase 18 (L18). This phase updated the index in `docs/README.md` and kept
`docs/phase-13/notes.md` as the single explanation of the new behavior.

## Delivery note — blocker-fix round T01–T05 (2026-12-22)

Supplement to the history above; the maintained guides (`docs/development.md`
"The real-loop regressions" and "The exit contract, as measured",
`docs/ui-and-limits.md` "Ending a session", `docs/editing-and-transactions.md`)
carry the current behavior.

Fixed in this round (V01–V04):

- **T01 / V02:** `settle_connection_transaction()` no longer grants exit
  authority; only the quit flow does.
- **T02 / V01:** `App::run()` disables FTXUI's forced Ctrl+C/Ctrl+Z handling and
  installs the `SignalWatcher` after the loop starts, so raw `Ctrl+C`, delivered
  `SIGINT` and delivered `SIGHUP` on a live terminal all go through the guarded
  quit question. Only demonstrated terminal loss (`POLLHUP` on terminal input
  after a closed master) uses the abandon/rollback policy. `SIGTERM`/`SIGKILL`
  remain outside the guarantee. The PTY driver was rewritten around falsifiable
  claims: post-action freshness boundaries, observation windows, explicit exit
  kinds, terminfo function keys, per-run isolation and four negative controls.
- **T03 / V03:** a relist with no prior selection selects and fully rebinds the
  first selectable object; a vanished object clears selection, page and identity
  together; the definition test snapshots after F4.
- **T04 / V04:** DataEditor validations run before `begin()`; a failed first
  operation releases the empty session, a failure with a prior pending edit keeps
  it open, NULL key components (including composite keys) are refused, a deferred
  FK refusal at COMMIT leaves the transaction open, and SQL-owned transactions
  are never touched by grid refusals. The prior-work metadata/identity matrix is
  complete in `tests/test_data_editor.cpp`.

Fresh-output gate, 2026-12-22 (disposable HOME, new directories under
`build/blocker-gate.7dbTC7`, CMake 3.31.9, Intel macOS):

| preset | result |
| --- | --- |
| `debug` | 32/32 CTest passed |
| `release` | 32/32 CTest passed |
| `sanitize` | 32/32 CTest passed |
| `core-only` | 1/1 CTest passed |
| `no-tests` | application built; 0 registered tests; no test executable or Catch2 target |

Inventory: 32 entries = `core_tests`, `ui_tests`, 26 `pty` entries and 4 `cli_*`
checks. Targeted fresh-Release PTY run: `ctest -N -L pty` lists 26 entries;
`ctest -L pty --output-on-failure` passes 26/26. No commit was made in this
round; phase acceptance is recorded by the parent plan.
