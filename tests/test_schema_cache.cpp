#include <tuple>

#include "catch_amalgamated.hpp"
#include "test_fixture.hpp"

#include "dbexplorer/services/schema_cache.hpp"
#include "dbexplorer/services/table_data_service.hpp"

using dbexplorer_test::CountingDatabase;
using dbexplorer_test::TempDatabase;

namespace {
void seed(TempDatabase& fixture, int rows = 500) {
  fixture.execute("CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT, score REAL)");
  fixture.execute("CREATE INDEX items_name ON items (name)");
  fixture.execute("CREATE VIEW item_names AS SELECT name FROM items");
  fixture.execute("BEGIN");
  fixture.execute("WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < " +
                  std::to_string(rows) +
                  ") INSERT INTO items (name, score) SELECT 'name ' || i, i * 1.5 FROM c");
  fixture.execute("COMMIT");
}
}  // namespace

TEST_CASE("Metadata is queried once and then served from the cache", "[cache]") {
  TempDatabase fixture{"cache_metadata"};
  seed(fixture);
  CountingDatabase counting{fixture.get()};
  dbexplorer::services::SchemaService service{counting};
  dbexplorer::services::SchemaCache cache{service};

  // Two full rounds over the same objects.
  for (int round = 0; round < 2; ++round) {
    REQUIRE(cache.objects().size() == 3);  // table, view and index
    const auto& schema = cache.describe("items");
    REQUIRE(schema.columns.size() == 3);
    REQUIRE(cache.indexes_for("items").size() == 1);
    REQUIRE(cache.triggers_for("items").empty());
    REQUIRE(cache.row_count("items") == 500);
  }

  // The second round costs nothing, and the cache says so.
  REQUIRE(cache.hits() > 0);
  const std::size_t after_first_round = counting.statement_count();
  // The results are not needed here; only the queries behind them are.
  std::ignore = cache.objects();
  std::ignore = cache.describe("items");
  std::ignore = cache.indexes_for("items");
  std::ignore = cache.row_count("items");
  REQUIRE(counting.statement_count() == after_first_round);
}

TEST_CASE("Invalidation makes the next access query again", "[cache]") {
  TempDatabase fixture{"cache_invalidate"};
  seed(fixture);
  CountingDatabase counting{fixture.get()};
  dbexplorer::services::SchemaService service{counting};
  dbexplorer::services::SchemaCache cache{service};

  REQUIRE(cache.row_count("items") == 500);
  fixture.execute("INSERT INTO items (name) VALUES ('added')");
  // The application does not see the other connection's write until it refreshes.
  REQUIRE(cache.row_count("items") == 500);
  REQUIRE(counting.count_matching("COUNT(") == 1);

  cache.invalidate();
  REQUIRE_FALSE(cache.loaded());
  REQUIRE(cache.row_count("items") == 501);
  REQUIRE(counting.count_matching("COUNT(") == 2);
}

TEST_CASE("Navigating pages does not recount or re-describe the table", "[cache][pagination]") {
  TempDatabase fixture{"cache_pagination"};
  seed(fixture, 1000);
  CountingDatabase counting{fixture.get()};
  dbexplorer::services::SchemaService service{counting};
  dbexplorer::services::SchemaCache cache{service};
  dbexplorer::services::TableDataService data{counting, &cache};

  dbexplorer::services::PageRequest request;
  request.table = "items";
  request.page_size = 100;
  request.sort_column = "score";
  request.sort_direction = dbexplorer::services::SortDirection::Descending;
  request.known_total_rows = cache.row_count("items");
  // Warm the column metadata, then start counting: from here on a page must cost
  // exactly one SELECT.
  std::ignore = cache.describe("items");
  counting.reset();

  for (long long page_index = 0; page_index < 10; ++page_index) {
    request.page = page_index;
    const auto page = data.fetch_page(request);
    REQUIRE(page.rows.size() == 100);
    REQUIRE(page.total_rows == 1000);
  }

  // Ten pages, ten SELECTs: no COUNT(*) and no schema lookup per navigation.
  REQUIRE(counting.count_matching("COUNT(") == 0);
  REQUIRE(counting.count_matching("sqlite_master") == 0);
  REQUIRE(counting.count_matching("PRAGMA") == 0);
  REQUIRE(counting.count_matching("SELECT *") == 10);
}

TEST_CASE("Sorted pages have a stable tie-breaker", "[pagination]") {
  TempDatabase fixture{"pagination_stable"};
  fixture.execute("CREATE TABLE dup (id INTEGER PRIMARY KEY, group_id INTEGER)");
  fixture.execute("INSERT INTO dup (group_id) VALUES (1), (1), (1), (2), (2), (2)");
  dbexplorer::services::TableDataService data{fixture.get()};

  dbexplorer::services::PageRequest request;
  request.table = "dup";
  request.page_size = 2;
  request.sort_column = "group_id";

  std::vector<long long> seen;
  for (long long page_index = 0; page_index < 3; ++page_index) {
    request.page = page_index;
    const auto page = data.fetch_page(request);
    for (const auto& row : page.rows) seen.push_back(row[0].as_integer().value_or(-1));
  }
  // Every row exactly once: equal sort values cannot swap between pages.
  REQUIRE(seen.size() == 6);
  std::vector<long long> sorted = seen;
  std::sort(sorted.begin(), sorted.end());
  REQUIRE(seen == std::vector<long long>{1, 2, 3, 4, 5, 6});
  REQUIRE(sorted == std::vector<long long>{1, 2, 3, 4, 5, 6});
}

TEST_CASE("Absurd page sizes and page numbers are refused", "[pagination]") {
  TempDatabase fixture{"pagination_bounds"};
  seed(fixture, 10);
  dbexplorer::services::TableDataService data{fixture.get()};

  dbexplorer::services::PageRequest request;
  request.table = "items";
  request.page_size = dbexplorer::services::TableDataService::kMaxPageSize + 1;
  REQUIRE_THROWS_AS(data.fetch_rows(request), dbexplorer::database::DatabaseError);

  request.page_size = 100;
  request.page = std::numeric_limits<long long>::max();
  REQUIRE_THROWS_AS(data.fetch_rows(request), dbexplorer::database::DatabaseError);

  // A page beyond the data is empty, not an error.
  request.page = 50;
  const auto page = data.fetch_rows(request);
  REQUIRE(page.rows.empty());
}
