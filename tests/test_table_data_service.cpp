#include <filesystem>

#include "catch_amalgamated.hpp"
#include "test_fixture.hpp"

#include "dbexplorer/database/database.hpp"
#include "dbexplorer/services/table_data_service.hpp"

namespace {

dbexplorer_test::FileGuard make_filled_database(const std::string& name, int rows) {
  const auto path = dbexplorer_test::unique_temp_path(name);
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(path);
  database->execute("CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT, value REAL)");
  for (int i = 1; i <= rows; ++i) {
    database->execute("INSERT INTO items (id, name, value) VALUES (?1, ?2, ?3)",
                      {static_cast<long long>(i), "item-" + std::to_string(i), i * 1.5});
  }
  return dbexplorer_test::FileGuard{path};
}

}  // namespace

TEST_CASE("Pages return a slice of the table", "[data]") {
  const auto path = make_filled_database("dbexplorer_data_page.db", 25);
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(path);
  dbexplorer::services::TableDataService service{*database};

  dbexplorer::services::PageRequest request;
  request.table = "items";
  request.page = 1;
  request.page_size = 10;
  const auto page = service.fetch_page(request);

  REQUIRE(page.rows.size() == 10);
  REQUIRE(page.total_rows == 25);
  REQUIRE(page.columns.size() == 3);
  REQUIRE(page.row(0)[0].as_integer().value_or(0) == 11);

  std::filesystem::remove(path);
}

TEST_CASE("Sorting orders rows by the requested column", "[data]") {
  const auto path = make_filled_database("dbexplorer_data_sort.db", 5);
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(path);
  dbexplorer::services::TableDataService service{*database};

  dbexplorer::services::PageRequest request;
  request.table = "items";
  request.sort_column = "name";
  request.sort_direction = dbexplorer::services::SortDirection::Descending;
  const auto page = service.fetch_page(request);
  REQUIRE(page.row(0)[1].to_display_string() == "item-5");

  std::filesystem::remove(path);
}

TEST_CASE("Filtering narrows both rows and totals", "[data]") {
  const auto path = make_filled_database("dbexplorer_data_filter.db", 20);
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(path);
  dbexplorer::services::TableDataService service{*database};

  dbexplorer::services::PageRequest request;
  request.table = "items";
  request.filter = "item-1";
  const auto page = service.fetch_page(request);
  REQUIRE(page.total_rows == 11);  // item-1, item-10..item-19
  REQUIRE(page.rows.size() == 11);

  std::filesystem::remove(path);
}

TEST_CASE("NULL values survive a round trip", "[data]") {
  const auto path = dbexplorer_test::FileGuard{
      dbexplorer_test::unique_temp_path("dbexplorer_data_null.db")};
  std::filesystem::remove(path);
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(path);
  database->execute("CREATE TABLE t (a TEXT)");
  database->execute("INSERT INTO t VALUES (NULL)");
  dbexplorer::services::TableDataService service{*database};

  dbexplorer::services::PageRequest request;
  request.table = "t";
  const auto page = service.fetch_page(request);
  REQUIRE(page.rows.size() == 1);
  REQUIRE(page.row(0)[0].is_null());

  std::filesystem::remove(path);
}
