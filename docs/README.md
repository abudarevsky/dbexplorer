# DBExplorer documentation

Notes are consolidated per development phase, as required by `AGENTS.md`:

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

`dependencies.md` — dependency versions, licences and the platforms that have
not been verified.

`phase-12/notes.md` — reproducible verification: isolated test fixtures, atomic
query-history persistence with a corrupt-file recovery copy, parse-before-open
command line, CMake options and presets, split core/UI test targets, CLI tests
and a CI workflow.
