# AGENTS.md — Working Agreement

Guidance for AI agents working in this repository.

## How work is defined

- `specs/` defines the scopes of work. Specs are **never committed to git** —
  the directory is gitignored and must stay out of commits.
- The **current task lives in `specs/wip/`**. Files there (e.g. `phase 1.md`)
  are the authoritative scope for the active work session.
- `specs/draft/` holds upcoming scope documents not yet started.
- Never invent scope on your own; if the work is not covered by the current
  spec, ask before expanding it.

## How work is performed

Work proceeds in **phases**, each with explicit acceptance criteria (see
"Development strategy" in the spec). Rules per phase:

1. **Pick the next phase** from the current task spec. Do not skip phases.
2. **Implement one working milestone at a time.** No collections of
   incomplete source files — every phase must leave the project compiling
   and runnable.
3. **Verify against the phase's acceptance criteria** before moving on:
   - project builds with the documented commands (exact commands provided),
   - relevant tests run and pass,
   - runtime problems found and fixed, not deferred.
4. **Consolidate deliverables under `docs/`** (create the folder if missing)
   at the end of each phase, so later agents can find everything efficiently
   without re-reading the code from scratch.

### `docs/` consolidation rules

- One subfolder or file per phase, e.g. `docs/phase-1/`.
- Typical contents:
  - brief architecture overview and key decisions,
  - exact build/run/test commands,
  - status of acceptance criteria (met / not met / deferred),
  - open issues and notes for the next phase,
  - pointers into `src/`, `include/`, `tests/` for major components.
- Keep entries short and factual; `docs/` is an index for future agents,
  not documentation prose.

## Repository layout

- `specs/`       — scope of work (gitignored; wip = current task)
- `docs/`        — consolidated per-phase deliverables and notes
- `src/`, `include/` — implementation and public headers
- `tests/`       — unit tests
- `build/`       — build output (gitignored)

## Quality bar

- Follow the quality requirements in the spec (modern C++, RAII, proper
  error handling, no global mutable state, no silently discarded user data).
- Never commit `build/` artifacts or anything under `specs/`.
- Fix compilation and runtime issues before advancing to the next phase.
