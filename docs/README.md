# DBExplorer documentation

## Maintained guides

These describe how the program works now. They are updated in the same change
that changes the behaviour.

| Topic | Guide |
| --- | --- |
| Layers, seams, what depends on what, threading, statement attribution and statement lifetimes | [architecture.md](architecture.md) |
| Build, run, test, presets, the delivery gate, CI status | [development.md](development.md) |
| Row identity, the editing transaction, refusals, cache invalidation | [editing-and-transactions.md](editing-and-transactions.md) |
| Statement boundaries, what a query outcome reports, history | [sql-and-results.md](sql-and-results.md) |
| CSV records, import mapping, atomic output, publication, cancellation | [import-export.md](import-export.md) |
| Keys, panes, rendering, and the limits that are still open | [ui-and-limits.md](ui-and-limits.md) |
| Dependency versions, licences, verified and unverified platforms | [dependencies.md](dependencies.md) |

## Delivery history

The phase notes below are a record of what each milestone delivered and what it
left open. They are history: where a guide above and a phase note disagree, the
guide is current. Commands quoted inside older notes may name build targets that
no longer exist; they are kept as written at the time.

| Phase | Notes |
| --- | --- |
| 1 — Project skeleton, SQLite access, sidebar and data viewer | [phase-1/notes.md](phase-1/notes.md), [phase-1/spec.md](phase-1/spec.md) |
| 2 — Pagination, sorting, filtering, schema inspection | [phase-2/notes.md](phase-2/notes.md) |
| 3 — SQL editor, execution, results, history | [phase-3/notes.md](phase-3/notes.md) |
| 4 — Data editing, transactions, CSV/JSON export | [phase-4/notes.md](phase-4/notes.md) |
| 5 — Polish: objects, statistics, inspection, docs | [phase-5/notes.md](phase-5/notes.md) |

Each folder contains the scope that was delivered, design decisions, the exact
build/run/test commands, the acceptance-criteria status and open issues.
Machine specific setup (where CMake came from, the vendored Catch2, FTXUI 7 API
renames) is described in `phase-1/notes.md`.

The phase 1 scope document, moved out of the gitignored `specs/wip/`, is kept as
[phase-1/spec.md](phase-1/spec.md): the original requirements list that the
phase 1 notes are written against.

`phase-6/notes.md` — safe mutations: whole-key row identity, savepoints,
transaction ownership, UTF-8 text buffer, guarded quit.

`phase-7/notes.md` — SQLite boundary hardening: value fidelity, single-statement
API, read-only opens, extended result codes.

`phase-8/notes.md` — CSV import: logical records, validated header, no type
inference, all-or-nothing.

`phase-9/notes.md` — exports: protected targets, confirmed overwrites, atomic
replacement, documented fidelity (BLOB/REAL/duplicate labels) and one-scan
streaming via a lazy row cursor.

`phase-10/notes.md` — SQL execution: parser-owned script boundaries via a
streaming scanner, stop-on-first-error policy, per-statement results and correct
change attribution, a query result pane with its own selection and export source.

`phase-11/notes.md` — responsiveness: schema caching with DDL invalidation, no
per-navigation recount, bounded query result retention, terminal-cell column
layout, scrolling overlays, cooperative cancellation and measured budgets.

`phase-14/notes.md` — transfer safety: canonical database and sidecar protection,
exclusive temporary output, publication-time no-clobber, one cancellation contract,
CSV row cardinality and record bounds, source-position header mapping, attempted vs
committed counts, reusable prepared statements, and a JSON export that fails as a
transfer instead of throwing.

`phase-15/notes.md` — history persistence and test side-effects: a locked
read-merge-write so two instances cannot overwrite each other, missing versus
unreadable versus corrupt history, recovery copies that keep their own names, a
durable UI notice that a query summary cannot replace, and fixtures that leave the
temporary directory as they found them.

`phase-16/notes.md` — SQLite guarantees: a REAL that is not an integer, a
statement owned from the moment it exists — including across a failing allocation —
modification counts read from backend metadata rather than guessed from the SQL
text, a cursor whose lifetime contract is enforced rather than assumed, and a
truncated result that says how many rows it left behind and whether that number is
exact.

`phase-17/notes.md` — cache, rendering and information cost: counts that follow a
write, ordering from actual keys, rendering that queries nothing, a layout that
measures characters instead of bytes, and an info panel that no longer scans the
database to open itself. Background operations and cancellation were recorded
there as **not delivered**; the delivered worker model, the cancel key and the
measured budgets are described in `ui-and-limits.md`.

`dependencies.md` — dependency versions, licences and the platforms that have
not been verified.

`phase-13/notes.md` — trustworthiness of edits and sessions:
edits bound to the displayed object, one transition for DDL relists, transaction
truth after a backend rollback, value fidelity on cell edits, explicit modal and
view routing, an observable exit path and guarded exit for SQL transactions, and a
UI test seam that leaves the user's home directory alone. (An earlier revision of
this note claimed real-SIGINT protection; measurement showed the terminal framework
installs its own dispositions when its loop starts, so the guarantee is carried by
the Ctrl+C key event instead. See `development.md`, "The real-loop regressions".)

`phase-12/notes.md` — reproducible verification: isolated test fixtures, atomic
query-history persistence with a corrupt-file recovery copy, parse-before-open
command line, CMake options and presets, split core/UI test targets, CLI tests
and a CI workflow.

`phase-18/notes.md` — documentation reconciliation and reproducible acceptance:
maintained guides by topic, corrected completion claims and stale commands, a CMake
minimum that matches the preset schema, portable dependency prefixes, and six
concurrent test processes that found two fixtures sharing names in a shared
directory. The same day a later independent review reopened the phase 18 and T18
acceptance; the correction round (`T18-R1`–`T18-R7`), its re-run gate and the items
that are still open or not verified are recorded at the end of that note. The
current CTest inventory is in [development.md](development.md#the-delivery-gate);
the counts inside older notes are the counts of the runs they describe.
