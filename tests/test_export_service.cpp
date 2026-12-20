#include <filesystem>
#include <fstream>

#include <nlohmann/json.hpp>

#include "catch_amalgamated.hpp"
#include "test_fixture.hpp"

#include "dbexplorer/database/database.hpp"
#include "dbexplorer/services/data_editor.hpp"
#include "dbexplorer/services/export_service.hpp"
#include "dbexplorer/services/schema_service.hpp"
#include "dbexplorer/services/table_data_service.hpp"

namespace {
std::filesystem::path temp_file(const std::string& name) {
  return std::filesystem::temp_directory_path() / name;
}

std::string read_file(const std::filesystem::path& path) {
  std::ifstream input{path};
  return std::string{std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{}};
}

dbexplorer::services::PageResult sample_page(dbexplorer::database::Database& database) {
  database.execute("CREATE TABLE IF NOT EXISTS exp (id INTEGER PRIMARY KEY, name TEXT, note REAL)");
  database.execute("DELETE FROM exp");
  database.execute("INSERT INTO exp (name, note) VALUES ('a, b', 1.5), ('say \"hi\"', NULL)");
  dbexplorer::services::TableDataService service{database};
  dbexplorer::services::PageRequest request;
  request.table = "exp";
  return service.fetch_page(request);
}
}  // namespace

TEST_CASE("CSV fields are quoted when needed", "[export]") {
  REQUIRE(dbexplorer::services::parse_csv_line("a,b,c").size() == 3);
  REQUIRE(dbexplorer::services::parse_csv_line("\"a,b\",c")[0] == "a,b");
  REQUIRE(dbexplorer::services::parse_csv_line("\"say \"\"hi\"\"\",x")[0] == "say \"hi\"");
}

TEST_CASE("CSV export writes a header and quoted values", "[export]") {
  const auto path = temp_file("dbexplorer_export.csv");
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(temp_file("dbexplorer_export.db"));
  const auto page = sample_page(*database);

  dbexplorer::services::ExportService service{*database};
  const auto result = service.write_csv(page, path);
  REQUIRE(result.warnings.empty());
  REQUIRE(result.rows == 2);

  const std::string content = read_file(path);
  REQUIRE(content.find("id,name,note\n") == 0);
  REQUIRE(content.find("\"a, b\",1.5") != std::string::npos);
  REQUIRE(content.find("\"say \"\"hi\"\"\"") != std::string::npos);

  std::filesystem::remove(path);
  std::filesystem::remove(temp_file("dbexplorer_export.db"));
}

TEST_CASE("JSON export produces null for NULL values", "[export]") {
  const auto path = temp_file("dbexplorer_export.json");
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(temp_file("dbexplorer_export_json.db"));
  const auto page = sample_page(*database);

  dbexplorer::services::ExportService service{*database};
  const auto result = service.write_json(page, path);
  REQUIRE(result.warnings.empty());

  const auto document = nlohmann::json::parse(read_file(path));
  REQUIRE(document.is_array());
  REQUIRE(document.size() == 2);
  REQUIRE(document[0]["name"] == "a, b");
  REQUIRE(document[1]["note"].is_null());

  std::filesystem::remove(path);
  std::filesystem::remove(temp_file("dbexplorer_export_json.db"));
}

TEST_CASE("Whole tables are streamed to CSV", "[export]") {
  const auto path = temp_file("dbexplorer_export_table.csv");
  auto database = dbexplorer::database::make_sqlite_database();
  const auto db_path = temp_file("dbexplorer_export_table.db");
  database->open(db_path);
  database->execute("CREATE TABLE big (id INTEGER PRIMARY KEY, name TEXT)");
  database->execute("BEGIN");
  database->execute("WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM c WHERE i < 1200) "
                   "INSERT INTO big (name) SELECT 'row ' || i FROM c");
  database->execute("COMMIT");

  dbexplorer::services::ExportService service{*database};
  const auto all = service.table_to_csv("big", path);
  REQUIRE(all.rows == 1200);

  const auto limited = service.table_to_csv("big", path, 10);
  REQUIRE(limited.rows == 10);

  std::filesystem::remove(path);
  std::filesystem::remove(db_path);
}

TEST_CASE("CSV import inserts rows in one transaction", "[export]") {
  const auto csv = temp_file("dbexplorer_import.csv");
  {
    std::ofstream output{csv};
    output << "id,name,note\n1,\"a, b\",1.5\n2,say \"hi\",\n3,last,7\n";
  }
  auto database = dbexplorer::database::make_sqlite_database();
  const auto db_path = temp_file("dbexplorer_import.db");
  database->open(db_path);
  database->execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT, note REAL)");

  dbexplorer::services::ExportService service{*database};
  const auto result = service.csv_to_table("t", csv);
  REQUIRE(result.warnings.empty());
  REQUIRE(result.rows == 3);

  const auto rows = database->execute("SELECT name FROM t WHERE id = 2");
  REQUIRE(rows.row(0)[0].as_text().value_or("") == "say \"hi\"");
  REQUIRE(database->execute("SELECT note FROM t WHERE id = 1").row(0)[0].as_real().value_or(0.0) ==
          1.5);
  // An empty CSV field becomes NULL.
  REQUIRE(database->execute("SELECT note FROM t WHERE id = 2").row(0)[0].is_null());

  std::filesystem::remove(csv);
  std::filesystem::remove(db_path);
}

TEST_CASE("Unknown CSV columns are reported as warnings", "[export]") {
  const auto csv = temp_file("dbexplorer_import_bad.csv");
  {
    std::ofstream output{csv};
    output << "nope,alsonope\n1,2\n";
  }
  auto database = dbexplorer::database::make_sqlite_database();
  const auto db_path = temp_file("dbexplorer_import_bad.db");
  database->open(db_path);
  database->execute("CREATE TABLE t (id INTEGER PRIMARY KEY)");

  dbexplorer::services::ExportService service{*database};
  const auto result = service.csv_to_table("t", csv);
  // Two unknown columns plus the summary that nothing could be mapped.
  REQUIRE(result.warnings.size() == 3);
  REQUIRE(result.rows == 0);

  std::filesystem::remove(csv);
  std::filesystem::remove(db_path);
}

TEST_CASE("CSV import refuses to join an open grid edit transaction", "[export][import]") {
  dbexplorer_test::TempDatabase database{"import_ownership"};
  auto& db = database.get();
  db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  db.execute("INSERT INTO t (id, name) VALUES (1, 'keep')");

  dbexplorer::services::SchemaService schema{db};
  dbexplorer::services::DataEditor editor{db, schema};
  editor.insert_row("t", {dbexplorer::database::SqlValue{2LL},
                          dbexplorer::database::SqlValue{"pending"}});

  const auto source = std::filesystem::temp_directory_path() / "dbexplorer_import_ownership.csv";
  {
    std::ofstream output(source);
    output << "id,name\n3,imported\n";
  }
  dbexplorer::services::ExportService exporter{db};
  REQUIRE_THROWS_AS(exporter.csv_to_table("t", source),
                    dbexplorer::database::DatabaseError);
  std::filesystem::remove(source);
  // The pending grid edit is untouched and still pending.
  REQUIRE(editor.has_pending_changes());
  REQUIRE(db.execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(-1) == 2);
  editor.discard_pending();
}
