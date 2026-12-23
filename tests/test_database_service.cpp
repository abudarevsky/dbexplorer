#include <filesystem>

#include "catch_amalgamated.hpp"
#include "test_fixture.hpp"

#include "dbexplorer/database/database.hpp"
#include "dbexplorer/services/database_service.hpp"

TEST_CASE("Statistics count objects and report integrity", "[database]") {
  const auto path = dbexplorer_test::FileGuard{
      dbexplorer_test::unique_temp_path("dbexplorer_dbstats.db")};
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(path);
  database->execute("CREATE TABLE a (id INTEGER PRIMARY KEY, b_id INTEGER REFERENCES b(id))");
  database->execute("CREATE TABLE b (id INTEGER PRIMARY KEY)");
  database->execute("CREATE VIEW v AS SELECT * FROM b");
  database->execute("CREATE INDEX ix_a ON a(b_id)");
  database->execute("CREATE TRIGGER tg AFTER INSERT ON b BEGIN SELECT 1; END");
  database->execute("INSERT INTO b (id) VALUES (1), (2)");

  dbexplorer::services::DatabaseService service{*database};
  // Opening the statistics is cheap; the integrity check is a separate request.
  const auto stats = service.collect();
  REQUIRE(stats.table_count == 2);
  REQUIRE(stats.view_count == 1);
  REQUIRE(stats.index_count == 1);
  REQUIRE(stats.trigger_count == 1);
  REQUIRE(stats.foreign_key_count == 1);
  REQUIRE(stats.integrity == "not checked");
  dbexplorer::services::DatabaseService::Options with_integrity;
  with_integrity.check_integrity = true;
  const auto checked = service.collect(with_integrity);
  REQUIRE(checked.integrity == "ok");
  REQUIRE(checked.integrity_checked);
  REQUIRE(stats.page_size > 0);
  REQUIRE(stats.file_size_bytes > 0);

  const auto definition = service.object_definition("v");
  REQUIRE(definition.find("SELECT") != std::string::npos);
  REQUIRE(service.object_definition("does_not_exist").empty());

  std::filesystem::remove(path);
}

TEST_CASE("Statistics say what was measured and what was not", "[info][cost]") {
  dbexplorer_test::TempDatabase fixture{"info_service_cost"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t VALUES (1, 'a'), (2, 'b')");
  dbexplorer::services::DatabaseService service{fixture.get()};

  const auto cheap = service.collect();
  REQUIRE_FALSE(cheap.row_counts_measured);
  REQUIRE_FALSE(cheap.integrity_checked);
  REQUIRE(cheap.integrity == "not checked");
  // The table is still listed: an unmeasured count is -1, never a zero that
  // would read as "this table is empty".
  REQUIRE(cheap.table_rows.size() == 1);
  REQUIRE(cheap.table_rows[0].first == "t");
  REQUIRE(cheap.table_rows[0].second == -1);

  dbexplorer::services::DatabaseService::Options everything;
  everything.exact_row_counts = true;
  everything.check_integrity = true;
  const auto measured = service.collect(everything);
  REQUIRE(measured.row_counts_measured);
  REQUIRE(measured.table_rows[0].second == 2);
  REQUIRE(measured.integrity_checked);
  REQUIRE(measured.integrity == "ok");
}
