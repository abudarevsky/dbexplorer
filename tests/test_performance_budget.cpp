#include <chrono>
#include <string>

#include <tuple>

#include "catch_amalgamated.hpp"
#include "test_fixture.hpp"

#include "dbexplorer/services/schema_cache.hpp"
#include "dbexplorer/services/table_data_service.hpp"

// Budgets for "a large database stays responsive".
//
// The fixture is fixed and documented here so the numbers mean something: one
// table with 50,000 rows, three columns (INTEGER PRIMARY KEY, TEXT, REAL), text
// values of about twenty characters. The wall-clock budgets are deliberately
// generous - a slow machine should not fail a build - and the deterministic
// assertions (how much work a navigation costs) are what actually protect the
// behaviour. If these budgets are ever changed, the measured numbers in
// docs/phase-11/notes.md have to be re-measured first.
namespace {
constexpr int kRows = 50000;
constexpr long long kPageSize = 100;
// Wall-clock budgets, in milliseconds.
constexpr long long kFirstPageBudgetMs = 2000;
constexpr long long kNavigationBudgetMs = 200;
constexpr long long kDescribeBudgetMs = 20;

struct Fixture {
  dbexplorer_test::TempDatabase database{"perf_budget"};
  dbexplorer_test::CountingDatabase counting{database.get()};
  dbexplorer::services::SchemaService service{counting};
  dbexplorer::services::SchemaCache cache{service};
  dbexplorer::services::TableDataService data{counting, &cache};

  Fixture() {
    database.execute("CREATE TABLE big ("
                     " id INTEGER PRIMARY KEY,"
                     " name TEXT,"
                     " score REAL)");
    database.execute("BEGIN");
    database.execute("WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < " +
                     std::to_string(kRows) + ")"
                     " INSERT INTO big (name, score) SELECT 'row-' || i || '-padding', i * 1.5 FROM c");
    database.execute("COMMIT");
  }
};

long long elapsed_ms(const std::chrono::steady_clock::time_point& start) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now() - start)
      .count();
}
}  // namespace

TEST_CASE("Opening a large table stays inside the budget", "[perf]") {
  Fixture fixture;
  fixture.counting.reset();

  const auto start = std::chrono::steady_clock::now();
  const auto schema = fixture.cache.describe("big");
  const long long describe_ms = elapsed_ms(start);

  dbexplorer::services::PageRequest request;
  request.table = "big";
  request.page_size = kPageSize;
  request.known_total_rows = fixture.cache.row_count("big");

  const auto first_start = std::chrono::steady_clock::now();
  const auto page = fixture.data.fetch_page(request);
  const long long first_ms = elapsed_ms(first_start);

  REQUIRE(schema.columns.size() == 3);
  REQUIRE(page.rows.size() == static_cast<std::size_t>(kPageSize));
  REQUIRE(page.total_rows == kRows);
  REQUIRE(describe_ms < kDescribeBudgetMs);
  REQUIRE(first_ms < kFirstPageBudgetMs);
}

TEST_CASE("Navigating a large table costs one SELECT", "[perf]") {
  Fixture fixture;
  dbexplorer::services::PageRequest request;
  request.table = "big";
  request.page_size = kPageSize;
  request.known_total_rows = fixture.cache.row_count("big");
  // Warm the metadata cache: measuring a cold cache here would measure SQLite's
  // schema lookup, not navigation.
  std::ignore = fixture.cache.describe("big");
  fixture.counting.reset();

  long long worst_ms = 0;
  for (int i = 0; i < 20; ++i) {
    request.page = i;
    const auto start = std::chrono::steady_clock::now();
    const auto page = fixture.data.fetch_page(request);
    worst_ms = std::max(worst_ms, elapsed_ms(start));
    REQUIRE(page.rows.size() == static_cast<std::size_t>(kPageSize));
  }
  // No COUNT(*), no schema lookup, one SELECT per page.
  REQUIRE(fixture.counting.count_matching("COUNT(") == 0);
  REQUIRE(fixture.counting.count_matching("PRAGMA") == 0);
  REQUIRE(fixture.counting.count_matching("SELECT *") == 20);
  REQUIRE(worst_ms < kNavigationBudgetMs);
}
