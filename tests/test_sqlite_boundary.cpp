#include <cstdint>
#include <filesystem>
#include <memory>
#include <new>
#include <string>
#include <vector>

#include <sqlite3.h>

#include "allocation_fault.hpp"
#include "catch_amalgamated.hpp"
#include "test_fixture.hpp"

#include "dbexplorer/database/database.hpp"
#include "dbexplorer/database/database_error.hpp"
#include "dbexplorer/database/result_set.hpp"
#include "dbexplorer/database/sql_value.hpp"
#include "dbexplorer/database/sqlite_database.hpp"

namespace {
using dbexplorer::database::Database;
using dbexplorer::database::DatabaseError;
using dbexplorer::database::SqlValue;

// An open database whose file is removed when the owner goes away. The guard is
// declared first so the connection is closed before the file is deleted.
class OwnedDatabase {
 public:
  OwnedDatabase(std::unique_ptr<Database> database, dbexplorer_test::FileGuard guard)
      : guard_(std::move(guard)), database_(std::move(database)) {}
  OwnedDatabase(const OwnedDatabase&) = delete;
  OwnedDatabase& operator=(const OwnedDatabase&) = delete;
  OwnedDatabase(OwnedDatabase&&) = default;
  OwnedDatabase& operator=(OwnedDatabase&&) = default;

  Database* operator->() const noexcept { return database_.get(); }
  Database& ref() const noexcept { return *database_; }

 private:
  dbexplorer_test::FileGuard guard_;
  std::unique_ptr<Database> database_;
};

OwnedDatabase open_temp(const std::string& name) {
  auto guard = dbexplorer_test::FileGuard{
      dbexplorer_test::unique_temp_path("dbexplorer_boundary_" + name + ".db")};
  const auto path = guard.path();
  auto db = dbexplorer::database::make_sqlite_database();
  db->open(path);
  return OwnedDatabase{std::move(db), std::move(guard)};
}
}  // namespace

TEST_CASE("Values round trip through the backend unchanged", "[sqlite][values]") {
  auto db = open_temp("roundtrip");
  db->execute("CREATE TABLE v (id INTEGER PRIMARY KEY, value BLOB)");

  const std::vector<SqlValue> values = {
      SqlValue{},                                    // NULL
      SqlValue{std::string{}},                       // empty text
      SqlValue{std::vector<std::uint8_t>{}},        // empty BLOB
      SqlValue{std::string{"a\0b", 3}},             // embedded NUL
      SqlValue{std::string{"héllo — 日本語 🎉"}},   // non-ASCII
      SqlValue{std::vector<std::uint8_t>{0x00, 0xFF, 0x00, 0x7F}},
      SqlValue{std::numeric_limits<std::int64_t>::max()},
      SqlValue{std::numeric_limits<std::int64_t>::min()},
      SqlValue{2.5},
  };

  for (std::size_t i = 0; i < values.size(); ++i) {
    db->execute("INSERT INTO v (id, value) VALUES (?1, ?2)",
                {SqlValue{static_cast<std::int64_t>(i)}, values[i]});
  }

  const auto rows = db->execute("SELECT value FROM v ORDER BY id").rows();
  REQUIRE(rows.size() == values.size());
  for (std::size_t i = 0; i < rows.size(); ++i) {
    INFO("value index " << i);
    REQUIRE(rows[i][0].type() == values[i].type());
    if (values[i].is_null()) continue;
    if (values[i].type() == dbexplorer::database::SqlType::Blob) {
      REQUIRE(rows[i][0].as_blob() == values[i].as_blob());
    } else {
      REQUIRE(rows[i][0].as_text().value_or("") == values[i].as_text().value_or(""));
    }
  }

  // NULL, empty text and empty BLOB stay three distinct things.
  REQUIRE(rows[0][0].is_null());
  REQUIRE(rows[1][0].type() == dbexplorer::database::SqlType::Text);
  REQUIRE(rows[2][0].type() == dbexplorer::database::SqlType::Blob);
  REQUIRE(rows[2][0].as_blob().empty());
  REQUIRE(rows[1][0].to_display_string().empty());

  // int64 boundaries survive exactly.
  REQUIRE(rows[6][0].as_integer().value_or(0) == std::numeric_limits<std::int64_t>::max());
  REQUIRE(rows[7][0].as_integer().value_or(0) == std::numeric_limits<std::int64_t>::min());
}

TEST_CASE("Parameter count mismatches are deterministic", "[sqlite][params]") {
  auto db = open_temp("params");
  db->execute("CREATE TABLE t (a INTEGER, b INTEGER)");

  REQUIRE_THROWS_AS(db->execute("INSERT INTO t (a, b) VALUES (?1, ?2)", {SqlValue{1LL}}),
                    DatabaseError);
  REQUIRE_THROWS_AS(db->execute("INSERT INTO t (a, b) VALUES (?1, ?2)",
                                {SqlValue{1LL}, SqlValue{2LL}, SqlValue{3LL}}),
                    DatabaseError);
  // No parameters supplied for a statement without placeholders is fine.
  REQUIRE_NOTHROW(db->execute("INSERT INTO t (a, b) VALUES (1, 2)"));
  REQUIRE(db->execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(0) == 1);
}

TEST_CASE("Executing on a closed connection is a misuse, not a crash", "[sqlite][lifecycle]") {
  auto db = dbexplorer::database::make_sqlite_database();
  REQUIRE_FALSE(db->is_open());
  REQUIRE_FALSE(db->in_transaction());
  REQUIRE_THROWS_AS(db->execute("SELECT 1"), DatabaseError);
  // Repeated close is a no-op.
  REQUIRE_NOTHROW(db->close());
  REQUIRE_NOTHROW(db->close());

  const auto path = dbexplorer_test::FileGuard{
      dbexplorer_test::unique_temp_path("dbexplorer_lifecycle.db")};
  std::error_code ec;
  std::filesystem::remove(path, ec);
  db->open(path);
  REQUIRE(db->is_open());
  db->execute("CREATE TABLE t (a INTEGER)");
  // Reopen closes the previous handle through its RAII owner.
  db->open(path);
  REQUIRE(db->execute("SELECT COUNT(*) FROM sqlite_master").row(0)[0].as_integer().value_or(-1) >= 0);
  db->close();
  REQUIRE_FALSE(db->is_open());
  REQUIRE_FALSE(db->in_transaction());
  REQUIRE_THROWS_AS(db->execute("SELECT 1"), DatabaseError);
  std::filesystem::remove(path, ec);
}

TEST_CASE("A moved database keeps exactly one owner of the handle", "[sqlite][lifecycle]") {
  const auto path = dbexplorer_test::FileGuard{
      dbexplorer_test::unique_temp_path("dbexplorer_move.db")};
  std::error_code ec;
  std::filesystem::remove(path, ec);

  {
    dbexplorer::database::SqliteDatabase original;
    original.open(path);
    REQUIRE(original.is_open());

    dbexplorer::database::SqliteDatabase moved{std::move(original)};
    REQUIRE_FALSE(original.is_open());
    REQUIRE(moved.is_open());
    REQUIRE_NOTHROW(moved.execute("CREATE TABLE t (a INTEGER)"));
    // The moved-from object is inert and must not close the live handle.
    REQUIRE_FALSE(original.in_transaction());

    dbexplorer::database::SqliteDatabase assigned;
    assigned = std::move(moved);
    REQUIRE_FALSE(moved.is_open());
    REQUIRE(assigned.is_open());
    REQUIRE_NOTHROW(assigned.execute("INSERT INTO t (a) VALUES (1)"));
    REQUIRE(assigned.execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(0) == 1);
  }
  std::filesystem::remove(path, ec);
}

TEST_CASE("Empty and comment-only SQL is a clear validation error", "[sqlite][sql]") {
  auto db = open_temp("empty_sql");
  REQUIRE_THROWS_AS(db->execute(""), DatabaseError);
  REQUIRE_THROWS_AS(db->execute("   \n\t "), DatabaseError);
  REQUIRE_THROWS_AS(db->execute("-- nothing here"), DatabaseError);
  REQUIRE_THROWS_AS(db->execute("/* nothing here */"), DatabaseError);
  // Trailing semicolon and trailing comment are accepted.
  REQUIRE_NOTHROW(db->execute("SELECT 1;"));
  REQUIRE_NOTHROW(db->execute("SELECT 1 -- done"));
}

TEST_CASE("Trailing executable SQL is rejected instead of dropped", "[sqlite][sql]") {
  auto db = open_temp("multi_statement");
  db->execute("CREATE TABLE t (a INTEGER)");
  REQUIRE_THROWS_AS(db->execute("SELECT 1; SELECT 2"), DatabaseError);
  REQUIRE_THROWS_AS(db->execute("INSERT INTO t (a) VALUES (1); DROP TABLE t"),
                    DatabaseError);
  // The rejected statements left the table alone.
  REQUIRE_NOTHROW(db->execute("SELECT COUNT(*) FROM t"));
}

TEST_CASE("Read-only opens use the literal path and refuse writes", "[sqlite][readonly]") {
  const dbexplorer_test::FileGuard directory{
      dbexplorer_test::unique_temp_path("dbexplorer ro dir")};
  std::error_code ec;
  std::filesystem::create_directories(directory.path(), ec);

  // Each of these characters has a special meaning in a file: URI.
  for (const std::string name : {"plain.db", "with space.db", "hash#tag.db",
                                 "question?mark.db", "percent%20sign.db"}) {
    const auto path = directory.path() / name;
    std::filesystem::remove(path, ec);
    {
      auto writer = dbexplorer::database::make_sqlite_database();
      writer->open(path);
      writer->execute("CREATE TABLE t (a INTEGER)");
      writer->execute("INSERT INTO t (a) VALUES (7)");
    }

    auto reader = dbexplorer::database::make_sqlite_database();
    INFO(name);
    REQUIRE_NOTHROW(reader->open(path, true));
    REQUIRE(reader->is_open());
    REQUIRE(reader->execute("SELECT a FROM t").row(0)[0].as_integer().value_or(0) == 7);
    REQUIRE_THROWS_AS(reader->execute("INSERT INTO t (a) VALUES (8)"), DatabaseError);
    reader->close();

    // The reader must never have created or truncated the file.
    REQUIRE(std::filesystem::exists(path));
    std::filesystem::remove(path, ec);
  }

  // A missing database is not created by a read-only open.
  const auto missing = directory.path() / "does_not_exist.db";
  std::filesystem::remove(missing, ec);
  auto reader = dbexplorer::database::make_sqlite_database();
  REQUIRE_THROWS_AS(reader->open(missing, true), DatabaseError);
  REQUIRE_FALSE(std::filesystem::exists(missing));
  std::filesystem::remove_all(directory, ec);
}

TEST_CASE("Float to integer conversion is guarded", "[values][numeric]") {
  REQUIRE(SqlValue{3.0}.as_integer().value_or(-1) == 3);
  REQUIRE(SqlValue{-2.0}.as_integer().value_or(0) == -2);
  REQUIRE_FALSE(SqlValue{2.5}.as_integer().has_value());
  REQUIRE_FALSE(SqlValue{std::numeric_limits<double>::infinity()}.as_integer().has_value());
  REQUIRE_FALSE(SqlValue{-std::numeric_limits<double>::infinity()}.as_integer().has_value());
  REQUIRE_FALSE(SqlValue{std::numeric_limits<double>::quiet_NaN()}.as_integer().has_value());
  REQUIRE_FALSE(SqlValue{1e300}.as_integer().has_value());
  REQUIRE_FALSE(SqlValue{-1e300}.as_integer().has_value());
  // Text that looks like a number still converts; junk does not.
  REQUIRE(SqlValue{"42"}.as_integer().value_or(0) == 42);
  REQUIRE_FALSE(SqlValue{"42abc"}.as_integer().has_value());
  REQUIRE_FALSE(SqlValue{"not a number"}.as_integer().has_value());
}

TEST_CASE("Diagnostics name extended result codes", "[sqlite][diagnostics]") {
  using dbexplorer::database::DatabaseError;
  REQUIRE(DatabaseError::name_for(SQLITE_CONSTRAINT_UNIQUE) == "SQLITE_CONSTRAINT_UNIQUE");
  REQUIRE(DatabaseError::name_for(SQLITE_CONSTRAINT_FOREIGNKEY) ==
          "SQLITE_CONSTRAINT_FOREIGNKEY");
  REQUIRE(DatabaseError::name_for(SQLITE_BUSY) == "SQLITE_BUSY");
  REQUIRE(DatabaseError::name_for(SQLITE_LOCKED) == "SQLITE_LOCKED");
  REQUIRE(DatabaseError::name_for(SQLITE_BUSY_SNAPSHOT) == "SQLITE_BUSY_SNAPSHOT");
  // An unknown extension keeps its actual code visible.
  REQUIRE(DatabaseError::name_for(5 | (9 << 8)) == "SQLITE_BUSY (extended 2309)");
  REQUIRE(DatabaseError::name_for(0x1234) == "SQLITE_CODE_4660");

  auto db = open_temp("constraint_names");
  db->execute("CREATE TABLE u (a INTEGER PRIMARY KEY)");
  db->execute("INSERT INTO u (a) VALUES (1)");
  // Extended result codes are enabled on open, so the precise diagnosis
  // survives instead of collapsing to SQLITE_CONSTRAINT.
  try {
    db->execute("INSERT INTO u (a) VALUES (1)");
    FAIL("duplicate primary key should fail");
  } catch (const DatabaseError& error) {
    REQUIRE(error.error_code() == SQLITE_CONSTRAINT_PRIMARYKEY);
    REQUIRE(error.primary_code() == SQLITE_CONSTRAINT);
    REQUIRE(DatabaseError::name_for(error.error_code()) == "SQLITE_CONSTRAINT_PRIMARYKEY");
  }
  db->execute("CREATE TABLE w (a INTEGER, b INTEGER)");
  db->execute("CREATE UNIQUE INDEX w_ab ON w (a, b)");
  db->execute("INSERT INTO w (a, b) VALUES (1, 1)");
  try {
    db->execute("INSERT INTO w (a, b) VALUES (1, 1)");
    FAIL("duplicate unique key should fail");
  } catch (const DatabaseError& error) {
    REQUIRE(error.error_code() == SQLITE_CONSTRAINT_UNIQUE);
    REQUIRE(error.primary_code() == SQLITE_CONSTRAINT);
    REQUIRE(DatabaseError::name_for(error.error_code()) == "SQLITE_CONSTRAINT_UNIQUE");
  }

  // BUSY and LOCKED are reachable through a second writer without waiting for
  // the busy timeout: the second connection holds a write lock.
  auto holder = open_temp("busy_holder");
  holder->execute("CREATE TABLE t (a INTEGER)");
  holder->begin_transaction();
  holder->execute("INSERT INTO t (a) VALUES (1)");
  auto other = open_temp("busy_reader");
  // A short timeout keeps the test quick; the outcome must not depend on it.
  other->execute("PRAGMA busy_timeout = 50");
  other->execute("ATTACH DATABASE '" + holder->path().string() + "' AS other");
  try {
    other->execute("INSERT INTO other.t (a) VALUES (2)");
    FAIL("a held write lock should report BUSY");
  } catch (const DatabaseError& error) {
    REQUIRE(error.primary_code() == SQLITE_BUSY);
    REQUIRE(DatabaseError::name_for(error.error_code()).starts_with("SQLITE_BUSY"));
  }
}

TEST_CASE("Rejected statements release what they prepared", "[sqlite][resources]") {
  dbexplorer_test::TempDatabase fixture{"sqlite_reject_resources"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE t (id INTEGER PRIMARY KEY)");

  // `SELECT 1; SELECT 2;` is rejected after the first statement is already
  // prepared. If that statement were not finalised, every rejection would keep
  // its allocation alive, and SQLite's process-wide counter would grow with it.
  const std::int64_t before = sqlite3_memory_used();
  constexpr int kIterations = 2000;
  for (int i = 0; i < kIterations; ++i) {
    bool threw = false;
    try {
      database.execute("SELECT 1; SELECT 2;");
    } catch (const DatabaseError&) {
      threw = true;
    }
    REQUIRE(threw);
  }
  const std::int64_t after = sqlite3_memory_used();
  // A leaked statement is hundreds of bytes; 2000 of them would be a megabyte.
  // The allowance covers SQLite's own caching, not per-rejection growth.
  INFO("growth bytes: " << (after - before));
  REQUIRE(after - before < 256 * 1024);

  // The connection is still usable after all of it.
  REQUIRE(database.execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(-1) == 0);
}

TEST_CASE("A prepared statement that is never run still finalises on rejection",
          "[sqlite][resources]") {
  dbexplorer_test::TempDatabase fixture{"sqlite_prepare_reject"};
  auto& database = fixture.get();

  const std::int64_t before = sqlite3_memory_used();
  for (int i = 0; i < 2000; ++i) {
    bool threw = false;
    try {
      auto statement = database.prepare("SELECT ?1; SELECT ?1;");
      (void)statement;
    } catch (const DatabaseError&) {
      threw = true;
    }
    REQUIRE(threw);
  }
  const std::int64_t after = sqlite3_memory_used();
  INFO("growth bytes: " << (after - before));
  REQUIRE(after - before < 256 * 1024);
}

TEST_CASE("A cursor outliving its database does not call into it", "[sqlite][lifecycle]") {
  dbexplorer_test::TempDatabase fixture{"sqlite_cursor_lifetime"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t (v) VALUES ('a'), ('b')");

  std::unique_ptr<dbexplorer::database::RowCursor> cursor;
  std::int64_t seen_rows = 0;
  {
    auto database = dbexplorer::database::make_sqlite_database();
    database->open(fixture.path());
    cursor = database->scan("SELECT id, v FROM t ORDER BY id");
    // Reading through the cursor while the database is alive works as usual.
    std::vector<SqlValue> row;
    while (cursor->next(row)) ++seen_rows;
  }
  // The database is gone. Finishing an already-exhausted cursor and reading a
  // fresh one to exhaustion must not write into the destroyed database.
  {
    auto database = dbexplorer::database::make_sqlite_database();
    database->open(fixture.path());
    auto second = database->scan("SELECT id FROM t ORDER BY id");
    std::vector<SqlValue> row;
    while (second->next(row)) ++seen_rows;
  }
  REQUIRE(seen_rows == 4);
}

TEST_CASE("A cursor that is dropped mid-scan releases its statement",
          "[sqlite][lifecycle][resources]") {
  dbexplorer_test::TempDatabase fixture{"sqlite_cursor_drop"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY)");
  fixture.execute("WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 50)"
                  " INSERT INTO t (id) SELECT i FROM c");

  const std::int64_t before = sqlite3_memory_used();
  for (int i = 0; i < 2000; ++i) {
    auto database = dbexplorer::database::make_sqlite_database();
    database->open(fixture.path());
    auto cursor = database->scan("SELECT id FROM t");
    std::vector<SqlValue> row;
    REQUIRE(cursor->next(row));  // one row only: the statement stays open
  }
  const std::int64_t after = sqlite3_memory_used();
  INFO("growth bytes: " << (after - before));
  REQUIRE(after - before < 512 * 1024);
}

TEST_CASE("Modification counts come from the statement, not its first word",
          "[sqlite][changes]") {
  dbexplorer_test::TempDatabase fixture{"sqlite_change_attribution"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");

  // A leading-keyword test calls this a SELECT-shaped statement and reports no
  // change; SQLite knows it inserts.
  const auto with_insert = database.execute(
      "WITH c(i) AS (VALUES (1), (2), (3)) INSERT INTO t (v) SELECT 'v' || i FROM c");
  REQUIRE(database.changes() == 3);
  (void)with_insert;

  // Comments in front of a statement do not hide it either.
  database.execute("/* a comment */ INSERT INTO t (v) VALUES ('x')");
  REQUIRE(database.changes() == 1);

  // RETURNING still counts the rows it wrote.
  database.execute("INSERT INTO t (v) VALUES ('r') RETURNING id");
  REQUIRE(database.changes() == 1);

  // A SELECT after a write must not inherit the write's count.
  database.execute("SELECT * FROM t");
  REQUIRE(database.changes() == 0);

  // Neither does EXPLAIN, DDL or transaction control.
  database.execute("INSERT INTO t (v) VALUES ('y')");
  REQUIRE(database.changes() == 1);
  database.execute("EXPLAIN INSERT INTO t (v) VALUES ('z')");
  REQUIRE(database.changes() == 0);
  database.execute("CREATE INDEX t_v ON t (v)");
  REQUIRE(database.changes() == 0);
  database.execute("BEGIN");
  REQUIRE(database.changes() == 0);
  database.execute("ROLLBACK");
  REQUIRE(database.changes() == 0);

  // UPDATE and DELETE are counted as before.
  database.execute("INSERT INTO t (v) VALUES ('u1'), ('u2'), ('u3')");
  REQUIRE(database.changes() == 3);
  database.execute("UPDATE t SET v = 'w' WHERE v = 'u1'");
  REQUIRE(database.changes() == 1);
  database.execute("DELETE FROM t WHERE v = 'w'");
  REQUIRE(database.changes() == 1);
}

TEST_CASE("A statement that starts with a separator is not credited with the write before it",
          "[sqlite][changes]") {
  dbexplorer_test::TempDatabase fixture{"sqlite_separator_attribution"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  database.execute("INSERT INTO t (v) VALUES ('a'), ('b')");
  REQUIRE(database.changes() == 2);

  // The text starts with a separator, so a leading-keyword test reads `;` and
  // falls back on the counter it was just given. The statement SQLite compiled is
  // a CREATE, which writes no rows.
  database.execute("; CREATE TABLE u(v)");
  REQUIRE(database.changes() == 0);
  database.execute("CREATE TABLE u2(v)");
  REQUIRE(database.changes() == 0);
  // Dropping and altering are bookkeeping too, and a table really is gone.
  database.execute("DROP TABLE u");
  REQUIRE(database.changes() == 0);

  // A separator- and comment-led *write* is still counted as a write.
  database.execute(";  -- a note\n INSERT INTO t (v) VALUES ('c')");
  REQUIRE(database.changes() == 1);
}

TEST_CASE("A prepared SELECT reports zero instead of the write that ran before it",
          "[sqlite][changes]") {
  dbexplorer_test::TempDatabase fixture{"sqlite_prepared_attribution"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  database.execute("INSERT INTO t (v) VALUES ('a'), ('b'), ('c')");
  REQUIRE(database.changes() == 3);

  auto statement = database.prepare("SELECT id FROM t ORDER BY id");
  statement->run({});
  // Its own count and the database's both say zero: those three rows belong to
  // the INSERT above, not to this SELECT.
  REQUIRE(statement->changes() == 0);
  REQUIRE(database.changes() == 0);

  // The same statement prepared for writes still counts what it writes.
  auto insert = database.prepare("INSERT INTO t (v) VALUES (?1)");
  insert->run({SqlValue{std::string{"d"}}});
  REQUIRE(insert->changes() == 1);
  REQUIRE(database.changes() == 1);

  // Running the SELECT again does not bring the write's count back.
  statement->run({});
  REQUIRE(statement->changes() == 0);
  REQUIRE(database.changes() == 0);
}

TEST_CASE("WITH and RETURNING report the rows they really wrote on every path",
          "[sqlite][changes]") {
  dbexplorer_test::TempDatabase fixture{"sqlite_with_returning"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");

  // A leading separator hides `WITH` from any keyword test, and SQLite inserts.
  database.execute(
      ";  WITH c(i) AS (VALUES (1), (2), (3)) INSERT INTO t (v) SELECT 'v' || i FROM c");
  REQUIRE(database.changes() == 3);

  auto cursor = database.scan("UPDATE t SET v = v || '!' WHERE id > 0 RETURNING id");
  std::vector<SqlValue> row;
  long long rows = 0;
  while (cursor->next(row)) ++rows;
  REQUIRE(rows == 3);
  REQUIRE(database.changes() == 3);

  auto statement = database.prepare("DELETE FROM t WHERE id = ?1 RETURNING id");
  statement->run({SqlValue{std::int64_t{1}}});
  REQUIRE(statement->changes() == 1);
  REQUIRE(database.changes() == 1);
  // A run that matches nothing writes nothing, and says so.
  statement->run({SqlValue{std::int64_t{999}}});
  REQUIRE(statement->changes() == 0);
  REQUIRE(database.changes() == 0);
}

TEST_CASE("A cursor is attributed the rows it wrote, not a write that ran in between",
          "[sqlite][changes]") {
  dbexplorer_test::TempDatabase fixture{"sqlite_cursor_attribution"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  database.execute("INSERT INTO t (v) VALUES ('a'), ('b'), ('c')");
  REQUIRE(database.changes() == 3);

  // Scanned but not stepped yet, so nothing has run for this statement.
  auto cursor = database.scan("UPDATE t SET v = 'z' WHERE id <= 3 RETURNING id");
  // Another statement writes in between: those rows are its own.
  database.execute("INSERT INTO t (v) VALUES ('d')");
  REQUIRE(database.changes() == 1);

  std::vector<SqlValue> row;
  long long rows = 0;
  while (cursor->next(row)) ++rows;
  REQUIRE(rows == 3);
  // The cursor reports its own three rows: not the INSERT's one, not their sum.
  REQUIRE(database.changes() == 3);
}

TEST_CASE("The statement counter counts what is unfinalised", "[sqlite][resources]") {
  dbexplorer_test::TempDatabase fixture{"sqlite_statement_accounting"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY)");

  dbexplorer::database::SqliteDatabase database;
  database.open(fixture.path());
  REQUIRE(database.unfinalised_statement_count() == 0);
  {
    auto cursor = database.scan("SELECT id FROM t");
    REQUIRE(database.unfinalised_statement_count() == 1);
    auto statement = database.prepare("SELECT id FROM t WHERE id = ?1");
    REQUIRE(database.unfinalised_statement_count() == 2);
  }
  REQUIRE(database.unfinalised_statement_count() == 0);
}

// Runs `body` once for every allocation count in range, reporting how many of
// those runs really hit the injected failure. The body must not leak: after every
// run the connection is asked what it still holds.
template <typename Body>
int inject_allocation_failures(dbexplorer::database::SqliteDatabase& database, Body&& body) {
  int injected = 0;
  for (std::size_t fail_on = 1; fail_on <= 32; ++fail_on) {
    dbexplorer_test::AllocationFault::arm(fail_on);
    try {
      body();
    } catch (const std::bad_alloc&) {
      ++injected;
    } catch (const DatabaseError&) {
      // A rejection unrelated to the fault; the leak check below still applies.
    }
    // Disarmed before any assertion: the test framework allocates too.
    dbexplorer_test::AllocationFault::disarm();
    INFO("injected failure on allocation " << fail_on);
    REQUIRE(database.unfinalised_statement_count() == 0);
  }
  dbexplorer_test::AllocationFault::disarm();
  return injected;
}

TEST_CASE("A failing allocation while preparing leaves no statement behind",
          "[sqlite][fault][resources]") {
  dbexplorer_test::TempDatabase fixture{"sqlite_prepare_fault"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");

  dbexplorer::database::SqliteDatabase database;
  database.open(fixture.path());
  REQUIRE(database.unfinalised_statement_count() == 0);

  // Every allocation count from the first to the thirty-second is made to fail in
  // turn: the statement itself, the SQL string it keeps and anything the
  // construction needs are all covered by that sweep. No Catch2 assertion inside
  // the body: the injected failure may land on any of its allocations, and a
  // `REQUIRE` would report that as an unexpected exception instead of a case.
  const int injected = inject_allocation_failures(database, [&] {
    auto statement = database.prepare("INSERT INTO t (v) VALUES (?1)");
    (void)statement;
  });
  INFO("injected failures: " << injected);
  REQUIRE(injected > 0);

  // The connection is untouched by all of it and still works.
  REQUIRE(database.unfinalised_statement_count() == 0);
  REQUIRE(database.execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(-1) == 0);
}

TEST_CASE("A failing allocation while scanning leaves no statement behind",
          "[sqlite][fault][resources]") {
  dbexplorer_test::TempDatabase fixture{"sqlite_scan_fault"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t (v) VALUES ('a'), ('b')");

  dbexplorer::database::SqliteDatabase database;
  database.open(fixture.path());
  REQUIRE(database.unfinalised_statement_count() == 0);

  const int injected = inject_allocation_failures(database, [&] {
    auto cursor = database.scan("SELECT id, v FROM t ORDER BY id");
    std::vector<SqlValue> row;
    // Stepping allocates too, so the sweep covers a failure while rows are read
    // as well as one while the cursor is created.
    (void)cursor->next(row);
  });
  INFO("injected failures: " << injected);
  REQUIRE(injected > 0);

  REQUIRE(database.unfinalised_statement_count() == 0);
  auto cursor = database.scan("SELECT id, v FROM t ORDER BY id");
  std::vector<SqlValue> row;
  long long rows = 0;
  while (cursor->next(row)) ++rows;
  REQUIRE(rows == 2);
}

TEST_CASE("A cursor refuses to step after its database is closed", "[sqlite][lifecycle]") {
  dbexplorer_test::TempDatabase fixture{"sqlite_cursor_after_close"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY)");
  fixture.execute("INSERT INTO t (id) VALUES (1), (2)");

  dbexplorer::database::SqliteDatabase database;
  database.open(fixture.path());
  auto cursor = database.scan("SELECT id FROM t ORDER BY id");
  auto statement = database.prepare("SELECT id FROM t");
  std::vector<SqlValue> row;
  REQUIRE(cursor->next(row));

  database.close();

  bool cursor_refused = false;
  try {
    (void)cursor->next(row);
  } catch (const DatabaseError& error) {
    cursor_refused = error.error_code() == SQLITE_MISUSE;
  }
  REQUIRE(cursor_refused);
  // The refusal leaves the cursor finished instead of throwing on every call.
  REQUIRE_FALSE(cursor->next(row));

  bool run_refused = false;
  try {
    statement->run({});
  } catch (const DatabaseError& error) {
    run_refused = error.error_code() == SQLITE_MISUSE;
  }
  REQUIRE(run_refused);

  // Destroying both after the close is supported: the statements are finalised
  // while the connection they belong to is still owned.
  cursor.reset();
  statement.reset();
}

TEST_CASE("A cursor and a prepared statement survive their database being destroyed",
          "[sqlite][lifecycle][resources]") {
  dbexplorer_test::TempDatabase fixture{"sqlite_cursor_after_owner"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY)");
  fixture.execute("INSERT INTO t (id) VALUES (1), (2), (3)");

  std::unique_ptr<dbexplorer::database::RowCursor> cursor;
  std::unique_ptr<dbexplorer::database::PreparedStatement> statement;
  {
    auto database = dbexplorer::database::make_sqlite_database();
    database->open(fixture.path());
    cursor = database->scan("SELECT id FROM t ORDER BY id");
    statement = database->prepare("SELECT id FROM t");
    std::vector<SqlValue> row;
    REQUIRE(cursor->next(row));  // one row only: the statement stays open
  }

  // The database is gone. Reading is refused rather than undefined.
  std::vector<SqlValue> row;
  bool cursor_refused = false;
  try {
    (void)cursor->next(row);
  } catch (const DatabaseError& error) {
    cursor_refused = error.error_code() == SQLITE_MISUSE;
  }
  REQUIRE(cursor_refused);
  bool run_refused = false;
  try {
    statement->run({});
  } catch (const DatabaseError& error) {
    run_refused = error.error_code() == SQLITE_MISUSE;
  }
  REQUIRE(run_refused);

  // Destruction after the owner is gone is the supported part, and this runs
  // under the sanitizer builds.
  cursor.reset();
  statement.reset();
}

TEST_CASE("A moved cursor keeps its statement and the old handle reports no rows",
          "[sqlite][lifecycle]") {
  dbexplorer_test::TempDatabase fixture{"sqlite_cursor_move"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY)");
  fixture.execute("INSERT INTO t (id) VALUES (1), (2), (3)");

  dbexplorer::database::SqliteDatabase database;
  database.open(fixture.path());
  std::unique_ptr<dbexplorer::database::RowCursor> cursor =
      database.scan("SELECT id FROM t ORDER BY id");
  std::unique_ptr<dbexplorer::database::RowCursor> moved = std::move(cursor);
  REQUIRE(cursor == nullptr);

  std::vector<SqlValue> row;
  long long rows = 0;
  while (moved->next(row)) ++rows;
  REQUIRE(rows == 3);
  REQUIRE_FALSE(moved->next(row));
}

TEST_CASE("Moving a database carries its connection, and the old object refuses work",
          "[sqlite][lifecycle]") {
  dbexplorer_test::TempDatabase fixture{"sqlite_database_move"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY)");
  fixture.execute("INSERT INTO t (id) VALUES (1), (2), (3)");

  dbexplorer::database::SqliteDatabase source;
  source.open(fixture.path());
  auto cursor = source.scan("SELECT id FROM t ORDER BY id");
  auto statement = source.prepare("SELECT id FROM t WHERE id = ?1");

  {
    dbexplorer::database::SqliteDatabase moved(std::move(source));
    REQUIRE(moved.is_open());
    REQUIRE_FALSE(source.is_open());
    // What the database handed out before the move is still on the connection.
    std::vector<SqlValue> row;
    long long rows = 0;
    while (cursor->next(row)) ++rows;
    REQUIRE(rows == 3);
    statement->run({SqlValue{std::int64_t{2}}});
    REQUIRE(statement->changes() == 0);
  }

  // The moved-from database is closed as far as it is concerned.
  bool refused = false;
  try {
    (void)source.scan("SELECT 1");
  } catch (const DatabaseError& error) {
    refused = error.error_code() == SQLITE_MISUSE;
  }
  REQUIRE(refused);
}
