#include <algorithm>
#include <filesystem>
#include <limits>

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

TEST_CASE("Sorting reaches every row exactly once across pages", "[table][order]") {
  dbexplorer_test::TempDatabase fixture{"table_order_total"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  // Four rows share each value of `v`, so the tie-breaker decides the order.
  for (int i = 0; i < 20; ++i) {
    fixture.execute("INSERT INTO t (v) VALUES ('g" + std::to_string(i % 5) + "')");
  }
  dbexplorer::services::TableDataService service{fixture.get()};

  std::vector<std::string> seen;
  for (int page = 0; page < 4; ++page) {
    dbexplorer::services::PageRequest request;
    request.table = "t";
    request.page = page;
    request.page_size = 5;
    request.sort_column = "v";
    auto result = service.fetch_page(request);
    REQUIRE(result.order_is_stable);
    REQUIRE(result.rows.size() == 5);
    for (const auto& row : result.rows) seen.push_back(row[1].to_display_string());
  }
  REQUIRE(seen.size() == 20);
  std::vector<std::string> sorted = seen;
  std::sort(sorted.begin(), sorted.end());
  REQUIRE(seen == sorted);
}

TEST_CASE("A column named rowid is not mistaken for the hidden key", "[table][order]") {
  dbexplorer_test::TempDatabase fixture{"table_order_shadowed"};
  // Declaring `rowid` takes that one name away. SQLite still answers `_rowid_`
  // and `oid` with the hidden key, so a total order is still available.
  fixture.execute("CREATE TABLE t (rowid TEXT, v TEXT)");
  fixture.execute("INSERT INTO t VALUES ('b', 'x'), ('a', 'x'), ('c', 'x')");
  dbexplorer::services::TableDataService service{fixture.get()};

  dbexplorer::services::PageRequest request;
  request.table = "t";
  request.page_size = 10;
  request.sort_column = "v";
  const auto result = service.fetch_page(request);
  REQUIRE(result.order_is_stable);
  REQUIRE(result.rows.size() == 3);
  // Ordered by the hidden key, so the insertion order survives. Ordering by the
  // shadowing column instead would have given a, b, c.
  REQUIRE(result.row(0)[0].to_display_string() == "b");
  REQUIRE(result.row(1)[0].to_display_string() == "a");
  REQUIRE(result.row(2)[0].to_display_string() == "c");

  // With a primary key that cannot be NULL there is the object's own key to use.
  fixture.execute("CREATE TABLE u (rowid TEXT, id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO u (rowid, id, v) VALUES ('b', 2, 'x'), ('a', 1, 'x')");
  dbexplorer::services::PageRequest keyed;
  keyed.table = "u";
  keyed.page_size = 10;
  keyed.sort_column = "v";
  const auto keyed_result = service.fetch_page(keyed);
  REQUIRE(keyed_result.order_is_stable);
  REQUIRE(keyed_result.row(0)[0].to_display_string() == "a");
  REQUIRE(keyed_result.row(1)[0].to_display_string() == "b");
}

TEST_CASE("Each hidden rowid name is shadowed on its own", "[table][order]") {
  dbexplorer_test::TempDatabase fixture{"table_order_aliases"};
  // `rowid` and `_rowid_` are gone; `oid` is still the hidden key.
  fixture.execute("CREATE TABLE two (rowid TEXT, _rowid_ TEXT, v TEXT)");
  fixture.execute("INSERT INTO two VALUES ('b', 'y', 'x'), ('a', 'z', 'x')");
  // All three names are declared, in mixed case: SQLite folds case when it
  // resolves an identifier, so no route to the hidden key is left.
  fixture.execute("CREATE TABLE all_three (ROWID TEXT, _Rowid_ TEXT, OID TEXT, v TEXT)");
  fixture.execute("INSERT INTO all_three VALUES ('b', 'y', 'z', 'x'), ('a', 'w', 'v', 'x')");
  // Only `ROWID` in upper case is declared; the other two names still work.
  fixture.execute("CREATE TABLE upper (ROWID TEXT, v TEXT)");
  fixture.execute("INSERT INTO upper VALUES ('b', 'x'), ('a', 'x')");
  dbexplorer::services::TableDataService service{fixture.get()};

  dbexplorer::services::PageRequest request;
  request.page_size = 10;
  request.sort_column = "v";

  request.table = "two";
  const auto two = service.fetch_page(request);
  REQUIRE(two.order_is_stable);
  REQUIRE(two.row(0)[0].to_display_string() == "b");
  REQUIRE(two.row(1)[0].to_display_string() == "a");

  request.table = "upper";
  const auto upper = service.fetch_page(request);
  REQUIRE(upper.order_is_stable);
  REQUIRE(upper.row(0)[0].to_display_string() == "b");
  REQUIRE(upper.row(1)[0].to_display_string() == "a");

  // Nothing unique is left, so the rows are still readable but no total order
  // can be claimed.
  request.table = "all_three";
  const auto ambiguous = service.fetch_page(request);
  REQUIRE_FALSE(ambiguous.order_is_stable);
  REQUIRE(ambiguous.rows.size() == 2);
}

TEST_CASE("A nullable declared primary key is not a total order", "[table][order]") {
  dbexplorer_test::TempDatabase fixture{"table_order_nullable_pk"};
  // SQLite does not make a primary key column NOT NULL in an ordinary table, and
  // a primary key admits any number of NULLs, so `k` ties instead of separating.
  fixture.execute("CREATE TABLE p (k TEXT PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO p VALUES (NULL, 'x'), (NULL, 'x'), ('z', 'x')");
  // The same shape with every hidden rowid name taken away and no key left.
  fixture.execute("CREATE TABLE q (rowid TEXT, _rowid_ TEXT, oid TEXT, k TEXT PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO q VALUES ('1', '2', '3', NULL, 'x'), ('4', '5', '6', NULL, 'x')");
  // A key declared NOT NULL really is unique.
  fixture.execute("CREATE TABLE r (k TEXT NOT NULL PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO r VALUES ('b', 'x'), ('a', 'x')");
  dbexplorer::services::TableDataService service{fixture.get()};

  dbexplorer::services::PageRequest request;
  request.page_size = 10;
  request.sort_column = "v";

  // The nullable key is set aside and the hidden rowid orders the pages instead.
  request.table = "p";
  const auto nullable = service.fetch_page(request);
  REQUIRE(nullable.order_is_stable);
  REQUIRE(nullable.rows.size() == 3);

  request.table = "q";
  const auto ambiguous = service.fetch_page(request);
  REQUIRE_FALSE(ambiguous.order_is_stable);
  REQUIRE(ambiguous.rows.size() == 2);

  request.table = "r";
  const auto strict = service.fetch_page(request);
  REQUIRE(strict.order_is_stable);
  REQUIRE(strict.row(0)[0].to_display_string() == "a");
  REQUIRE(strict.row(1)[0].to_display_string() == "b");
}

TEST_CASE("Duplicate sort values put every row on exactly one page", "[table][order]") {
  dbexplorer_test::TempDatabase fixture{"table_order_multiplicity"};
  fixture.execute("CREATE TABLE dup (g TEXT, id INTEGER PRIMARY KEY, v TEXT)");
  for (int i = 1; i <= 20; ++i) {
    fixture.execute("INSERT INTO dup (g, id, v) VALUES ('g" + std::to_string(i % 3) + "', " +
                    std::to_string(i) + ", 'g" + std::to_string(i % 3) + "')");
  }
  dbexplorer::services::TableDataService service{fixture.get()};

  std::vector<long long> seen;
  for (int page_index = 0; page_index < 7; ++page_index) {
    dbexplorer::services::PageRequest request;
    request.table = "dup";
    request.page = page_index;
    request.page_size = 3;
    request.sort_column = "v";
    const auto result = service.fetch_page(request);
    REQUIRE(result.order_is_stable);
    for (const auto& row : result.rows) {
      seen.push_back(row[1].as_integer().value_or(-1));
    }
  }
  // Every row appears exactly once: no duplicate, no omission, no reordering.
  REQUIRE(seen.size() == 20);
  std::vector<long long> unique = seen;
  std::sort(unique.begin(), unique.end());
  REQUIRE(std::unique(unique.begin(), unique.end()) == unique.end());
  // And the order is the one the key promises: by `v`, then by `id`.
  std::vector<long long> expected;
  for (int id : {3, 6, 9, 12, 15, 18, 1, 4, 7, 10, 13, 16, 19, 2, 5, 8, 11, 14, 17, 20}) {
    expected.push_back(id);
  }
  REQUIRE(seen == expected);
}

TEST_CASE("A composite WITHOUT ROWID key orders every row once", "[table][order]") {
  dbexplorer_test::TempDatabase fixture{"table_order_composite"};
  fixture.execute("CREATE TABLE w (a TEXT NOT NULL, b INTEGER NOT NULL, v TEXT,"
                  " PRIMARY KEY (a, b)) WITHOUT ROWID");
  fixture.execute("INSERT INTO w VALUES ('b', 2, 'x'), ('a', 2, 'x'), ('b', 1, 'x'),"
                  " ('a', 1, 'x'), ('c', 1, 'x')");
  dbexplorer::services::TableDataService service{fixture.get()};

  std::vector<std::string> seen;
  for (int page_index = 0; page_index < 3; ++page_index) {
    dbexplorer::services::PageRequest request;
    request.table = "w";
    request.page = page_index;
    request.page_size = 2;
    request.sort_column = "v";
    const auto result = service.fetch_page(request);
    REQUIRE(result.order_is_stable);
    for (const auto& row : result.rows) {
      seen.push_back(row[0].to_display_string() + "/" + row[1].to_display_string());
    }
  }
  REQUIRE(seen.size() == 5);
  REQUIRE(seen == (std::vector<std::string>{"a/1", "a/2", "b/1", "b/2", "c/1"}));
}

TEST_CASE("The default and unsortable paths claim only what they have",
          "[table][order]") {
  dbexplorer_test::TempDatabase fixture{"table_order_default"};
  fixture.execute("CREATE TABLE keyed (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO keyed (id, v) VALUES (3, 'x'), (1, 'x'), (2, 'x')");
  fixture.execute("CREATE TABLE bare (rowid TEXT, _rowid_ TEXT, oid TEXT, v TEXT)");
  fixture.execute("INSERT INTO bare VALUES ('1', '2', '3', 'x'), ('4', '5', '6', 'x')");
  fixture.execute("CREATE VIEW vw AS SELECT id AS a, v AS b FROM keyed");
  dbexplorer::services::TableDataService service{fixture.get()};

  // No sort column was asked for, so the unique key orders the pages anyway.
  dbexplorer::services::PageRequest unsorted;
  unsorted.table = "keyed";
  unsorted.page_size = 2;
  const auto first = service.fetch_page(unsorted);
  REQUIRE(first.order_is_stable);
  REQUIRE(first.row(0)[0].as_integer().value_or(0) == 1);
  unsorted.page = 1;
  const auto second = service.fetch_page(unsorted);
  REQUIRE(second.order_is_stable);
  REQUIRE(second.row(0)[0].as_integer().value_or(0) == 3);

  // A sort column that does not exist is ignored rather than guessed at, and the
  // key still orders what comes back.
  dbexplorer::services::PageRequest unknown;
  unknown.table = "keyed";
  unknown.page_size = 10;
  unknown.sort_column = "nope";
  const auto ignored = service.fetch_page(unknown);
  REQUIRE(ignored.order_is_stable);
  REQUIRE(ignored.rows.size() == 3);

  // Identifiers are case-insensitive, so a differently cased name still sorts.
  dbexplorer::services::PageRequest cased;
  cased.table = "keyed";
  cased.page_size = 10;
  cased.sort_column = "V";
  const auto folded = service.fetch_page(cased);
  REQUIRE(folded.order_is_stable);
  REQUIRE(folded.row(0)[0].as_integer().value_or(0) == 1);

  // An ambiguous table keeps the default order honest too.
  dbexplorer::services::PageRequest ambiguous;
  ambiguous.table = "bare";
  ambiguous.page_size = 10;
  const auto bare = service.fetch_page(ambiguous);
  REQUIRE_FALSE(bare.order_is_stable);
  REQUIRE(bare.rows.size() == 2);

  // A view has no key of its own, sorted or not.
  dbexplorer::services::PageRequest view_unsorted;
  view_unsorted.table = "vw";
  view_unsorted.page_size = 10;
  const auto view = service.fetch_page(view_unsorted);
  REQUIRE_FALSE(view.order_is_stable);
  REQUIRE(view.rows.size() == 3);
}

TEST_CASE("Page arithmetic stays inside SQLite's range", "[table][order]") {
  dbexplorer_test::TempDatabase fixture{"table_order_bounds"};
  fixture.execute("CREATE TABLE b (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO b (v) VALUES ('x'), ('x')");
  dbexplorer::services::TableDataService service{fixture.get()};
  constexpr long long max_page_size =
      dbexplorer::services::TableDataService::kMaxPageSize;

  dbexplorer::services::PageRequest request;
  request.table = "b";
  request.page_size = max_page_size;
  REQUIRE(service.fetch_page(request).rows.size() == 2);

  request.page_size = max_page_size + 1;
  REQUIRE_THROWS_AS(service.fetch_page(request), dbexplorer::database::DatabaseError);

  // The largest page number whose offset still fits, and the one past it.
  request.page_size = 7;
  const long long last_page = std::numeric_limits<long long>::max() / 7;
  request.page = last_page;
  REQUIRE(service.fetch_page(request).rows.empty());
  request.page = last_page + 1;
  REQUIRE_THROWS_AS(service.fetch_page(request), dbexplorer::database::DatabaseError);

  // Nonsensical values are clamped rather than rejected or wrapped.
  request.page = -5;
  request.page_size = 0;
  const auto clamped = service.fetch_page(request);
  REQUIRE(clamped.page == 0);
  REQUIRE(clamped.page_size == 1);
  REQUIRE(clamped.rows.size() == 1);
}

TEST_CASE("WITHOUT ROWID and views are ordered by what they actually have",
          "[table][order]") {
  dbexplorer_test::TempDatabase fixture{"table_order_without_rowid"};
  fixture.execute("CREATE TABLE w (k TEXT PRIMARY KEY, v TEXT) WITHOUT ROWID");
  fixture.execute("INSERT INTO w VALUES ('b', 'x'), ('a', 'x'), ('c', 'x')");
  fixture.execute("CREATE VIEW vw AS SELECT k AS a, v AS b FROM w");
  dbexplorer::services::TableDataService service{fixture.get()};

  dbexplorer::services::PageRequest request;
  request.table = "w";
  request.page_size = 10;
  request.sort_column = "v";
  const auto result = service.fetch_page(request);
  // No hidden rowid exists, so the primary key is the tie-breaker.
  REQUIRE(result.order_is_stable);
  REQUIRE(result.row(0)[0].to_display_string() == "a");
  REQUIRE(result.row(2)[0].to_display_string() == "c");

  // A view has no rowid and no key: the rows are still returned, in an order the
  // database does not promise to keep.
  dbexplorer::services::PageRequest view_request;
  view_request.table = "vw";
  view_request.page_size = 10;
  view_request.sort_column = "b";
  const auto view_result = service.fetch_page(view_request);
  REQUIRE_FALSE(view_result.order_is_stable);
  REQUIRE(view_result.rows.size() == 3);
}
