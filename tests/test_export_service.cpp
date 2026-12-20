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
dbexplorer_test::FileGuard temp_file(const std::string& name) {
  return dbexplorer_test::FileGuard{dbexplorer_test::unique_temp_path(name)};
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
  const auto database_file = temp_file("dbexplorer_export.db");
  database->open(database_file.path());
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
  const auto database_file = temp_file("dbexplorer_export_json.db");
  database->open(database_file.path());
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
  dbexplorer_test::TempDatabase fixture{"export_table"};
  auto& database = fixture.get();
  const auto path = temp_file("dbexplorer_export_table_out.csv");
  std::filesystem::remove(path);
  database.execute("CREATE TABLE big (id INTEGER PRIMARY KEY, name TEXT)");
  database.execute("BEGIN");
  database.execute("WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM c WHERE i < 1200) "
                   "INSERT INTO big (name) SELECT 'row ' || i FROM c");
  database.execute("COMMIT");

  dbexplorer::services::ExportService service{database};
  const auto all = service.table_to_csv("big", path);
  REQUIRE(all.rows == 1200);
  REQUIRE(all.warnings.empty());

  // The first export created the file, so this call has to confirm the overwrite.
  const auto limited =
      service.table_to_csv("big", path, 10,
                           dbexplorer::services::ExportOptions{.overwrite_existing = true});
  REQUIRE(limited.rows == 10);
  REQUIRE(limited.warnings.empty());

  std::filesystem::remove(path);
}

TEST_CASE("CSV import inserts rows in one transaction", "[export]") {
  dbexplorer_test::TempDatabase database{"import_rows"};
  auto& db = database.get();
  db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT, note REAL)");

  const auto csv = temp_file("dbexplorer_import.csv");
  {
    std::ofstream output{csv.path()};
    output << "id,name,note\n1,\"a, b\",1.5\n2,\"say \"\"hi\"\"\",\n3,last,7\n";
  }

  dbexplorer::services::ExportService service{db};
  const auto result = service.csv_to_table("t", csv);
  REQUIRE(result.warnings.empty());
  REQUIRE(result.rows == 3);
  REQUIRE(result.rows_attempted == 3);

  REQUIRE(db.execute("SELECT name FROM t WHERE id = 2").row(0)[0].as_text().value_or("") ==
          "say \"hi\"");
  REQUIRE(db.execute("SELECT note FROM t WHERE id = 1").row(0)[0].as_real().value_or(0.0) == 1.5);
  // An empty CSV field becomes NULL by default.
  REQUIRE(db.execute("SELECT note FROM t WHERE id = 2").row(0)[0].is_null());
  REQUIRE_FALSE(db.in_transaction());

  std::filesystem::remove(csv);
}

TEST_CASE("An unknown CSV column is rejected before anything is written", "[export]") {
  dbexplorer_test::TempDatabase database{"import_unknown"};
  auto& db = database.get();
  db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY)");
  db.execute("INSERT INTO t (id) VALUES (9)");

  const auto csv = temp_file("dbexplorer_import_bad.csv");
  {
    std::ofstream output{csv.path()};
    output << "nope,alsonope\n1,2\n";
  }

  dbexplorer::services::ExportService service{db};
  REQUIRE_THROWS_AS(service.csv_to_table("t", csv), dbexplorer::database::DatabaseError);
  REQUIRE(db.execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(0) == 1);
  REQUIRE_FALSE(db.in_transaction());

  std::filesystem::remove(csv);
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

  const auto source_guard = temp_file("dbexplorer_import_ownership.csv");
  const auto& source = source_guard.path();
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

namespace {
dbexplorer_test::FileGuard write_csv(const std::string& name, const std::string& body) {
  auto path = temp_file(name);
  std::ofstream output{path.path()};
  output << body;
  output.close();
  return path;
}
}  // namespace

TEST_CASE("A reordered header maps every value to its own column", "[import]") {
  dbexplorer_test::TempDatabase database{"import_order"};
  auto& db = database.get();
  db.execute("CREATE TABLE t (a TEXT, b TEXT, c TEXT)");

  const auto csv = write_csv("import_order.csv", "c,b,a\n3,2,1\n");
  (void)dbexplorer::services::ExportService{db}.csv_to_table("t", csv);
  std::filesystem::remove(csv);

  const auto row = db.execute("SELECT a, b, c FROM t").row(0);
  REQUIRE(row[0].as_text().value_or("") == "1");
  REQUIRE(row[1].as_text().value_or("") == "2");
  REQUIRE(row[2].as_text().value_or("") == "3");
}

TEST_CASE("A duplicated header column is rejected", "[import]") {
  dbexplorer_test::TempDatabase database{"import_duplicate_header"};
  auto& db = database.get();
  db.execute("CREATE TABLE t (a TEXT, b TEXT)");

  const auto csv = write_csv("import_duplicate_header.csv", "a,b,a\n1,2,3\n");
  REQUIRE_THROWS_AS(dbexplorer::services::ExportService{db}.csv_to_table("t", csv),
                    dbexplorer::database::DatabaseError);
  std::filesystem::remove(csv);
  REQUIRE(db.execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(0) == 0);
}

TEST_CASE("A multiline quoted field imports as one value", "[import]") {
  dbexplorer_test::TempDatabase database{"import_multiline"};
  auto& db = database.get();
  db.execute("CREATE TABLE t (id INTEGER, note TEXT)");

  const auto csv = write_csv("import_multiline.csv", "id,note\n1,\"line one\nline two\"\n2,x\n");
  const auto result = dbexplorer::services::ExportService{db}.csv_to_table("t", csv);
  std::filesystem::remove(csv);

  REQUIRE(result.warnings.empty());
  REQUIRE(result.rows == 2);
  REQUIRE(db.execute("SELECT note FROM t WHERE id = 1").row(0)[0].as_text().value_or("") ==
          "line one\nline two");
}

TEST_CASE("Text values keep their exact spelling in TEXT columns", "[import][affinity]") {
  dbexplorer_test::TempDatabase database{"import_text"};
  auto& db = database.get();
  db.execute("CREATE TABLE t (id INTEGER, text TEXT, number INTEGER, real REAL)");

  const auto csv = write_csv(
      "import_text.csv",
      "id,text,number,real\n1,007,007,007\n2,1-2,1-2,1-2\n"
      "3,99999999999999999999999,99999999999999999999999,1e400\n");
  const auto result = dbexplorer::services::ExportService{db}.csv_to_table("t", csv);
  std::filesystem::remove(csv);
  REQUIRE(result.warnings.empty());

  // TEXT keeps the source spelling exactly.
  REQUIRE(db.execute("SELECT text FROM t WHERE id = 1").row(0)[0].as_text().value_or("") == "007");
  REQUIRE(db.execute("SELECT text FROM t WHERE id = 2").row(0)[0].as_text().value_or("") == "1-2");
  REQUIRE(db.execute("SELECT text FROM t WHERE id = 3").row(0)[0].as_text().value_or("") ==
          "99999999999999999999999");
  // INTEGER affinity: SQLite stores what fits, and an overflow stays text rather
  // than silently becoming zero.
  REQUIRE(db.execute("SELECT number FROM t WHERE id = 1").row(0)[0].as_integer().value_or(0) == 7);
  REQUIRE(db.execute("SELECT number FROM t WHERE id = 2").row(0)[0].as_text().value_or("") == "1-2");
  // A number too large for INTEGER: SQLite's own affinity rules turn it into a
  // REAL, which is documented backend behaviour and never a silent 0.
  const auto overflow = db.execute("SELECT number FROM t WHERE id = 3").row(0)[0];
  REQUIRE(overflow.type() == dbexplorer::database::SqlType::Real);
  REQUIRE(overflow.as_real().value_or(0.0) > 9.9e22);
  // REAL affinity converts what it can.
  REQUIRE(db.execute("SELECT real FROM t WHERE id = 3").row(0)[0].as_real().has_value());
}

TEST_CASE("Empty fields follow the configured NULL policy", "[import]") {
  dbexplorer_test::TempDatabase database{"import_empty"};
  auto& db = database.get();
  db.execute("CREATE TABLE t (id INTEGER, note TEXT)");

  dbexplorer::services::CsvImportOptions options;
  options.empty_field = dbexplorer::services::CsvImportOptions::EmptyField::AsEmptyText;
  const auto csv = write_csv("import_empty.csv", "id,note\n1,\n");
  (void)dbexplorer::services::ExportService{db}.csv_to_table("t", csv, options);
  std::filesystem::remove(csv);

  const auto note = db.execute("SELECT note FROM t").row(0)[0];
  REQUIRE_FALSE(note.is_null());
  REQUIRE(note.as_text().value_or("x") == "");
}

TEST_CASE("A duplicate row rolls the whole import back", "[import][atomic]") {
  dbexplorer_test::TempDatabase database{"import_atomic"};
  auto& db = database.get();
  db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, note TEXT)");
  db.execute("INSERT INTO t (id, note) VALUES (2, 'existing')");

  // valid, duplicate of the stored row, valid
  const auto csv = write_csv("import_atomic.csv", "id,note\n1,first\n2,clash\n3,third\n");
  const auto result = dbexplorer::services::ExportService{db}.csv_to_table("t", csv);
  std::filesystem::remove(csv);

  REQUIRE_FALSE(result.warnings.empty());
  // Zero rows committed: the two valid rows are not left behind.
  REQUIRE(result.rows == 0);
  REQUIRE(db.execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(0) == 1);
  REQUIRE(db.execute("SELECT note FROM t WHERE id = 2").row(0)[0].as_text().value_or("") ==
          "existing");
  REQUIRE_FALSE(db.in_transaction());
}

TEST_CASE("A ragged record is rejected with its position", "[import]") {
  dbexplorer_test::TempDatabase database{"import_ragged"};
  auto& db = database.get();
  db.execute("CREATE TABLE t (a TEXT, b TEXT)");

  const auto csv = write_csv("import_ragged.csv", "a,b\n1,one\n2\n3,three\n");
  const auto result = dbexplorer::services::ExportService{db}.csv_to_table("t", csv);
  std::filesystem::remove(csv);

  REQUIRE_FALSE(result.warnings.empty());
  // Line 3 of the file holds the two-field record (line 1 is the header).
  REQUIRE(result.warnings.front().find("Record 3") != std::string::npos);
  REQUIRE(result.rows == 0);
  REQUIRE(db.execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(0) == 0);
}

TEST_CASE("A malformed record leaves nothing behind and no lock", "[import][atomic]") {
  dbexplorer_test::TempDatabase database{"import_malformed"};
  auto& db = database.get();
  db.execute("CREATE TABLE t (a TEXT, b TEXT)");

  const auto csv = write_csv("import_malformed.csv", "a,b\n1,ok\n2,\"broken\n");
  const auto result = dbexplorer::services::ExportService{db}.csv_to_table("t", csv);
  std::filesystem::remove(csv);

  REQUIRE_FALSE(result.warnings.empty());
  REQUIRE(result.rows == 0);
  REQUIRE(db.execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(0) == 0);
  // No transaction is left open, so the database is not locked afterwards.
  REQUIRE_FALSE(db.in_transaction());
  REQUIRE_NOTHROW(db.execute("INSERT INTO t (a, b) VALUES ('x', 'y')"));
  db.execute("DELETE FROM t");
}

TEST_CASE("A truncated file is a failure, not a short import", "[import]") {
  dbexplorer_test::TempDatabase database{"import_truncated"};
  auto& db = database.get();
  db.execute("CREATE TABLE t (a TEXT)");

  // The file ends inside a quoted field: the reader must not call it EOF.
  const auto csv = write_csv("import_truncated.csv", "a\n1\n2,\"oops\n");
  const auto result = dbexplorer::services::ExportService{db}.csv_to_table("t", csv);
  std::filesystem::remove(csv);

  REQUIRE_FALSE(result.warnings.empty());
  REQUIRE(result.rows == 0);
  REQUIRE(db.execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(0) == 0);
}

TEST_CASE("An import refuses to run on top of pending grid edits", "[import][atomic]") {
  dbexplorer_test::TempDatabase database{"import_pending"};
  auto& db = database.get();
  db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, note TEXT)");
  db.execute("INSERT INTO t (id, note) VALUES (1, 'stored')");

  dbexplorer::services::SchemaService schema{db};
  dbexplorer::services::DataEditor editor{db, schema};
  editor.update_value("t", dbexplorer::services::RowIdentity{"t", {"id"}, false},
                      {dbexplorer::database::SqlValue{1LL}}, "note",
                      dbexplorer::database::SqlValue{"pending edit"});

  const auto csv = write_csv("import_pending.csv", "id,note\n2,imported\n");
  REQUIRE_THROWS_AS(dbexplorer::services::ExportService{db}.csv_to_table("t", csv),
                    dbexplorer::database::DatabaseError);
  std::filesystem::remove(csv);

  // The pending edit survived and is still pending.
  REQUIRE(editor.has_pending_changes());
  REQUIRE(db.execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(0) == 1);
  editor.discard_pending();
}

namespace {
// A page for the one-row tables used by the export safety tests below.
dbexplorer::services::PageResult simple_page(dbexplorer::database::Database& database,
                                             const std::string& table = "t") {
  dbexplorer::services::PageRequest request;
  request.table = table;
  return dbexplorer::services::TableDataService{database}.fetch_page(request);
}
}  // namespace

// ---------------------------------------------------------------------------
// Phase 9: safe targets, atomic replacement and honest fidelity.
// ---------------------------------------------------------------------------

TEST_CASE("Exporting over the database is refused without touching it", "[export][safety]") {
  dbexplorer_test::TempDatabase fixture{"export_protect"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  database.execute("INSERT INTO t (v) VALUES ('keep')");
  const std::string before = read_file(fixture.path());

  dbexplorer::services::ExportService service{database};
  const auto refused = service.write_csv(simple_page(database), fixture.path());
  REQUIRE_FALSE(refused.warnings.empty());
  REQUIRE(read_file(fixture.path()) == before);

  // Sidecars are protected too, and a symlink to the database is the same file.
  for (const char* suffix : {"-journal", "-wal", "-shm"}) {
    const auto sidecar = service.write_csv(simple_page(database),
                                           std::filesystem::path{fixture.path().string() + suffix});
    REQUIRE_FALSE(sidecar.warnings.empty());
  }

  const auto alias_guard = temp_file("dbexplorer_export_alias.db");
  const auto& alias = alias_guard.path();
  std::filesystem::remove(alias);
  std::filesystem::create_symlink(fixture.path(), alias);
  const auto via_link = service.write_csv(simple_page(database), alias);
  REQUIRE_FALSE(via_link.warnings.empty());
  REQUIRE(read_file(fixture.path()) == before);
  std::filesystem::remove(alias);
}

TEST_CASE("Declining an overwrite leaves the target intact", "[export][safety]") {
  dbexplorer_test::TempDatabase fixture{"export_overwrite"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  database.execute("INSERT INTO t (v) VALUES ('one')");
  const auto path = temp_file("dbexplorer_export_overwrite.csv");
  std::filesystem::remove(path);
  {
    std::ofstream output{path.path()};
    output << "precious\n";
  }

  dbexplorer::services::ExportService service{database};
  const auto refused = service.write_csv(simple_page(database), path);
  REQUIRE_FALSE(refused.warnings.empty());
  REQUIRE(read_file(path) == "precious\n");

  const auto confirmed =
      service.write_csv(simple_page(database), path,
                        dbexplorer::services::ExportOptions{.overwrite_existing = true});
  REQUIRE(confirmed.warnings.empty());
  REQUIRE(read_file(path).find("precious") == std::string::npos);
  std::filesystem::remove(path);
}

TEST_CASE("A failed export never replaces the destination", "[export][safety]") {
  dbexplorer_test::TempDatabase fixture{"export_atomic"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  database.execute("INSERT INTO t (v) VALUES ('one')");
  const auto page = simple_page(database);
  dbexplorer::services::ExportService service{database};

  // A directory that cannot be written to: the temporary file cannot be created,
  // so the existing file must survive and the failure must be reported.
  const auto directory = dbexplorer_test::TempDir{"dbexplorer_export_ro"}.path();
  std::error_code code;
  std::filesystem::remove_all(directory, code);
  std::filesystem::create_directories(directory, code);
  const auto existing = directory / "keep.csv";
  {
    std::ofstream output{existing};
    output << "precious\n";
  }
  std::filesystem::permissions(directory,
                               std::filesystem::perms::owner_read |
                                   std::filesystem::perms::owner_exec,
                               std::filesystem::perm_options::replace);

  const auto result =
      service.write_csv(page, existing,
                        dbexplorer::services::ExportOptions{.overwrite_existing = true});
  REQUIRE_FALSE(result.warnings.empty());
  REQUIRE(result.failed());
  REQUIRE(read_file(existing) == "precious\n");
  // No temporary file was left behind next to the destination.
  for (const auto& entry : std::filesystem::directory_iterator{directory}) {
    REQUIRE(entry.path().filename().string() == "keep.csv");
  }

  std::filesystem::permissions(directory, std::filesystem::perms::owner_all,
                               std::filesystem::perm_options::add);
  std::filesystem::remove_all(directory, code);
}

TEST_CASE("Binary payloads survive a JSON round trip in a documented form",
          "[export][fidelity]") {
  dbexplorer_test::TempDatabase fixture{"export_blob"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE blobs (id INTEGER PRIMARY KEY, data BLOB)");
  database.execute("INSERT INTO blobs (data) VALUES (x'00ff10')");
  const auto page = simple_page(database, "blobs");
  dbexplorer::services::ExportService service{database};

  const auto path = temp_file("dbexplorer_export_blob.json");
  std::filesystem::remove(path);
  const auto written = service.write_json(page, path);
  REQUIRE(written.warnings.empty());

  const auto document = nlohmann::json::parse(read_file(path));
  REQUIRE(document[0]["data"].contains("$dbexplorer_blob_hex"));
  REQUIRE(document[0]["data"]["$dbexplorer_blob_hex"] == "00ff10");
  std::filesystem::remove(path);

  // CSV documents the value as a SQLite literal so a reader can rebuild it.
  const auto csv_path = temp_file("dbexplorer_export_blob.csv");
  std::filesystem::remove(csv_path);
  const auto csv_result = service.write_csv(page, csv_path);
  REQUIRE(csv_result.warnings.empty());
  REQUIRE(read_file(csv_path).find("x'00ff10'") != std::string::npos);
  std::filesystem::remove(csv_path);
}

TEST_CASE("High precision REALs are written at round trip precision", "[export][fidelity]") {
  dbexplorer_test::TempDatabase fixture{"export_real"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE reals (id INTEGER PRIMARY KEY, v REAL)");
  database.execute("INSERT INTO reals (v) VALUES (0.1), (1e300), (3.141592653589793)");
  const auto page = simple_page(database, "reals");
  dbexplorer::services::ExportService service{database};

  const auto csv_path = temp_file("dbexplorer_export_real.csv");
  std::filesystem::remove(csv_path);
  const auto written = service.write_csv(page, csv_path);
  REQUIRE(written.warnings.empty());
  const auto lines = read_file(csv_path);
  REQUIRE(lines.substr(0, lines.find('\n')) == "id,v");
  // Each data row is "id,value"; the value must read back bit for bit.
  const auto rows = [&] {
    std::vector<std::string> out;
    std::size_t at = lines.find('\n') + 1;
    while (at < lines.size()) {
      const auto end = lines.find('\n', at);
      out.push_back(lines.substr(at, (end == std::string::npos ? lines.size() : end) - at));
      if (end == std::string::npos) break;
      at = end + 1;
    }
    return out;
  }();
  // The header was checked above, so these are the three data rows.
  REQUIRE(rows.size() == 3);
  const double expected_values[3] = {0.1, 1e300, 3.141592653589793};
  for (std::size_t i = 0; i < rows.size(); ++i) {
    const auto fields = dbexplorer::services::parse_csv_line(rows[i]);
    REQUIRE(std::stod(fields[1]) == expected_values[i]);
  }
  std::filesystem::remove(csv_path);

  const auto json_path = temp_file("dbexplorer_export_real.json");
  std::filesystem::remove(json_path);
  const auto reals_written = service.write_json(page, json_path);
  REQUIRE(reals_written.warnings.empty());
  const auto reals = nlohmann::json::parse(read_file(json_path));
  REQUIRE(reals[0]["v"].get<double>() == 0.1);
  REQUIRE(reals[1]["v"].get<double>() == 1e300);
  REQUIRE(reals[2]["v"].get<double>() == 3.141592653589793);
  std::filesystem::remove(json_path);
}

TEST_CASE("Duplicate column labels are refused instead of collapsed", "[export][fidelity]") {
  dbexplorer_test::TempDatabase fixture{"export_dup"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE dup (id INTEGER PRIMARY KEY, a TEXT)");
  database.execute("INSERT INTO dup (a) VALUES ('x')");

  // The same label twice: SQLite forbids it in one table, but a query can still
  // produce it, and the exporter must not silently drop one of them.
  dbexplorer::services::PageResult page;
  page.columns = {dbexplorer::database::ColumnMeta{"a", "TEXT"},
                  dbexplorer::database::ColumnMeta{"a", "TEXT"}};
  page.rows = {{dbexplorer::database::SqlValue{std::string{"1"}},
                dbexplorer::database::SqlValue{std::string{"2"}}}};

  dbexplorer::services::ExportService service{database};
  const auto json_path = temp_file("dbexplorer_export_dup.json");
  std::filesystem::remove(json_path);
  const auto result = service.write_json(page, json_path);
  REQUIRE_FALSE(result.warnings.empty());
  REQUIRE_FALSE(std::filesystem::exists(json_path));

  // CSV can keep both columns, so it still works.
  const auto csv_path = temp_file("dbexplorer_export_dup.csv");
  std::filesystem::remove(csv_path);
  const auto csv_result = service.write_csv(page, csv_path);
  REQUIRE(csv_result.warnings.empty());
  REQUIRE(read_file(csv_path) == "a,a\n1,2\n");
  std::filesystem::remove(csv_path);
}

TEST_CASE("An empty table still produces a valid export", "[export][fidelity]") {
  dbexplorer_test::TempDatabase fixture{"export_empty"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE empty_t (id INTEGER PRIMARY KEY, v TEXT)");
  dbexplorer::services::ExportService service{database};

  const auto csv_path = temp_file("dbexplorer_export_empty.csv");
  std::filesystem::remove(csv_path);
  const auto result = service.table_to_csv("empty_t", csv_path);
  REQUIRE(result.warnings.empty());
  REQUIRE(result.rows == 0);
  REQUIRE(read_file(csv_path) == "id,v\n");
  std::filesystem::remove(csv_path);
}

TEST_CASE("Export status helpers agree with the outcome", "[export][fidelity]") {
  dbexplorer_test::TempDatabase fixture{"export_status"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE s (id INTEGER PRIMARY KEY)");
  dbexplorer::services::ExportService service{database};
  dbexplorer::services::PageRequest request;
  request.table = "s";
  const auto page = dbexplorer::services::TableDataService{database}.fetch_page(request);

  const auto good_path = temp_file("dbexplorer_export_status.csv");
  std::filesystem::remove(good_path);
  REQUIRE_FALSE(service.write_csv(page, good_path).failed());
  std::filesystem::remove(good_path);

  // The open database itself is never a valid target.
  const auto refused = service.write_csv(page, fixture.path());
  REQUIRE(refused.failed());
  REQUIRE_FALSE(refused.warnings.empty());
}



TEST_CASE("A whole table export scans once with no count or schema lookup", "[export][cursor]") {
  dbexplorer_test::TempDatabase fixture{"export_cursor"};
  auto& database = fixture.get();
  database.execute("PRAGMA journal_mode=WAL");
  database.execute("CREATE TABLE many (id INTEGER PRIMARY KEY, v TEXT)");
  database.execute("BEGIN");
  database.execute("WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM c WHERE i < 5000) "
                   "INSERT INTO many (v) SELECT 'row ' || i FROM c");
  database.execute("COMMIT");

  dbexplorer_test::CountingDatabase counting{database};
  dbexplorer::services::ExportService service{counting};
  const auto path = temp_file("dbexplorer_export_cursor.csv");
  std::filesystem::remove(path);
  const auto result = service.table_to_csv("many", path, 0);
  REQUIRE(result.warnings.empty());
  REQUIRE(result.rows == 5000);

  // One scan for the whole export: no COUNT(*) and no schema lookup per batch,
  // plus the transaction that gives the export its snapshot.
  REQUIRE(counting.count_matching("SELECT *") == 1);
  REQUIRE(counting.count_matching("COUNT(") == 0);
  REQUIRE(counting.count_matching("sqlite_") == 0);
  REQUIRE(counting.count_matching("BEGIN") == 1);

  std::filesystem::remove(path);
}

TEST_CASE("A read transaction keeps a snapshot while another connection commits",
          "[export][cursor]") {
  // This is the guarantee the export relies on: the scan inside its transaction
  // sees one version of the table even when a second writer commits meanwhile.
  dbexplorer_test::TempDatabase fixture{"export_snapshot"};
  auto& database = fixture.get();
  database.execute("PRAGMA journal_mode=WAL");
  database.execute("CREATE TABLE snap (id INTEGER PRIMARY KEY, v TEXT)");
  database.execute("INSERT INTO snap (v) VALUES ('first'), ('second')");

  auto writer = dbexplorer::database::make_sqlite_database();
  writer->open(fixture.path());

  // Deferred, so the snapshot is taken by the first read below - the same thing
  // an export does. (Database::begin_transaction is BEGIN IMMEDIATE, which would
  // take the write lock and block the other connection.)
  database.execute("BEGIN");
  database.execute("SELECT COUNT(*) FROM snap");
  writer->execute("INSERT INTO snap (v) VALUES ('third')");

  std::size_t seen = 0;
  std::vector<dbexplorer::database::SqlValue> row;
  auto cursor = database.scan("SELECT v FROM snap");
  while (cursor->next(row)) ++seen;
  REQUIRE(seen == 2);
  database.execute("ROLLBACK");

  // After the snapshot ends the new row is visible to everyone.
  REQUIRE(database.execute("SELECT COUNT(*) FROM snap").row(0)[0].as_integer().value_or(0) == 3);
  writer->close();
}

TEST_CASE("A cancelled import commits nothing", "[export][cancel]") {
  dbexplorer_test::TempDatabase fixture{"export_cancel_import"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  const auto path = fixture.path().parent_path() / "cancel_import.csv";
  {
    std::ofstream file{path};
    for (int i = 0; i < 500; ++i) file << "id,name" << "\n" << i << ",name" << i << "\n";
  }

  dbexplorer::services::ExportService service{fixture.get()};
  auto token = dbexplorer::services::make_cancellation_token();
  dbexplorer::services::CsvImportOptions options;
  options.cancellation = token;
  // Cancel partway through: the token is set by a "thread" that only gets to run
  // between records, which is exactly how the loop sees it.
  // Simplest reliable trigger: request cancellation before the loop reaches the
  // end by using a token that is already set.
  token->request();
  const auto result = service.csv_to_table("t", path.string(), options);
  REQUIRE(result.cancelled);
  REQUIRE(result.failed());
  REQUIRE(fixture.get().execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(-1) == 0);
  std::filesystem::remove(path);
}

TEST_CASE("A cancelled export says the file is incomplete", "[export][cancel]") {
  dbexplorer_test::TempDatabase fixture{"export_cancel_export"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  fixture.execute("WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 200)"
                  " INSERT INTO t (name) SELECT 'n' || i FROM c");
  const auto path = fixture.path().parent_path() / "cancel_export.csv";

  dbexplorer::services::ExportService service{fixture.get()};
  auto token = dbexplorer::services::make_cancellation_token();
  dbexplorer::services::ExportOptions options;
  options.cancellation = token;
  options.overwrite_existing = true;
  // The token is checked before the first row, so the export stops immediately.
  token->request();
  const auto result = service.table_to_csv("t", path.string(), 0, options);
  REQUIRE(result.cancelled);
  REQUIRE(result.rows == 0);
  std::filesystem::remove(path);
}
