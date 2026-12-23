# Phase 16 notes — SQLite resource and execution metadata guarantees

Findings closed here: **L07** (the double→int64 upper bound still permitted
undefined behaviour), **L08** (a rejected multi-statement string leaked its prepared
statement) and **L11** (modification counts came from a leading-keyword heuristic).

## Task 16.1 — The 2^63 boundary (L07)

`SqlValue::as_integer()` refused values outside the int64 range by comparing against
`static_cast<double>(INT64_MAX)`. That comparison cannot work: **INT64_MAX is not
representable as a double**. Rounding to the nearest double gives exactly 2^63, so
the test `d > double(INT64_MAX)` is false for `d == 2^63` — precisely the value that
must be refused. The cast that followed was out of range, which is undefined
behaviour, not merely wrong: under UBSan the sanitized core aborted on
`SqlValue{std::ldexp(1.0, 63)}.as_integer()`.

The bound is now written as a named exclusive constant:

```cpp
constexpr double kExclusiveUpperBound = 9223372036854775808.0;  // 2^63
if (d < static_cast<double>(std::numeric_limits<std::int64_t>::min()) ||
    d >= kExclusiveUpperBound) {
  return std::nullopt;
}
```

The lower bound stays a cast because −2^63 *is* representable, so it needs no
rounding correction.

`Only representable doubles become integers` (`[sql_value][boundary]`) covers both
sides: 2^63, 2^64 and −2^63−2048 are refused; the largest double below 2^63
(2^63−1024) and −2^63 convert; infinities and NaN are refused. One expectation in
the first draft of that test was itself wrong — `-2^63 - 1024` rounds *back onto*
−2^63, because the spacing between doubles at that magnitude is 2048 — and is now
two steps out, with a comment saying why.

Verified under the `sanitize` preset: the boundary case passes with no sanitizer
diagnostic.

## Task 16.2 — A prepared statement is owned the moment it exists (L08)

`SqliteDatabase::scan()` prepared a statement into a raw `sqlite3_stmt*` and then
finalised it by hand on each failure path. Two of those paths were missing: a throw
from `require_single_statement()` (the `SELECT 1; SELECT 2;` rejection) escaped
without finalising, and so did a throw while collecting column metadata. A leaked
statement matters more than it looks: `sqlite3_close_v2()` only *defers* freeing a
handle that still has statements outstanding, so the rejection also kept connection
resources alive.

Both `scan()` and `prepare()` now take ownership immediately after `sqlite3_prepare_v2`
with the existing `Statement` RAII wrapper, and every hand-written `finalize` on the
failure paths is gone:

- trailing SQL after a valid statement → the owner finalises on the way out;
- a parameter-count mismatch → same;
- a bind failure → same (the explicit `try`/`catch`/`finalize`/`rethrow` is deleted);
- a failed allocation while reading column metadata → same;
- success → `release()` hands the pointer to the cursor or `RepeatStatement`, which
  finalise it exactly once.

**Sizes are checked before they narrow.** SQLite's C API takes lengths as `int`;
`static_cast<int>(text.size())` on a value above 2 GiB would have produced a negative
or truncated length. `checked_length(size, what)` refuses that with
`SQLITE_TOOBIG` and a message naming what was too large, and is used for statement
text and for text/blob bindings. Parameter counts are compared as
`std::size_t` instead of being narrowed to `int` first.

Two resource tests were added (`[sqlite][resources]`). They measure SQLite's
process-wide allocation counter (`sqlite3_memory_used()`) across 2 000 rejections of
`SELECT 1; SELECT 2;` through `execute()` and through `prepare()`, and require the
growth to stay under 256 KiB — a leaked statement is hundreds of bytes, so 2 000 of
them would be megabytes. The connection is still usable afterwards.

A bug of my own was caught by the suite while doing this: reading
`sqlite3_bind_parameter_count(prepared.get())` in the same call as
`prepared.release()` is undefined by the order-of-evaluation rules — the compiler
may evaluate the count first or last, and if it runs after the release the owner no
longer holds the statement. The count is now read into a local beforehand. The
symptom was a null-pointer copy crash in an import test.

## Task 16.3 — Cursor and database lifetime (L08)

A cursor recorded its change count through a callback that captured `this`:

```cpp
cursor->on_finish_ = [this, sql] { set_changes(...); };
```

A cursor is allowed to outlive the database that produced it — nothing in the API
stops a caller from doing it, and `sqlite3_close_v2()` deliberately keeps a
connection alive while a statement is outstanding — so that callback could run into
a destroyed object. The count now lives in a `std::shared_ptr<long long>` owned by
`Database` and copied into the callback, so the write is always to live memory
wherever the two objects end up.

The contract is written down at the top of `include/dbexplorer/database/row_cursor.hpp`:
a cursor owns and finalises its statement (including when dropped mid-scan); it may
outlive the database but must not be *read* after that; it is move-only and a moved
cursor holds nothing; two cursors share one connection, so their steps are
serialised, not parallel.

Two lifecycle tests cover it: a cursor finished after its database is gone, and
2 000 open-then-dropped cursors measured against SQLite's allocation counter.

**A trap worth recording.** `changes_` became a `shared_ptr`, and `close()` still
said `changes_ = 0;`. That compiles — `0` is a null pointer constant, so it emptied
the cell instead of resetting the count — and twelve tests then failed with a change
count of zero forever after. It is now `set_changes(0)`, with a comment saying why
the literal must not come back.

## Task 16.4 — Counts come from the statement, not its first word (L11)

`scan()` decided whether SQLite's change counter said anything about a statement by
looking at its leading keyword:

```cpp
const bool modifies = keyword == "INSERT" || keyword == "UPDATE" ||
                      keyword == "DELETE" || keyword == "REPLACE";
```

That is wrong in both directions:

- `WITH c(i) AS (VALUES (1), (2)) INSERT INTO t SELECT ...` starts with `WITH` and
  was reported as changing nothing, although it inserted rows. The same holds for a
  statement behind a comment that the keyword scan does not skip in every form, and
  for `INSERT ... RETURNING`.
- Conversely, `sqlite3_changes` only describes INSERT/UPDATE/DELETE/REPLACE. After
  a SELECT, an EXPLAIN, a DDL statement or transaction control it still holds the
  *previous* statement's count, so a leading keyword that is not DML was the only
  thing stopping a stale number from being reported as this statement's work.

The decision now uses two backend facts:

- `sqlite3_stmt_readonly(stmt)` — SQLite's own answer to "can this statement modify
  anything", which is false for `WITH`-led DML and for `INSERT ... RETURNING`;
- a small list of statement kinds whose leading keyword identifies them as
  bookkeeping rather than data modification (`CREATE`, `DROP`, `ALTER`,
  `BEGIN`/`COMMIT`/`END`/`ROLLBACK`, `SAVEPOINT`, `RELEASE`, `PRAGMA`, `VACUUM`,
  `ATTACH`, `DETACH`, `ANALYZE`, `REINDEX`, `EXPLAIN`). Those report zero instead of
  inheriting the previous count.

`Modification counts come from the statement, not its first word` covers a
`WITH`-led insert (3 rows), a commented insert, `INSERT ... RETURNING`, then a
SELECT, an EXPLAIN, a `CREATE INDEX`, `BEGIN` and `ROLLBACK` — each of which must
report zero after a preceding write — plus ordinary UPDATE and DELETE counts.

One expectation needed correcting on the way: `sqlite3_stmt_readonly` does **not**
report true for `EXPLAIN INSERT`, so `EXPLAIN` is in the bookkeeping list rather
than relying on the readonly flag.

*Superseded by task T13 below*: the bookkeeping keyword list is gone. It still
misread a statement whose text does not begin with its own keyword
(`; CREATE TABLE u(v)` reads `;` and inherited the write before it), and
`RepeatStatement::run()` did not go through the policy at all.

## Task 16.5 — What a truncated result means (L11)

Three separate things were wrong about a result cut short by `QueryLimits`.

**The row that tripped the budget was not counted.** The limit is checked *after*
the row has been fetched, then the row is thrown away:

```cpp
while (cursor->next(row)) {
  if (kept >= limits_.max_rows) { hit_limit = true; break; }
  ...
}
```

The drain loop that counts what was left behind then started at zero, so a
two-row result read with a one-row limit reported **zero** rows dropped. It now
starts at one, because the row that stopped the scan was itself dropped.

**A script blended one statement's answer across all of them.** `truncated`,
`rows_dropped` and `truncation_reason` lived only on the outcome, and the drain cap
of 1 000 000 rows turned a floor into what looked like an exact number. Each
statement now carries its own `truncated`, `rows_dropped`,
`rows_dropped_is_lower_bound` and `truncation_reason`; the outcome keeps the totals
plus one `rows_dropped_is_lower_bound` flag set when *any* statement hit the cap.
The UI says **"at least N more"** in that case instead of "about N more" — a capped
count is a floor, and claiming more precision than was measured is the same kind of
lie as reporting a stale change count.

*Superseded by task T12 below*: the drain cap is gone, with it the
`rows_dropped_is_lower_bound` flag and the "at least N more" wording. A statement
is now drained to `SQLITE_DONE` whatever the budget retains, so the reported
remainder is exact. The current description is
[docs/sql-and-results.md](../sql-and-results.md).

**The documented result contract was not kept.** `QueryOutcome::result` is
documented as "the result set of the last statement that produced rows", but the
implementation cleared it for every statement, so a script ending in a write left
an empty grid. Whether a statement has a result set is now read from the cursor
(`!cursor->columns().empty()`), and a statement without one leaves the previous
result in place — the behaviour the header has always described.

Tests: `A two-row result with a one-row limit reports one dropped row` (exact, not
a floor) and `A script that ends with a write keeps the rows it showed`.

The drain cap itself stays: counting every row past a limit would mean reading back
the whole result the budget just refused to keep. What changed is that the capped
case now says so.

## Task 16.6 — Delivery gate

Every preset was rebuilt from scratch before it was run; `ctest` does not build, and
the first attempt at this gate was discarded because the release and sanitize
binaries were stale.

| preset | result |
| --- | --- |
| `debug` | 6/6 suites pass |
| `release` | 6/6 suites pass |
| `sanitize` | 6/6 suites pass (ASan + UBSan) |
| `core-only` | 1/1 suites pass |

Core: 157 test cases, 6777 assertions. UI: 45 test cases, 299 assertions. A full
run leaves the temporary directory as it was found: no database, sidecar, history
file or export output is left behind.

The findings this phase closes:

- **L07** — a REAL that cannot be represented as an integer is refused rather than
  silently rounded into one, at both ends of the range.
- **L08** — a prepared statement is owned from the instant it exists, every
  rejection path finalises exactly once, and a cursor's change-count callback no
  longer writes into a database that may already be gone.
- **L11** — modification counts come from `sqlite3_stmt_readonly` and the statement
  kind, not from the leading word of the text; SELECT, EXPLAIN, DDL and transaction
  control report zero instead of inheriting the previous statement's count; and a
  truncated result counts the row that stopped it and says whether the count is a
  floor.


## Task T13 — One attribution policy, allocation-safe ownership (V07)

The review of this phase's delivery found two gaps that tasks 16.2–16.4 left open.
Both are closed here; the canonical description of the current behaviour is
[docs/architecture.md](../architecture.md#statement-attribution-and-statement-lifetimes).

**The keyword list was still a heuristic, and one path skipped it.**
`; CREATE TABLE u(v)` was reported as the two-row INSERT that ran before it,
because the text begins with a separator. And `RepeatStatement::run()` copied
`sqlite3_changes()` unconditionally, so a prepared SELECT run after a write
announced the write's rows as its own.

The bookkeeping keyword list is deleted. One class, `ChangeAttribution`, decides
the number for every path, from two backend facts read around the statement
itself: `sqlite3_stmt_readonly()` (a read-only statement reports zero, whatever a
counter holds) and the difference of `sqlite3_total_changes64()` across the
statement (rows this connection's DML wrote, triggers included; no other kind of
statement touches that counter, so DDL, `EXPLAIN`, `VACUUM`, `PRAGMA` and
transaction control are zero and `WITH ... INSERT` / `RETURNING` are exact).
`execute()` still collects through `scan()`; the two collectors are a cursor
reaching its end and `run()`, and they share the class.

**Ownership crossed an allocation.** `prepared.release()` was passed *into*
`make_unique(...)`, so a `bad_alloc` or a string-copy failure while the object was
being constructed leaked the statement — and with it the connection. `Statement`
has no `release()` any more: the owner is *moved* into the by-value parameter of
`ScanCursor`/`RepeatStatement`, which means the parameter owns it from the moment
the argument list is built and finalises it if the constructor throws. The raw
handle in `open()` is likewise transferred into its shared owner under a `try`.

**The lifetime contract is now enforced, not asserted.** A cursor or prepared
statement held a raw `sqlite3*`. The connection is a `detail::Connection` shared
with every statement the database hands out: destroying a statement after its
database was closed, moved or destroyed finalises it while the connection memory
it needs is still owned, and *reading* one after that is refused deterministically
with `DatabaseError` (`SQLITE_MISUSE`) instead of stepping a released handle.
`SqliteDatabase::unfinalised_statement_count()` exposes SQLite's own account of
unfinalised statements (`sqlite3_next_stmt`), which is what the leak tests measure
instead of inferring a leak from allocator growth.

Tests added in `tests/test_sqlite_boundary.cpp`:

- `A statement that starts with a separator is not credited with the write before
  it`, `A prepared SELECT reports zero instead of the write that ran before it`,
  `WITH and RETURNING report the rows they really wrote on every path`,
  `A cursor is attributed the rows it wrote, not a write that ran in between`;
- `The statement counter counts what is unfinalised`, and the two fault sweeps
  `A failing allocation while preparing/scanning leaves no statement behind`, which
  fail allocations 1…32 in turn through a process-wide `operator new` replacement
  (`tests/allocation_fault.cpp`) and require zero unfinalised statements after each;
- `A cursor refuses to step after its database is closed`, `A cursor and a prepared
  statement survive their database being destroyed`, `A moved cursor keeps its
  statement and the old handle reports no rows`, `Moving a database carries its
  connection, and the old object refuses work`.

**Not covered by a runtime test:** moving the cursor *object* itself (as opposed
to its `unique_ptr`) cannot be exercised from the test binary — the concrete cursor
class is internal to `sqlite_database.cpp`, so the test cannot name its type.

## Task T12 — Completion and truncation are separate facts (V06)

Delivered before this gate and described canonically in
[docs/sql-and-results.md](../sql-and-results.md): a statement is drained to
`SQLITE_DONE` however much the retention budget refuses to keep, so its effects,
its final error and its change count are real even when almost none of its rows
survive; `succeeded` counts only a statement that both executed and drained; and
the displayed truncation facts are reset for every result set a statement
installs, while `script_truncated`/`script_rows_dropped` accumulate. A row or
byte budget is not a cancellation — no cancellation request exists yet, and no
test claims one.

Regressions in `tests/test_query_service.cpp`:
`The budget never changes what a DML statement does`,
`A two-row result with a one-row limit reports one dropped row`,
`A later complete result has no stale truncation marker`,
`A failure while draining a cut result is not a success` and
`A one-row budget still lets a million-row UPDATE ... RETURNING finish` (the
last one creates 1,000,003 rows, resets the exposed count with `SELECT 1`, runs
the update under a one-row budget and then verifies from the database that all
1,000,003 stored values changed).

## Task T14 — Phase 16 delivery gate and documentation

Fresh-output gate (the script from the task's verification contract) run verbatim
from the repository root on new directories, with CMake 3.31.9 on `PATH` and an
isolated `HOME` inside the gate directory (`build/blocker-gate.6MANTm`):

| preset | CTest entries | result | wall time |
| --- | --- | --- | --- |
| `debug` | 50 | 50/50 passed | 79.8 s |
| `release` | 50 | 50/50 passed | 77.1 s |
| `sanitize` (ASan + UBSan) | 50 | 50/50 passed | 94.2 s |
| `core-only` | 19 | 19/19 passed | 9.1 s |
| `no-tests` | 0 | application built; no test executable, no Catch2 target, no test entry |

The no-tests build was checked for the absence of `dbexplorer_core_tests`,
`dbexplorer_ui_tests` and `libdbexplorer_catch2.a` and for a build-target list
with no test target. The gate removed its isolated `HOME` on the way out.

Label inventories (`ctest -N -L <label>`, same fresh directories):

| preset | `fault` | `process` | `pty` |
| --- | --- | --- | --- |
| `debug`, `release`, `sanitize` | 13 | 5 | 26 |
| `core-only` | 13 | 5 | 0 (empty selection) |

Targeted runs on those directories, after the unfiltered gate runs:

| command | result |
| --- | --- |
| `ctest --test-dir <gate>/release -L fault` | 13/13 passed |
| `ctest --test-dir <gate>/release -L process` | 5/5 passed |
| `ctest --test-dir <gate>/release -L pty` | 26/26 passed (64.0 s) |
| `ctest --test-dir <gate>/sanitize -L fault` | 13/13 passed |
| `ctest --test-dir <gate>/debug -L fault` | 13/13 passed |
| `ctest --test-dir <gate>/debug -L process` | 5/5 passed |

Phase 16 adds no new CTest entry: T12 and T13 regressions live inside the
`core_tests` binary that these presets already run, so the inventory recorded in
`docs/development.md` is unchanged at 50 / 50 / 50 / 19 / 0 entries.

Documentation reconciled in this task, against the source rather than against
these notes:

- `docs/sql-and-results.md` — honest completion (`succeeded` counts only a
  statement that executed and drained), the exact-remainder truncation semantics
  with no floor case left, the change-attribution policy and a new
  "A cursor and the statement it owns" section carrying the T13 lifetime contract
  (owned from preparation, safe to destroy after the database, refused to be read
  afterwards, contract detailed in `docs/architecture.md`).
- `docs/architecture.md` — the statement-ownership bullet about moving a database
  now states only what
  `Moving a database carries its connection, and the old object refuses work`
  measures, instead of an untested claim about which count cell a pre-move cursor
  writes to.
- `docs/development.md` — the inventory paragraph is dated and attributed to the
  gate these measurements came from.
- This file — the drain-cap and `rows_dropped_is_lower_bound` description in
  task 16.5 is marked superseded by T12.

No commit was made and no pre-commit review was run: both remain open, as do the
later phases of the plan.
