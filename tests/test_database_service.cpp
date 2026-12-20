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
  const auto stats = service.collect();
  REQUIRE(stats.table_count == 2);
  REQUIRE(stats.view_count == 1);
  REQUIRE(stats.index_count == 1);
  REQUIRE(stats.trigger_count == 1);
  REQUIRE(stats.foreign_key_count == 1);
  REQUIRE(stats.integrity == "ok");
  REQUIRE(stats.page_size > 0);
  REQUIRE(stats.file_size_bytes > 0);

  const auto definition = service.object_definition("v");
  REQUIRE(definition.find("SELECT") != std::string::npos);
  REQUIRE(service.object_definition("does_not_exist").empty());

  std::filesystem::remove(path);
}
