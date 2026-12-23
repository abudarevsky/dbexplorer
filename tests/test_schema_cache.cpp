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

TEST_CASE("A remembered filtered count is dropped with the table it belongs to",
          "[cache][counts]") {
  TempDatabase fixture{"cache_filtered_count"};
  fixture.execute("CREATE TABLE a (v TEXT)");
  fixture.execute("CREATE TABLE b (v TEXT)");
  fixture.execute("INSERT INTO a (v) VALUES ('x'), ('y')");
  fixture.execute("INSERT INTO b (v) VALUES ('x')");
  dbexplorer::services::SchemaService service{fixture.get()};
  dbexplorer::services::SchemaCache cache{service};

  cache.remember_row_count("a", "x", 1);
  REQUIRE(cache.memoised_row_count("a", "x") == 1);
  // The same filter on a different table is a different answer.
  REQUIRE_FALSE(cache.memoised_row_count("b", "x").has_value());

  cache.invalidate_rows("a");
  REQUIRE_FALSE(cache.memoised_row_count("a", "x").has_value());

  // A filtered count is not cached under the unfiltered total: asking for the
  // whole table still measures it.
  REQUIRE(cache.row_count("b") == 1);
  REQUIRE(cache.row_count("a") == 2);
}

TEST_CASE("Filter counts are keyed by the pair, not by a concatenation", "[cache][counts]") {
  TempDatabase fixture{"cache_key_collision"};
  fixture.execute("CREATE TABLE a (v TEXT)");
  fixture.execute("CREATE TABLE ab (v TEXT)");
  fixture.execute("INSERT INTO a (v) VALUES ('x'), ('y'), ('z')");
  fixture.execute("INSERT INTO ab (v) VALUES ('x')");
  dbexplorer::services::SchemaService service{fixture.get()};
  dbexplorer::services::SchemaCache cache{service};

  // Joining the two parts would give ("a", "bc") and ("ab", "c") the same key,
  // and a remembered count would then be reported for the wrong question.
  cache.remember_row_count("a", "bc", 3);
  REQUIRE(cache.memoised_row_count("a", "bc") == 3);
  REQUIRE_FALSE(cache.memoised_row_count("ab", "c").has_value());

  cache.remember_row_count("ab", "c", 1);
  REQUIRE(cache.memoised_row_count("ab", "c") == 1);
  REQUIRE(cache.memoised_row_count("a", "bc") == 3);
  REQUIRE(cache.filtered_count_entries() == 2);

  // A filter that is a prefix of the table name is a different key too.
  cache.remember_row_count("a", "b", 1);
  REQUIRE(cache.filtered_count_entries() == 3);
  REQUIRE(cache.memoised_row_count("a", "bc") == 3);
}

TEST_CASE("Invalidating one table's counts leaves every other key alone", "[cache][counts]") {
  TempDatabase fixture{"cache_exact_invalidation"};
  fixture.execute("CREATE TABLE a (v TEXT)");
  fixture.execute("CREATE TABLE ab (v TEXT)");
  fixture.execute("CREATE TABLE b (v TEXT)");
  fixture.execute("INSERT INTO a (v) VALUES ('x'), ('y')");
  fixture.execute("INSERT INTO ab (v) VALUES ('x')");
  fixture.execute("INSERT INTO b (v) VALUES ('q'), ('r')");
  CountingDatabase counting{fixture.get()};
  dbexplorer::services::SchemaService service{counting};
  dbexplorer::services::SchemaCache cache{service};

  REQUIRE(cache.row_count("a") == 2);
  REQUIRE(cache.row_count("ab") == 1);
  cache.remember_row_count("a", "bc", 2);
  cache.remember_row_count("ab", "c", 1);
  cache.remember_row_count("b", "x", 0);

  cache.invalidate_rows("a");

  // Only ("a", ...) went: the entries whose names merely start with "a" are a
  // different key and must survive.
  REQUIRE_FALSE(cache.memoised_row_count("a", "bc").has_value());
  REQUIRE(cache.memoised_row_count("ab", "c") == 1);
  REQUIRE(cache.memoised_row_count("b", "x") == 0);
  REQUIRE(cache.filtered_count_entries() == 2);

  // The unfiltered total of "a" is measured again; "ab" is still served from the
  // cache, so a table-specific invalidation does not cost another table a query.
  const std::size_t statements = counting.statement_count();
  REQUIRE(cache.row_count("a") == 2);
  REQUIRE(counting.statement_count() > statements);
  const std::size_t after_a = counting.statement_count();
  REQUIRE(cache.row_count("ab") == 1);
  REQUIRE(counting.statement_count() == after_a);
}

namespace {
// Two tables with no trigger and no foreign key between them: a write to one of
// them cannot change how many rows the other holds.
void seed_unrelated_tables(TempDatabase& fixture) {
  fixture.execute("CREATE TABLE quiet (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("CREATE TABLE other (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO quiet (v) VALUES ('a'), ('b')");
  fixture.execute("INSERT INTO other (v) VALUES ('c')");
}
}  // namespace

TEST_CASE("A write to a table nothing else references drops only its counts",
          "[cache][counts]") {
  TempDatabase fixture{"cache_write_exact"};
  seed_unrelated_tables(fixture);
  dbexplorer::services::SchemaService service{fixture.get()};
  dbexplorer::services::SchemaCache cache{service};

  REQUIRE(cache.row_count("quiet") == 2);
  REQUIRE(cache.row_count("other") == 1);
  cache.remember_row_count("quiet", "a", 1);
  cache.remember_row_count("other", "c", 1);

  cache.invalidate_rows_after_write("quiet");

  REQUIRE_FALSE(cache.memoised_row_count("quiet", "a").has_value());
  REQUIRE(cache.memoised_row_count("other", "c") == 1);
  REQUIRE(cache.row_count("other") == 1);
  REQUIRE(cache.filtered_count_entries() == 1);
}

TEST_CASE("A trigger on the written table drops every remembered count",
          "[cache][counts]") {
  TempDatabase fixture{"cache_write_trigger"};
  seed_unrelated_tables(fixture);
  // The trigger writes to a table that is already cached, so dropping only the
  // written table would leave the other one stale.
  fixture.execute("CREATE TRIGGER quiet_other AFTER INSERT ON quiet BEGIN"
                  " INSERT INTO other (v) VALUES ('from trigger'); END");
  dbexplorer::services::SchemaService service{fixture.get()};
  dbexplorer::services::SchemaCache cache{service};

  REQUIRE(cache.row_count("quiet") == 2);
  REQUIRE(cache.row_count("other") == 1);
  cache.remember_row_count("other", "c", 1);

  cache.invalidate_rows_after_write("quiet");

  // Neither table can be trusted any more, so nothing is remembered.
  REQUIRE(cache.filtered_count_entries() == 0);
  REQUIRE_FALSE(cache.memoised_row_count("other", "c").has_value());
}

TEST_CASE("A foreign key declared after the first write is seen once the structure refreshes",
          "[cache][counts]") {
  TempDatabase fixture{"cache_fk_late"};
  seed_unrelated_tables(fixture);
  dbexplorer::services::SchemaService service{fixture.get()};
  dbexplorer::services::SchemaCache cache{service};

  cache.remember_row_count("quiet", "a", 1);
  cache.remember_row_count("other", "c", 1);

  // Nothing references `quiet` yet, so a write to it drops its own entries only.
  cache.invalidate_rows_after_write("quiet");
  REQUIRE(cache.memoised_row_count("other", "c") == 1);

  // A foreign key can only be declared by DDL, and DDL refreshes the structure.
  // The answer for the next write has to be read again rather than remembered.
  fixture.execute("CREATE TABLE dependent (id INTEGER PRIMARY KEY,"
                  " quiet_id INTEGER REFERENCES quiet (id) ON DELETE CASCADE)");
  cache.invalidate();
  cache.remember_row_count("other", "c", 1);
  cache.invalidate_rows_after_write("quiet");
  REQUIRE(cache.filtered_count_entries() == 0);
}

TEST_CASE("A foreign key pointing at the written table drops every remembered count",
          "[cache][counts]") {
  TempDatabase fixture{"cache_write_cascade"};
  seed_unrelated_tables(fixture);
  fixture.execute("CREATE TABLE dependent (id INTEGER PRIMARY KEY,"
                  " quiet_id INTEGER REFERENCES quiet (id) ON DELETE CASCADE)");
  dbexplorer::services::SchemaService service{fixture.get()};
  dbexplorer::services::SchemaCache cache{service};

  REQUIRE(cache.row_count("quiet") == 2);
  REQUIRE(cache.row_count("dependent") == 0);
  cache.remember_row_count("dependent", "quiet_id", 0);

  cache.invalidate_rows_after_write("quiet");

  REQUIRE(cache.filtered_count_entries() == 0);
  REQUIRE_FALSE(cache.memoised_row_count("dependent", "quiet_id").has_value());

  // Nothing references the referencing table itself.
  REQUIRE(service.is_referenced_by_foreign_key("dependent") == false);
  // The comparison is case insensitive, the way SQLite compares the target a
  // foreign key names.
  REQUIRE(service.is_referenced_by_foreign_key("QUIET") == true);
}
