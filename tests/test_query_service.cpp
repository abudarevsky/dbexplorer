#include <filesystem>

#include "catch_amalgamated.hpp"

#include "dbexplorer/database/database.hpp"
#include "dbexplorer/services/query_service.hpp"

namespace {
std::filesystem::path fresh_database(const std::string& name) {
  const auto path = std::filesystem::temp_directory_path() / name;
  std::filesystem::remove(path);
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(path);
  database->execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  return path;
}
}  // namespace

TEST_CASE("SELECT returns a result set and a timing", "[query]") {
  const auto path = fresh_database("dbexplorer_query_select.db");
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(path);
  database->execute("INSERT INTO t (name) VALUES ('a'), ('b')");

  dbexplorer::services::QueryService service{*database};
  const auto outcome = service.run("SELECT id, name FROM t ORDER BY id");
  REQUIRE_FALSE(outcome.failed());
  REQUIRE(outcome.result.rows.size() == 2);
  REQUIRE(outcome.result.columns.size() == 2);
  REQUIRE(outcome.elapsed_milliseconds >= 0.0);
  REQUIRE(outcome.changes == 2);

  std::filesystem::remove(path);
}

TEST_CASE("Statements that modify data report their row count", "[query]") {
  const auto path = fresh_database("dbexplorer_query_modify.db");
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(path);
  dbexplorer::services::QueryService service{*database};

  const auto insert = service.run("INSERT INTO t (name) VALUES ('x'), ('y')");
  REQUIRE(insert.changes == 2);
  REQUIRE(insert.result.rows.empty());

  const auto update = service.run("UPDATE t SET name = 'z'");
  REQUIRE(update.changes == 2);

  std::filesystem::remove(path);
}

TEST_CASE("Several statements run in order", "[query]") {
  const auto path = fresh_database("dbexplorer_query_script.db");
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(path);
  dbexplorer::services::QueryService service{*database};

  const auto outcome = service.run("CREATE TABLE u (a INTEGER); INSERT INTO u VALUES (1); "
                                   "INSERT INTO u VALUES (2); SELECT COUNT(*) FROM u;");
  REQUIRE_FALSE(outcome.failed());
  REQUIRE(outcome.statement_count == 4);
  REQUIRE(outcome.result.rows.size() == 1);
  REQUIRE(outcome.result.row(0)[0].as_integer().value_or(0) == 2);

  std::filesystem::remove(path);
}

TEST_CASE("Errors are reported without throwing", "[query]") {
  const auto path = fresh_database("dbexplorer_query_error.db");
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(path);
  dbexplorer::services::QueryService service{*database};

  const auto outcome = service.run("SELECT * FROM missing_table; SELECT 1");
  REQUIRE(outcome.failed());
  REQUIRE(outcome.errors.size() == 1);
  REQUIRE(outcome.errors[0].find("missing_table") != std::string::npos);
  // The remaining statement still runs.
  REQUIRE(outcome.result.rows.size() == 1);

  std::filesystem::remove(path);
}
