# Editing and transactions

## A row is an identity, not a position

The grid shows a page. Editing by page position would silently apply an edit to a
different row whenever the sort, filter or a concurrent writer moved things, so
every edit names its row by its **declared primary key**: the key columns in
declared order, quoted so that names needing quoting still work
(`src/services/data_editor.cpp`, `key_clause()`). The hidden `rowid` is never an
editing identity, not even when SQLite assigns one to every row: a table without
a declared primary key has no identity, and the UI says "Table has no addressable
primary key" and refuses to guess instead of guessing at column 0.

What that means per table shape (`identity_reason()` in the same file, pinned by
`tests/test_row_identity.cpp`):

- `INTEGER PRIMARY KEY` is the rowid alias and the table's identity; it can never
  hold NULL, so the nullable-key refusal below does not apply to it.
- A `WITHOUT ROWID` table **is** addressable, through its primary key — the table
  always declares one and SQLite keeps it `NOT NULL` ("WITHOUT ROWID tables are
  addressed through their key"). It never had a hidden key, so the key is the only
  identity it can have.
- A table with no primary key is refused even when its first column looks like an
  id ("An unkeyed table with duplicate INTEGER ids has no identity").
- A view has no declared key of its own and is refused the same way.
- A key component that may be `NULL` is refused (below), because NULL never
  matches; a composite key must be complete, and an identity with fewer values
  than key components is refused too ("A partial identity is refused").

## Page order comes from a unique key

Paging with `LIMIT`/`OFFSET` is only reliable when the query has a total order:
if two rows compare equal on the sort column, the database may put them on either
side of a page boundary, so a row can be shown twice or not at all. The grid
therefore appends a tie-breaker derived from the object's own unique key
(`src/services/table_data_service.cpp`, `row_identity`):

1. the declared primary key, but only when no component of it can be `NULL`.
   SQLite does not make a primary key column `NOT NULL` in an ordinary table and
   a primary key or `UNIQUE` index admits any number of `NULL`s, so a key that
   may be `NULL` ties instead of separating;
2. otherwise the hidden key of an ordinary table. A real column named `rowid`,
   `_rowid_` or `oid` takes those names away one at a time — SQLite folds case
   when it resolves an identifier, so `ROWID` shadows `rowid` just the same — and
   the first of the three still free is used;
3. otherwise nothing. A `WITHOUT ROWID` table never had a hidden key and a view
   has no key of its own.

Where step 3 applies, `PageResult::order_is_stable` is false, the rows are still
returned, and the status line says that pages can repeat or skip rows rather than
letting the user believe a row cannot move. The same applies when a sort column
that does not exist was asked for and the object has no unique key: the unknown
name is ignored instead of being guessed at. When a unique key does exist it also
orders the unsorted default view, so ordinary browsing has a total order too.

Even then the order is only stable while nothing else writes. Keyset paging is
not implemented, and an offset counts rows that a concurrent writer may have
inserted, deleted or moved across the boundary, so pages drift under concurrent
change no matter how total the order is.

## The transaction

All edits in a session belong to one explicit transaction. `Ctrl+S` commits,
`Ctrl+Z` rolls back, and the UI reports the transaction's real state — including
when the database took the transaction away, so the UI cannot claim work is
pending that no longer exists.

Each individual edit is wrapped in a savepoint, so a failure in one edit does not
abort the others. If an edit fails, the failure names the row and the reason.

The editor only ever opens or settles a transaction it owns: `begin()` throws when
the connection's transaction belongs to another feature (a SQL script or an
import), so one owner never commits or discards another's work. A refused or
failed grid operation never touches an SQL-owned transaction either — its pending
row survives the refusal and can still be settled on its own terms. Pinned by
`tests/test_ui_keyboard.cpp`, "A refused grid operation does not touch an
SQL-owned transaction".

A failed *first* edit releases the empty session instead of leaving one behind, so
a later SQL script is not blocked by it. A failed edit after a pending one leaves
that transaction open, with its pending count and its value untouched: the failed
operation is not the owner of that session, and closing it would discard the work
in it.

Two backend behaviours are measured rather than assumed:

- `ON CONFLICT ROLLBACK` and `RAISE(ROLLBACK)` end the whole transaction. The user
  is told the pending work was lost, not that it survived.
- A deferred foreign key refused at `COMMIT` leaves the transaction **open**, with
  the insert still pending inside it. It is neither committed nor lost, so it is
  not reported as a loss either.

## What an edit refuses to do

- **BLOB values are not edited in place.** A cell holding a blob reports the
  refusal instead of writing something lossy.
- **An unchanged prompt is not written.** When the edit prompt is submitted, the
  typed text is compared against the prefill text captured when the prompt
  opened (`prefilled` in `src/ui/app_editor_session.cpp`): if the text is equal,
  the status says "Value unchanged: nothing was written" and nothing is bound.
  The no-op rule is therefore a comparison of *prompt text with its captured
  prefill*, not a comparison of stored values — the displayed string is not a
  serialization (a BLOB placeholder, a rounded REAL), so no stored-value
  comparison happens on this path. Pinned by `tests/test_ui_keyboard.cpp`,
  "An untouched REAL edit writes nothing".
- **An unknown row is not edited.** "No matching row" means the identity did not
  match; the UI does not fall back to a positional write.
- **A delete or update that SQLite carries into other rows is refused.** Those two
  operations are accepted only when the statement reports exactly one row, and the
  count it reports also covers the rows a trigger or a foreign-key action wrote
  beside them. A delete whose `ON DELETE CASCADE` removes children therefore reports
  more than one row and is refused, with the session left open, rather than being
  accepted as a one-row edit. The cascade itself is still counted correctly when SQL performs it: see
  "Counts follow writes".
- **A NULL key value is refused, including in a composite key.** Writing NULL into
  a key column would make the row unaddressable (a key component never matches
  NULL), so `update_value()` refuses it before any session exists. The guard covers
  every component of a composite `PRIMARY KEY` and a declared-but-nullable key
  column alike, and an identity with fewer values than key components is refused
  too. Pinned by `tests/test_data_editor.cpp`, "A NULL written into a key column is
  refused" and "Every component of a composite key refuses NULL".

## Counts follow writes

The browser shows a page total next to the rows, and that total is cached
(`SchemaCache`). What the cache promises, and how it keeps it:

- **One key per question.** A filtered count is remembered under the *(table,
  filter)* **pair**, never under a string built by joining the two. Joining makes
  `("a", "bc")` and `("ab", "c")` look alike, so a remembered answer would be
  reported for a different question. Table-specific invalidation compares the pair
  component by component, so `invalidate_rows("a")` never drops `("ab", ...)`.
- **The same snapshot as the rows.** The page and its total are read from the same
  connection, so a pending edit is already part of both. The counts of the tables a
  pending session wrote are therefore dropped when the edit is applied and not only
  when it is committed: the row past the last page is reachable, and counted, while
  its insert is still pending. Commit, rollback and discarding drop them again.
- **Indirect writes.** One write can change rows of another table: a trigger defined
  on it, or a foreign key in some other table that references it (`ON DELETE
  CASCADE`, a deferred check). `SchemaCache::invalidate_rows_after_write()` asks
  SQLite for both facts and drops **every** remembered count when either is present,
  because the spread can then not be attributed to one table name. Where neither
  exists only that table's entries go, so unrelated tables keep their counts.
- **Statements whose target is unknown.** A script may write to any table, and so
  can the settle path that commits or rolls back a connection-held transaction.
  Those drop every count; so does an import, which writes to one table but is
  followed by a rebind.

Without that, a committed insert would leave the last page showing a count that
says the row does not exist, and paging would pay for a recount of data nobody
changed.
