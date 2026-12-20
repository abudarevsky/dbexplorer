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
4. **Update the maintained documentation** alongside implementation changes.
   At phase completion, verify that it reflects the current code, behavior,
   architecture and tested commands. Phase notes may record delivery history,
   but are not a substitute for updating the relevant project documentation.
5. **Complete the pre-commit review gate** described below before creating
   any commit.

### Documentation rules

- `docs/` is the maintained project guide. It describes the current
  implementation and architecture, regardless of which phase introduced them.
- Organize maintained documentation by enduring topics, not by phase. For
  example:
  - `docs/architecture.md` — components, responsibilities, dependencies, data
    flow and important design decisions.
  - Feature pages — current behavior, limitations and relevant source/test
    pointers.
  - `docs/development.md` — prerequisites and exact build, run and test commands.
  - `docs/README.md` — an index to maintained docs and current project status.
- Phase notes may be kept as concise delivery history and acceptance results.
  They are supplementary; they must not be the only place that explains current
  architecture, behavior or setup instructions.
- Update the relevant maintained docs in the same phase that changes the
  implementation. Describe what the code does now; move superseded details to
  history or remove them.
- Before completing a phase, compare docs with implementation and tests. Run
  documented commands, and clearly label limitations or unverified behavior.
  Link to source and tests where useful.
- Avoid duplicating detailed facts across documents. Keep one canonical
  explanation and link to it from the index or phase history.

### Pre-commit code review

- Before creating any commit, request a code review in a session separate from
  the implementation session.
- Give the reviewer the task description and the complete uncommitted diff.
  The task description is the review scope: check the diff against its
  requirements and acceptance criteria, as well as relevant project quality
  rules. The reviewer must inspect the code and tests directly, not rely on the
  implementer's summary as evidence.
- Ask the reviewer to report concrete findings with severity and file/line
  references, or explicitly state that no findings were found.
- Resolve findings before committing. If a finding is intentionally not fixed,
  document the reason and obtain user approval before proceeding. After fixes,
  have the separate reviewer re-check the changed areas. Do not commit until
  the review gate is complete.

## Repository layout

- `specs/`       — scope of work (gitignored; wip = current task)
- `docs/`        — maintained project guide; optional phase history
- `src/`, `include/` — implementation and public headers
- `tests/`       — unit tests
- `build/`       — build output (gitignored)

## Quality bar

- Follow the quality requirements in the spec (modern C++, RAII, proper
  error handling, no global mutable state, no silently discarded user data).
- Never commit `build/` artifacts or anything under `specs/`.
- Fix compilation and runtime issues before advancing to the next phase.
