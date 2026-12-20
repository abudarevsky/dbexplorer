#include <filesystem>

#include "catch_amalgamated.hpp"

#include "dbexplorer/database/database.hpp"
#include "dbexplorer/services/query_service.hpp"
#include "test_fixture.hpp"

namespace {
using dbexplorer_test::TempDatabase;
}  // namespace

TEST_CASE("SELECT reports no changes even right after DML", "[query]") {
  TempDatabase fixture{"query_select"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  database.execute("INSERT INTO t (name) VALUES ('a'), ('b')");

  dbexplorer::services::QueryService service{database};
  const auto outcome = service.run("SELECT id, name FROM t ORDER BY id");
  REQUIRE_FALSE(outcome.failed());
  REQUIRE(outcome.result.rows.size() == 2);
  REQUIRE(outcome.result.columns.size() == 2);
  REQUIRE(outcome.elapsed_milliseconds >= 0.0);
  // A SELECT never modifies rows: reporting the previous INSERT's count here
  // would be a stale number attributed to the wrong statement.
  REQUIRE(outcome.changes == 0);
  REQUIRE(outcome.statements.size() == 1);
  REQUIRE(outcome.statements[0].returned_rows);
  REQUIRE(outcome.statements[0].rows == 2);
  REQUIRE(outcome.statements[0].changes == 0);
}

TEST_CASE("DDL and transaction control do not reuse a change count", "[query]") {
  TempDatabase fixture{"query_ddl"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  dbexplorer::services::QueryService service{database};

  REQUIRE(service.run("INSERT INTO t (name) VALUES ('a')").changes == 1);
  REQUIRE(service.run("CREATE TABLE u (a INTEGER)").changes == 0);
  REQUIRE(service.run("BEGIN").changes == 0);
  REQUIRE(service.run("COMMIT").changes == 0);
  REQUIRE(service.run("PRAGMA table_info(t)").changes == 0);
}

TEST_CASE("Statements that modify data report their row count", "[query]") {
  TempDatabase fixture{"query_modify"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  dbexplorer::services::QueryService service{database};

  const auto insert = service.run("INSERT INTO t (name) VALUES ('x'), ('y')");
  REQUIRE(insert.changes == 2);
  REQUIRE(insert.result.rows.empty());

  const auto update = service.run("UPDATE t SET name = 'z'");
  REQUIRE(update.changes == 2);

  const auto delete_rows = service.run("DELETE FROM t WHERE name = 'z'");
  REQUIRE(delete_rows.changes == 2);

  // DML with RETURNING keeps its count *and* returns rows.
  const auto returning = service.run("INSERT INTO t (name) VALUES ('r1'), ('r2') RETURNING id");
  REQUIRE(returning.changes == 2);
  REQUIRE(returning.result.rows.size() == 2);
  REQUIRE(returning.statements[0].changes == 2);
}

TEST_CASE("Several statements run in order", "[query]") {
  TempDatabase fixture{"query_script"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  dbexplorer::services::QueryService service{database};

  const auto outcome = service.run("CREATE TABLE u (a INTEGER); INSERT INTO u VALUES (1); "
                                   "INSERT INTO u VALUES (2); SELECT COUNT(*) FROM u;");
  REQUIRE_FALSE(outcome.failed());
  REQUIRE(outcome.statement_count() == 4);
  REQUIRE(outcome.attempted == 4);
  REQUIRE(outcome.succeeded == 4);
  REQUIRE(outcome.result.rows.size() == 1);
  REQUIRE(outcome.result.row(0)[0].as_integer().value_or(0) == 2);
  // Only the two INSERTs counted; CREATE TABLE and SELECT reported nothing.
  REQUIRE(outcome.changes == 2);
}

TEST_CASE("A script stops at the first error by default", "[query][policy]") {
  TempDatabase fixture{"query_stop"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  dbexplorer::services::QueryService service{database};

  // The destructive statement after the failure must not run.
  const auto outcome = service.run("SELECT * FROM missing_table; DROP TABLE t;");
  REQUIRE(outcome.failed());
  REQUIRE(outcome.errors.size() == 1);
  REQUIRE(outcome.errors[0].find("missing_table") != std::string::npos);
  REQUIRE(outcome.attempted == 1);
  REQUIRE(outcome.succeeded == 0);
  // The statement that could not be compiled is reported, and nothing after it
  // is even parsed: the parser cannot find a boundary in a script it cannot read.
  REQUIRE(outcome.statements.size() == 1);
  REQUIRE(outcome.statements[0].failed());
  REQUIRE(database.execute("SELECT COUNT(*) FROM sqlite_master WHERE name = 't'")
              .row(0)[0]
              .as_integer()
              .value_or(0) == 1);
}

TEST_CASE("Continuing past an error is an explicit choice", "[query][policy]") {
  TempDatabase fixture{"query_continue"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  dbexplorer::services::QueryService service{database};

  // A constraint violation is only visible when the statement runs, so the
  // parser can still find the boundary of the statement after it.
  const auto outcome = service.run(
      "INSERT INTO t (id, name) VALUES (1, 'first');"
      "INSERT INTO t (id, name) VALUES (1, 'duplicate');"
      "INSERT INTO t (id, name) VALUES (2, 'kept');",
      dbexplorer::services::ScriptPolicy::ContinueOnError);
  REQUIRE(outcome.failed());
  REQUIRE(outcome.attempted == 3);
  REQUIRE(outcome.succeeded == 2);
  REQUIRE(outcome.changes == 2);
  REQUIRE(database.execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(0) == 2);

  // By default the same script stops at the duplicate.
  TempDatabase stopped{"query_continue_stop"};
  stopped.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  dbexplorer::services::QueryService stopping{stopped.get()};
  const auto halted = stopping.run(
      "INSERT INTO t (id, name) VALUES (1, 'first'); "
      "INSERT INTO t (id, name) VALUES (1, 'duplicate'); "
      "INSERT INTO t (id, name) VALUES (2, 'kept');");
  REQUIRE(halted.failed());
  REQUIRE(halted.attempted == 2);
  REQUIRE(halted.succeeded == 1);
  REQUIRE(stopped.get().execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(0) == 1);
}

TEST_CASE("A trigger script is one statement and its body does not run", "[query][script]") {
  TempDatabase fixture{"query_trigger"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE log (msg TEXT)");
  database.execute("CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT)");
  dbexplorer::services::QueryService service{database};

  // Brackets, a comment, a quoted semicolon and a multi-statement trigger body:
  // none of these may split the statement.
  const std::string script =
      "CREATE TRIGGER [after_insert] AFTER INSERT ON items BEGIN"
      "  -- a comment; with a semicolon\n"
      "  INSERT INTO log (msg) VALUES ('added; really');"
      "  UPDATE items SET name = 'seen' WHERE id = NEW.id;"
      "END;";
  const auto outcome = service.run(script);
  REQUIRE_FALSE(outcome.failed());
  REQUIRE(outcome.statement_count() == 1);
  REQUIRE(database.execute("SELECT COUNT(*) FROM sqlite_master WHERE type = 'trigger'")
              .row(0)[0]
              .as_integer()
              .value_or(0) == 1);

  // The body runs only when the trigger fires, not when the script is created.
  REQUIRE(database.execute("SELECT COUNT(*) FROM log").row(0)[0].as_integer().value_or(0) == 0);
  database.execute("INSERT INTO items (name) VALUES ('one')");
  REQUIRE(database.execute("SELECT COUNT(*) FROM log").row(0)[0].as_integer().value_or(0) == 1);
}

TEST_CASE("Incomplete SQL fails without running later statements", "[query][script]") {
  TempDatabase fixture{"query_incomplete"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  dbexplorer::services::QueryService service{database};

  const auto outcome = service.run("INSERT INTO t (name) VALUES ('ok'); "
                                   "INSERT INTO t (name) VALUES ('trunc");
  REQUIRE(outcome.failed());
  REQUIRE_FALSE(outcome.incomplete.empty());
  REQUIRE(database.execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(0) == 1);
}

TEST_CASE("Quoted semicolons and comments do not split statements", "[query][script]") {
  TempDatabase fixture{"query_quotes"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  dbexplorer::services::QueryService service{database};

  const auto outcome = service.run(
      "/* leading comment; with a semicolon */\n"
      "INSERT INTO t (name) VALUES ('a;b'); -- trailing; comment\n"
      "SELECT '[bracketed]' AS label;");
  REQUIRE_FALSE(outcome.failed());
  REQUIRE(outcome.statement_count() == 2);
  REQUIRE(outcome.changes == 1);
  REQUIRE(outcome.result.row(0)[0].to_display_string() == "[bracketed]");
}

TEST_CASE("A result set larger than the budget is cut and says so", "[query][budget]") {
  TempDatabase fixture{"query_budget_rows"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE big (id INTEGER PRIMARY KEY, payload TEXT)");
  database.execute("WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 5000)"
                   " INSERT INTO big (payload) SELECT 'row ' || i FROM c");

  dbexplorer::services::QueryService limited{database,
                                             dbexplorer::services::QueryLimits{100, 0}};
  const auto outcome = limited.run("SELECT * FROM big");
  REQUIRE_FALSE(outcome.failed());
  REQUIRE(outcome.result.rows.size() == 100);
  REQUIRE(outcome.truncated);
  REQUIRE(outcome.truncation_reason == "rows");
  REQUIRE(outcome.rows_dropped > 0);
  REQUIRE(outcome.rows_dropped < 5000);

  // The same query without a budget keeps everything.
  dbexplorer::services::QueryService unlimited{database,
                                               dbexplorer::services::QueryLimits::unlimited()};
  REQUIRE_FALSE(unlimited.run("SELECT * FROM big").truncated);
}

TEST_CASE("A byte budget bounds wide rows too", "[query][budget]") {
  TempDatabase fixture{"query_budget_bytes"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE wide (id INTEGER PRIMARY KEY, blob_col BLOB)");
  const std::vector<unsigned char> payload(4096, 0x41);
  for (int i = 1; i <= 20; ++i) {
    database.execute("INSERT INTO wide (id, blob_col) VALUES (?, ?)",
                     {dbexplorer::database::SqlValue{static_cast<long long>(i)},
                      dbexplorer::database::SqlValue{payload}});
  }
  // 8 rows of 4 KiB is the ceiling: the ninth would pass it.
  dbexplorer::services::QueryService limited{database,
                                             dbexplorer::services::QueryLimits{0, 8 * 4096}};
  const auto outcome = limited.run("SELECT * FROM wide");
  REQUIRE_FALSE(outcome.failed());
  REQUIRE(outcome.result.rows.size() <= 8);
  REQUIRE(outcome.truncated);
  REQUIRE(outcome.truncation_reason == "bytes");
}

TEST_CASE("The budget never changes what a DML statement does", "[query][budget]") {
  TempDatabase fixture{"query_budget_dml"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  database.execute("WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 300)"
                   " INSERT INTO t (name) SELECT 'n' || i FROM c");

  dbexplorer::services::QueryService limited{database,
                                             dbexplorer::services::QueryLimits{1, 1}};
  const auto outcome = limited.run("DELETE FROM t WHERE id <= 250");
  REQUIRE_FALSE(outcome.failed());
  REQUIRE(outcome.changes == 250);
  REQUIRE_FALSE(outcome.truncated);
  REQUIRE(database.execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(0) == 50);
}
