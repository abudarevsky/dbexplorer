#include <algorithm>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <memory>
#include <thread>
#include <fstream>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "catch_amalgamated.hpp"
#include "test_fixture.hpp"

#include "dbexplorer/database/database.hpp"
#include "dbexplorer/services/data_editor.hpp"
#include "dbexplorer/services/export_service.hpp"
#include "dbexplorer/services/schema_service.hpp"
#include "dbexplorer/services/table_data_service.hpp"
#include "dbexplorer/services/transfer_faults.hpp"

namespace {
dbexplorer_test::FileGuard temp_file(const std::string& name) {
  return dbexplorer_test::FileGuard{dbexplorer_test::unique_temp_path(name)};
}

// True when a temporary output file for `target` is still lying around. Scoped
// to this target: the tests share one temporary directory.
bool temporary_left_for(const std::filesystem::path& target) {
  const auto prefix = target.filename().string() + ".dbexplorer-tmp-";
  std::error_code code;
  for (const auto& entry : std::filesystem::directory_iterator{target.parent_path(), code}) {
    if (code) return false;
    if (entry.path().filename().string().rfind(prefix, 0) == 0) return true;
  }
  return false;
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
  // The database file is removed by its guard; asking for another "unique" path
  // here would have created and deleted a file that was never used.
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
  // The database file is removed by its guard; asking for another "unique" path
  // here would have created and deleted a file that was never used.
}

TEST_CASE("A no-clobber export leaves no temporary file behind", "[export]") {
  dbexplorer_test::TempDatabase fixture{"export_noclobber_debris"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  fixture.execute("INSERT INTO t (name) VALUES ('a')");
  const auto target = fixture.path().parent_path() / (fixture.path().stem().string() + "_debris.csv");

  dbexplorer::services::ExportService service{fixture.get()};
  dbexplorer::services::ExportOptions options;  // overwrite_existing stays false
  options.overwrite_existing = false;
  const auto result = service.table_to_csv("t", target, 0, options);
  REQUIRE(result.warnings.empty());
  REQUIRE(std::filesystem::exists(target));
  // The published file is the only thing left: `link()` would otherwise leave the
  // temporary name in the directory as a second name for the same inode.
  REQUIRE_FALSE(temporary_left_for(target));

  std::error_code code;
  std::filesystem::remove(target, code);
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
  // Derived from the fixture name, not from the shared temporary directory:
  // two test processes running at once used to truncate each other's file.
  const auto path = fixture.path().parent_path() / (fixture.path().stem().string() + ".csv");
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

TEST_CASE("A cancelled export publishes nothing and leaves the old file", "[export][cancel]") {
  dbexplorer_test::TempDatabase fixture{"export_cancel_export"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  fixture.execute("WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 200)"
                  " INSERT INTO t (name) SELECT 'n' || i FROM c");
  const auto path = fixture.path().parent_path() / (fixture.path().stem().string() + ".csv");

  dbexplorer::services::ExportService service{fixture.get()};
  auto token = dbexplorer::services::make_cancellation_token();
  dbexplorer::services::ExportOptions options;
  options.cancellation = token;
  options.overwrite_existing = true;
  // The token is checked before the first row, so the export stops immediately.
  token->request();
  // A file is already there: a cancelled export must not touch it.
  {
    std::ofstream file{path};
    file << "previous content\n";
  }
  const auto result = service.table_to_csv("t", path.string(), 0, options);
  REQUIRE(result.cancelled);
  REQUIRE(result.rows == 0);
  REQUIRE(read_file(path) == "previous content\n");
  REQUIRE_FALSE(temporary_left_for(path));
  std::filesystem::remove(path);
}

TEST_CASE("A cancelled export over no target leaves no file behind", "[export][cancel]") {
  dbexplorer_test::TempDatabase fixture{"export_cancel_export_empty"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  fixture.execute("WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 50)"
                  " INSERT INTO t (name) SELECT 'n' || i FROM c");
  const auto path = fixture.path().parent_path() / (fixture.path().stem().string() + "_missing.csv");

  dbexplorer::services::ExportService service{fixture.get()};
  auto token = dbexplorer::services::make_cancellation_token();
  dbexplorer::services::ExportOptions options;
  options.cancellation = token;
  token->request();
  const auto result = service.table_to_csv("t", path.string(), 0, options);
  REQUIRE(result.cancelled);
  REQUIRE_FALSE(std::filesystem::exists(path));
  REQUIRE_FALSE(temporary_left_for(path));
}

TEST_CASE("A symlinked database protects the sidecars of the real file", "[export][safety]") {
  dbexplorer_test::TempDatabase fixture{"export_symlink_sidecar"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t VALUES (1, 'a')");

  // `alias.db` is a link to the file the fixture owns; SQLite puts the WAL next
  // to the real file, not next to the alias.
  const auto directory = fixture.path().parent_path();
  const auto alias = directory / (fixture.path().filename().string() + ".alias");
  std::filesystem::remove(alias);
  std::filesystem::create_symlink(fixture.path(), alias);

  auto opened = dbexplorer::database::make_sqlite_database();
  opened->open(alias);
  opened->execute("PRAGMA journal_mode = WAL");
  opened->execute("INSERT INTO t VALUES (2, 'b')");

  dbexplorer::services::ExportOptions options;
  for (const auto* name : {"-wal", "-shm", "-journal"}) {
    const auto sidecar = std::string{fixture.path().filename().string()} + name;
    const auto alias_sidecar = fixture.path().filename().string() + ".alias" + name;
    for (const auto& candidate : {directory / sidecar, directory / alias_sidecar}) {
      const auto check =
          dbexplorer::services::check_export_target(candidate, alias, options);
      INFO("target " << candidate.filename().string());
      REQUIRE_FALSE(check.ok);
      REQUIRE(check.reason.find("database") != std::string::npos);
    }
  }
  // And a real export is refused too, without changing a byte of the WAL.
  const auto wal = directory / (fixture.path().filename().string() + "-wal");
  const std::string before = std::filesystem::exists(wal) ? read_file(wal) : std::string{};
  dbexplorer::services::ExportService service{*opened};
  const auto result = service.table_to_csv("t", wal.string(), 0,
                                           dbexplorer::services::ExportOptions{});
  REQUIRE(result.failed());
  REQUIRE(std::filesystem::exists(wal));
  REQUIRE(read_file(wal) == before);
  REQUIRE_FALSE(temporary_left_for(wal));

  opened->close();
  std::filesystem::remove(alias);
}

TEST_CASE("Publication refuses a target that appeared during the export",
          "[export][safety]") {
  // The guards outlive the test: `temp_file(...).path()` would delete each file
  // again at the end of its own statement and then leave the rewritten file behind.
  const auto temporary_guard = temp_file("publish_tmp");
  const auto target_guard = temp_file("publish_target");
  const auto temporary_path = temporary_guard.path();
  const auto target_path = target_guard.path();
  {
    std::ofstream file{temporary_path};
    file << "new";
    std::ofstream other{target_path};
    other << "old";
  }

  dbexplorer::services::PublicationPolicy policy;
  const auto refused = dbexplorer::services::publish_output(temporary_path, target_path, policy);
  REQUIRE_FALSE(refused.published());
  REQUIRE(refused.outcome == dbexplorer::services::PublicationOutcome::Refused);
  REQUIRE(refused.message.find("appeared while the export was running") != std::string::npos);
  REQUIRE(read_file(target_path) == "old");
  REQUIRE(read_file(temporary_path) == "new");  // the caller still owns it

  policy.overwrite_existing = true;
  const auto published =
      dbexplorer::services::publish_output(temporary_path, target_path, policy);
  REQUIRE(published.published());
  REQUIRE(published.outcome == dbexplorer::services::PublicationOutcome::Published);
  REQUIRE_FALSE(published.cleanup_failed());
  REQUIRE(read_file(target_path) == "new");
}

TEST_CASE("Publication refuses a forbidden target even with permission",
          "[export][safety]") {
  const auto temporary_guard = temp_file("publish_forbidden_tmp");
  const auto temporary_path = temporary_guard.path();
  {
    std::ofstream file{temporary_path};
    file << "new";
  }
  const auto database_guard = temp_file("publish_forbidden_db");
  const auto database_path = database_guard.path();
  {
    std::ofstream file{database_path};
    file << "database";
  }

  dbexplorer::services::PublicationPolicy policy;
  policy.overwrite_existing = true;
  policy.forbidden = {database_path};
  const auto refused =
      dbexplorer::services::publish_output(temporary_path, database_path, policy);
  REQUIRE_FALSE(refused.published());
  REQUIRE(refused.outcome == dbexplorer::services::PublicationOutcome::Refused);
  REQUIRE(read_file(database_path) == "database");
}

TEST_CASE("A single empty column round trips without losing rows", "[export][cardinality]") {
  dbexplorer_test::TempDatabase fixture{"csv_cardinality"};
  fixture.execute("CREATE TABLE src (v TEXT)");
  fixture.execute("INSERT INTO src VALUES (NULL), (''), ('x')");
  fixture.execute("CREATE TABLE dst (v TEXT)");

  dbexplorer::services::ExportService service{fixture.get()};
  const auto source = dbexplorer_test::unique_temp_path("cardinality.csv");
  dbexplorer_test::FileGuard guard{source};

  auto page_database = dbexplorer::database::make_sqlite_database();
  page_database->open(fixture.path());
  dbexplorer::services::TableDataService pages{*page_database};
  dbexplorer::services::PageRequest request;
  request.table = "src";
  const auto page = pages.fetch_page(request);
  const auto written = service.write_csv(page, source);
  REQUIRE_FALSE(written.failed());
  REQUIRE(written.rows == 3);
  REQUIRE(read_file(source) == "v\n\"\"\n\"\"\nx\n");

  const auto imported = service.csv_to_table("dst", source);
  REQUIRE_FALSE(imported.failed());
  REQUIRE(imported.rows == 3);
  // NULL and the empty string are both empty fields: the ambiguity stays
  // documented, but no row disappears.
  REQUIRE(fixture.get().execute("SELECT COUNT(*) FROM dst").row(0)[0].as_integer().value_or(-1) ==
          3);
  page_database->close();
}

TEST_CASE("A streamed single-column export keeps every row", "[export][cardinality]") {
  dbexplorer_test::TempDatabase fixture{"csv_cardinality_stream"};
  fixture.execute("CREATE TABLE src (v TEXT)");
  fixture.execute("INSERT INTO src VALUES (NULL), (''), ('x')");
  fixture.execute("CREATE TABLE dst (v TEXT)");

  dbexplorer::services::ExportService service{fixture.get()};
  const auto source = dbexplorer_test::unique_temp_path("cardinality_stream.csv");
  dbexplorer_test::FileGuard guard{source};
  const auto written = service.table_to_csv("src", source);
  REQUIRE_FALSE(written.failed());
  REQUIRE(written.rows == 3);
  REQUIRE(read_file(source) == "v\n\"\"\n\"\"\nx\n");

  const auto imported = service.csv_to_table("dst", source);
  REQUIRE_FALSE(imported.failed());
  REQUIRE(imported.rows == 3);
}

TEST_CASE("Empty fields in a wider record stay unquoted", "[export][cardinality]") {
  dbexplorer_test::TempDatabase fixture{"csv_cardinality_wide"};
  fixture.execute("CREATE TABLE w (a TEXT, b TEXT)");
  fixture.execute("INSERT INTO w VALUES (NULL, 'x')");
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(fixture.path());
  dbexplorer::services::TableDataService pages{*database};
  dbexplorer::services::PageRequest request;
  request.table = "w";
  const auto page = pages.fetch_page(request);

  dbexplorer::services::ExportService service{*database};
  const auto source = dbexplorer_test::unique_temp_path("cardinality_wide.csv");
  dbexplorer_test::FileGuard guard{source};
  REQUIRE_FALSE(service.write_csv(page, source).failed());
  REQUIRE(read_file(source) == "a,b\n,x\n");
  database->close();
}

TEST_CASE("A skipped unknown column keeps the source positions", "[import][mapping]") {
  dbexplorer_test::TempDatabase fixture{"csv_mapping"};
  fixture.execute("CREATE TABLE dst (value TEXT)");

  dbexplorer::services::ExportService service{fixture.get()};
  const auto source = dbexplorer_test::unique_temp_path("mapping.csv");
  dbexplorer_test::FileGuard guard{source};
  {
    std::ofstream file{source};
    file << "unknown,value\nWRONG,RIGHT\nOTHER,LEFT\n";
  }

  dbexplorer::services::CsvImportOptions options;
  options.allow_missing_columns = true;
  const auto result = service.csv_to_table("dst", source, options);
  REQUIRE_FALSE(result.failed());
  REQUIRE(result.rows == 2);
  // The unknown column is skipped, but the second field of every record still
  // belongs to `value`: positions are not shifted left.
  REQUIRE(fixture.get().execute("SELECT value FROM dst ORDER BY rowid").row(0)[0]
              .as_text()
              .value_or("") == "RIGHT");
  REQUIRE(fixture.get().execute("SELECT value FROM dst ORDER BY rowid").row(1)[0]
              .as_text()
              .value_or("") == "LEFT");
}

TEST_CASE("A ragged record is measured against the source header", "[import][mapping]") {
  dbexplorer_test::TempDatabase fixture{"csv_mapping_width"};
  fixture.execute("CREATE TABLE dst (value TEXT)");

  dbexplorer::services::ExportService service{fixture.get()};
  const auto source = dbexplorer_test::unique_temp_path("mapping_width.csv");
  dbexplorer_test::FileGuard guard{source};
  {
    std::ofstream file{source};
    file << "unknown,value\nRIGHT\n";
  }

  dbexplorer::services::CsvImportOptions options;
  options.allow_missing_columns = true;
  const auto result = service.csv_to_table("dst", source, options);
  REQUIRE(result.failed());
  REQUIRE(result.rows == 0);
  REQUIRE(fixture.get().execute("SELECT COUNT(*) FROM dst").row(0)[0].as_integer().value_or(-1) ==
          0);
}

TEST_CASE("Every supplied record counts as attempted, even a rejected one",
          "[import][atomic]") {
  dbexplorer_test::TempDatabase fixture{"csv_attempted"};
  fixture.execute("CREATE TABLE dst (value TEXT NOT NULL UNIQUE)");

  dbexplorer::services::ExportService service{fixture.get()};
  const auto source = dbexplorer_test::unique_temp_path("attempted.csv");
  dbexplorer_test::FileGuard guard{source};
  {
    std::ofstream file{source};
    file << "value\nfirst\nfirst\n";
  }

  const auto result = service.csv_to_table("dst", source);
  REQUIRE(result.failed());
  REQUIRE(result.rows_attempted == 2);  // both records reached the database
  REQUIRE(result.rows == 0);            // and nothing was committed
  REQUIRE(fixture.get().execute("SELECT COUNT(*) FROM dst").row(0)[0].as_integer().value_or(-1) ==
          0);
}

TEST_CASE("An import compiles its INSERT once", "[import][statement]") {
  dbexplorer_test::TempDatabase fixture{"csv_statement_reuse"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE dst (value TEXT)");

  dbexplorer_test::CountingDatabase counting{database};
  dbexplorer::services::ExportService service{counting};
  const auto source = dbexplorer_test::unique_temp_path("statement_reuse.csv");
  dbexplorer_test::FileGuard guard{source};
  {
    std::ofstream file{source};
    file << "value\na\nb\nc\nd\ne\n";
  }

  const auto result = service.csv_to_table("dst", source);
  REQUIRE_FALSE(result.failed());
  REQUIRE(result.rows == 5);
  // Prepared once, rebound five times: no per-record compile.
  REQUIRE(counting.count_matching("INSERT INTO") == 1);
}

TEST_CASE("Infinity is a failed JSON export, not an exception", "[export][json]") {
  dbexplorer_test::TempDatabase fixture{"json_infinity"};
  fixture.execute("CREATE TABLE j (id INTEGER PRIMARY KEY, v REAL)");
  fixture.execute("INSERT INTO j (v) VALUES (1e999), (2.5)");

  auto database = dbexplorer::database::make_sqlite_database();
  database->open(fixture.path());
  dbexplorer::services::TableDataService pages{*database};
  dbexplorer::services::PageRequest request;
  request.table = "j";
  const auto page = pages.fetch_page(request);
  database->close();

  dbexplorer::services::ExportService service{fixture.get()};
  const auto target = dbexplorer_test::unique_temp_path("json_infinity.json");
  dbexplorer_test::FileGuard guard{target};
  const auto result = service.write_json(page, target);
  // A normal failed transfer: the caller sees a warning, not an exception.
  REQUIRE(result.failed());
  REQUIRE_FALSE(result.cancelled);
  REQUIRE(result.warnings.size() == 1);
  REQUIRE(result.warnings.front().find("infinity") != std::string::npos);
  REQUIRE_FALSE(std::filesystem::exists(target));

  // CSV keeps the value, because CSV has no number format to violate.
  const auto csv = dbexplorer_test::unique_temp_path("json_infinity.csv");
  dbexplorer_test::FileGuard csv_guard{csv};
  auto reopened = dbexplorer::database::make_sqlite_database();
  reopened->open(fixture.path());
  dbexplorer::services::TableDataService reopened_pages{*reopened};
  const auto csv_page = reopened_pages.fetch_page(request);
  reopened->close();
  dbexplorer::services::ExportService csv_service{fixture.get()};
  REQUIRE_FALSE(csv_service.write_csv(csv_page, csv).failed());
  REQUIRE(read_file(csv).find("inf") != std::string::npos);
}

TEST_CASE("Text that is not UTF-8 fails the JSON export by name", "[export][json]") {
  dbexplorer_test::TempDatabase fixture{"json_utf8"};
  fixture.execute("CREATE TABLE j (id INTEGER PRIMARY KEY, v TEXT)");
  // A TEXT column can hold arbitrary bytes; this one is not valid UTF-8.
  fixture.get().execute("INSERT INTO j (v) VALUES (?1)",
                        {dbexplorer::database::SqlValue{std::string("ok\xff\xfe", 3)}});

  auto database = dbexplorer::database::make_sqlite_database();
  database->open(fixture.path());
  dbexplorer::services::TableDataService pages{*database};
  dbexplorer::services::PageRequest request;
  request.table = "j";
  const auto page = pages.fetch_page(request);
  database->close();

  dbexplorer::services::ExportService service{fixture.get()};
  const auto target = dbexplorer_test::unique_temp_path("json_utf8.json");
  dbexplorer_test::FileGuard guard{target};
  const auto result = service.write_json(page, target);
  REQUIRE(result.failed());
  REQUIRE(result.warnings.size() == 1);
  REQUIRE(result.warnings.front().find("not valid UTF-8") != std::string::npos);
  REQUIRE(result.warnings.front().find("column 'v'") != std::string::npos);
  REQUIRE_FALSE(std::filesystem::exists(target));
}

TEST_CASE("Well formed UTF-8 still exports as JSON", "[export][json]") {
  dbexplorer_test::TempDatabase fixture{"json_utf8_ok"};
  fixture.execute("CREATE TABLE j (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO j (v) VALUES ('caf\u00e9'), ('\u4e2d\u6587'), (char(0))");
  fixture.execute("UPDATE j SET v = 'e\u0301' WHERE id = 1");

  auto database = dbexplorer::database::make_sqlite_database();
  database->open(fixture.path());
  dbexplorer::services::TableDataService pages{*database};
  dbexplorer::services::PageRequest request;
  request.table = "j";
  const auto page = pages.fetch_page(request);
  database->close();

  dbexplorer::services::ExportService service{fixture.get()};
  const auto target = dbexplorer_test::unique_temp_path("json_utf8_ok.json");
  dbexplorer_test::FileGuard guard{target};
  const auto result = service.write_json(page, target);
  REQUIRE_FALSE(result.failed());
  REQUIRE(result.rows == 3);
  const auto document = nlohmann::json::parse(read_file(target));
  REQUIRE(document.size() == 3);
}

TEST_CASE("An export into a directory that cannot be written fails cleanly",
          "[export][safety]") {
  dbexplorer_test::TempDatabase fixture{"export_readonly_dir"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t VALUES (1, 'a')");

  // A directory the process may list but not write into: the temporary file
  // cannot be created, so nothing is published and no debris is left.
  const auto directory = fixture.path().parent_path() / (fixture.path().stem().string() + "_dir");
  std::filesystem::remove_all(directory);
  std::filesystem::create_directories(directory);
  const auto target = directory / "out.csv";
  const auto mode = std::filesystem::status(directory).permissions();

  dbexplorer::services::ExportService service{fixture.get()};
  auto result = dbexplorer::services::TransferResult{};
  {
    std::filesystem::permissions(
        directory,
        std::filesystem::perms::owner_write | std::filesystem::perms::group_write |
            std::filesystem::perms::others_write,
        std::filesystem::perm_options::remove);
    result = service.table_to_csv("t", target);
    std::filesystem::permissions(directory, mode, std::filesystem::perm_options::replace);
  }
  REQUIRE(result.failed());
  REQUIRE_FALSE(std::filesystem::exists(target));
  REQUIRE_FALSE(temporary_left_for(target));
  std::filesystem::remove_all(directory);
}

TEST_CASE("A mid-operation cancellation publishes nothing", "[export][cancel]") {
  dbexplorer_test::TempDatabase fixture{"export_cancel_midway"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 200000)"
                  " INSERT INTO t (v) SELECT 'row ' || i FROM c");

  dbexplorer::services::ExportService service{fixture.get()};
  const auto path = fixture.path().parent_path() / (fixture.path().stem().string() + ".csv");
  std::filesystem::remove(path);
  auto token = dbexplorer::services::make_cancellation_token();
  dbexplorer::services::ExportOptions options;
  options.cancellation = token;

  // The token is set from another thread while the export is running, so the
  // stop happens mid-operation rather than before the first row.
  std::thread cancelter{[token] {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    token->request();
  }};
  const auto result = service.table_to_csv("t", path.string(), 0, options);
  cancelter.join();

  // Whichever way it went, the guarantee is the same: a cancelled export leaves
  // no file that looks complete, and a completed one holds every row.
  if (result.cancelled) {
    REQUIRE_FALSE(std::filesystem::exists(path));
    REQUIRE_FALSE(temporary_left_for(path));
    REQUIRE(result.rows < 200000);
  } else {
    REQUIRE(result.warnings.empty());
    REQUIRE(result.rows == 200000);
    REQUIRE_FALSE(temporary_left_for(path));
    std::filesystem::remove(path);
  }
}

// ---------------------------------------------------------------------------
// T07: structured refusals and deterministic after-progress cancellation.
// ---------------------------------------------------------------------------

TEST_CASE("Only an ordinary existing destination asks for an overwrite",
          "[export][safety][refusal]") {
  dbexplorer_test::TempDatabase fixture{"export_refusal_kinds"};
  auto& database = fixture.get();
  database.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  database.execute("INSERT INTO t (v) VALUES ('keep')");
  const auto page = simple_page(database);
  dbexplorer::services::ExportService service{database};

  // The open database and its sidecars: refused, and never a question.
  const auto database_refusal = service.write_csv(page, fixture.path());
  REQUIRE(database_refusal.refusal == dbexplorer::services::TargetRefusal::DatabaseFile);
  REQUIRE_FALSE(database_refusal.overwrite_requested);
  REQUIRE_FALSE(database_refusal.cancelled);

  for (const char* suffix : {"-journal", "-wal", "-shm"}) {
    const auto sidecar =
        service.write_csv(page, std::filesystem::path{fixture.path().string() + suffix});
    REQUIRE(sidecar.refusal == dbexplorer::services::TargetRefusal::DatabaseFile);
    REQUIRE_FALSE(sidecar.overwrite_requested);
  }

  // A symlink to the database is the same file, so it is the same refusal.
  const auto alias_guard = temp_file("dbexplorer_export_refusal_alias.db");
  const auto& alias = alias_guard.path();
  std::filesystem::remove(alias);
  std::filesystem::create_symlink(fixture.path(), alias);
  const auto via_link = service.table_to_csv("t", alias);
  REQUIRE(via_link.refusal == dbexplorer::services::TargetRefusal::DatabaseFile);
  REQUIRE_FALSE(via_link.overwrite_requested);
  std::filesystem::remove(alias);

  // A caller-protected path is its own kind, still not a question.
  const auto protected_guard = temp_file("dbexplorer_export_refusal_protected.txt");
  {
    std::ofstream file{protected_guard.path()};
    file << "protected\n";
  }
  dbexplorer::services::ExportOptions protected_options;
  protected_options.protected_paths = {protected_guard.path()};
  const auto protected_refusal = service.write_csv(page, protected_guard.path(),
                                                   protected_options);
  REQUIRE(protected_refusal.refusal == dbexplorer::services::TargetRefusal::ProtectedPath);
  REQUIRE_FALSE(protected_refusal.overwrite_requested);

  // An unwritable directory is refused before anything is created.
  const dbexplorer_test::TempDir directory{"dbexplorer_export_refusal_dir"};
  const auto target = directory.file("out.csv");
  const auto mode = std::filesystem::status(directory.path()).permissions();
  {
    std::filesystem::permissions(
        directory.path(),
        std::filesystem::perms::owner_write | std::filesystem::perms::group_write |
            std::filesystem::perms::others_write,
        std::filesystem::perm_options::remove);
    const auto unwritable = service.table_to_csv("t", target);
    std::filesystem::permissions(directory.path(), mode, std::filesystem::perm_options::replace);
    REQUIRE(unwritable.refusal == dbexplorer::services::TargetRefusal::Unwritable);
    REQUIRE_FALSE(unwritable.overwrite_requested);
    REQUIRE_FALSE(std::filesystem::exists(target));
  }

  // The one refusal that *is* a question: an ordinary file that is already there.
  const auto existing_guard = temp_file("dbexplorer_export_refusal_existing.csv");
  {
    std::ofstream file{existing_guard.path()};
    file << "precious\n";
  }
  const auto exists = service.write_csv(page, existing_guard.path());
  REQUIRE(exists.refusal == dbexplorer::services::TargetRefusal::Exists);
  REQUIRE(exists.overwrite_requested);
  REQUIRE(read_file(existing_guard.path()) == "precious\n");
}

TEST_CASE("An import cancelled after verified progress commits nothing and releases its session",
          "[export][cancel][determinism]") {
  dbexplorer_test::TempDatabase fixture{"import_cancel_progress"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  const auto path = fixture.path().parent_path() / (fixture.path().stem().string() + ".csv");
  {
    // A header followed by 500 records that all insert cleanly, so the only thing
    // that can stop the import is the cancellation this test asks for.
    std::ofstream file{path};
    file << "id,name\n";
    for (int i = 0; i < 500; ++i) file << i << ",name" << i << "\n";
  }

  dbexplorer::services::ExportService service{fixture.get()};
  auto token = dbexplorer::services::make_cancellation_token();
  dbexplorer::services::CsvImportOptions options;
  options.cancellation = token;
  // The cancellation is requested from the progress hook, which runs inside the
  // import loop after a record is already in the transaction: the stop happens at
  // a row the test has seen, with no sleep and no race.
  std::size_t verified = 0;
  options.on_progress = [&](std::size_t attempted) {
    verified = attempted;
    if (attempted >= 25) token->request();
  };

  const auto result = service.csv_to_table("t", path.string(), options);
  REQUIRE(result.cancelled);
  REQUIRE(verified >= 25);
  REQUIRE(result.rows_attempted >= 25);
  REQUIRE(result.rows == 0);  // an import is all-or-nothing
  REQUIRE(fixture.get().execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(-1) ==
          0);
  // The session is released, not merely abandoned: no transaction is left open on
  // the connection and no journal is left beside the database.
  REQUIRE_FALSE(fixture.get().in_transaction());
  std::error_code code;
  REQUIRE_FALSE(std::filesystem::exists(fixture.path().string() + "-journal", code));
  std::filesystem::remove(path);
}

namespace {
// Rows the table holds, read through a connection that is *not* the one the
// import used. The claim under test is about the database file, so asking the
// writer's own connection would only prove the writer's bookkeeping.
long long rows_in_table(const std::filesystem::path& database) {
  auto other = dbexplorer::database::make_sqlite_database();
  other->open(database);
  const long long count = other->execute("SELECT COUNT(*) FROM t").row(0)[0]
                              .as_integer()
                              .value_or(-1);
  other->close();
  return count;
}

// A pass-through connection that lets a test act at the exact moment COMMIT is
// accepted by the backend: the token is requested right after the commit ran.
// That is the one point where a cancellation can no longer roll anything back,
// and contriving it from another thread would be a race rather than a barrier.
class CancelAfterCommitDatabase final : public dbexplorer::database::Database {
 public:
  explicit CancelAfterCommitDatabase(dbexplorer::database::Database& inner) : inner_(inner) {
    set_open(true);
    set_path(inner.path());
  }
  void open(const std::filesystem::path& path, bool read_only = false) override {
    inner_.open(path, read_only);
    set_open(true);
    set_path(inner_.path());
  }
  void close() override { inner_.close(); }
  dbexplorer::database::ResultSet execute(
      const std::string& sql,
      const std::vector<dbexplorer::database::SqlValue>& params) override {
    auto result = inner_.execute(sql, params);
    if (sql == "COMMIT" && cancellation_ != nullptr) cancellation_->request();
    return result;
  }
  [[nodiscard]] std::unique_ptr<dbexplorer::database::PreparedStatement> prepare(
      const std::string& sql) override {
    return inner_.prepare(sql);
  }
  [[nodiscard]] std::unique_ptr<dbexplorer::database::RowCursor> scan(
      const std::string& sql,
      const std::vector<dbexplorer::database::SqlValue>& params = {}) override {
    return inner_.scan(sql, params);
  }
  [[nodiscard]] std::unique_ptr<dbexplorer::database::ScriptScanner> open_script(
      std::string sql) const override {
    return inner_.open_script(std::move(sql));
  }
  [[nodiscard]] bool in_transaction() const noexcept override {
    return inner_.in_transaction();
  }

  void cancel_after(const std::shared_ptr<dbexplorer::services::CancellationToken>& token) {
    cancellation_ = token;
  }

 private:
  dbexplorer::database::Database& inner_;
  std::shared_ptr<dbexplorer::services::CancellationToken> cancellation_;
};
}  // namespace

TEST_CASE("An import cancelled at any point commits nothing",
          "[export][cancel][import][regression]") {
  // Every cancellation point, including the final record: the per-record check
  // runs before a record is read, so a cancellation raised on the last record
  // used to reach end of file unseen and commit the file the user stopped.
  for (const auto& [records, cancel_at] :
       std::vector<std::pair<int, int>>{{1, 1}, {100, 1}, {100, 50}, {100, 100}}) {
    dbexplorer_test::TempDatabase fixture{"import_cancel_point"};
    fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
    const auto path = fixture.path().parent_path() / (fixture.path().stem().string() + ".csv");
    {
      std::ofstream file{path};
      file << "id,name\n";
      for (int i = 0; i < records; ++i) file << i << ",name" << i << "\n";
    }

    auto token = dbexplorer::services::make_cancellation_token();
    dbexplorer::services::ExportService service{fixture.get()};
    dbexplorer::services::CsvImportOptions options;
    options.cancellation = token;
    // Requested from the progress callback, i.e. from inside the import loop
    // after a record is already in the transaction -- no sleep, no race.
    options.on_progress = [&](std::size_t attempted) {
      if (static_cast<int>(attempted) == cancel_at) token->request();
    };

    const auto result = service.csv_to_table("t", path.string(), options);
    INFO("records=" << records << " cancel_at=" << cancel_at);
    REQUIRE(result.cancelled);
    REQUIRE_FALSE(result.cancelled_after_commit);
    REQUIRE(result.rows == 0);
    REQUIRE(static_cast<std::size_t>(cancel_at) == result.rows_attempted);
    REQUIRE_FALSE(result.warnings.empty());
    REQUIRE(result.warnings.front().find("nothing was committed") != std::string::npos);
    // Verified from a separate connection: not one row of the file is stored.
    REQUIRE(rows_in_table(fixture.path()) == 0);
    REQUIRE_FALSE(fixture.get().in_transaction());
    std::filesystem::remove(path);
  }
}

TEST_CASE("A cancellation after the commit is reported as committed rows",
          "[export][cancel][import][regression]") {
  dbexplorer_test::TempDatabase fixture{"import_cancel_after_commit"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  const auto path = fixture.path().parent_path() / (fixture.path().stem().string() + ".csv");
  {
    std::ofstream file{path};
    file << "id,name\n";
    for (int i = 0; i < 3; ++i) file << i << ",name" << i << "\n";
  }

  auto token = dbexplorer::services::make_cancellation_token();
  CancelAfterCommitDatabase connection{fixture.get()};
  connection.cancel_after(token);
  dbexplorer::services::ExportService service{connection};
  dbexplorer::services::CsvImportOptions options;
  options.cancellation = token;

  const auto result = service.csv_to_table("t", path.string(), options);
  // The commit already happened when the cancellation landed: the rows are in the
  // database, and the result must say so instead of claiming nothing was
  // committed. `cancelled` keeps its meaning -- a stopped, uncommitted import.
  REQUIRE_FALSE(result.cancelled);
  REQUIRE(result.cancelled_after_commit);
  REQUIRE(result.rows == 3);
  REQUIRE_FALSE(result.warnings.empty());
  REQUIRE(result.warnings.front().find("committed") != std::string::npos);
  REQUIRE(rows_in_table(fixture.path()) == 3);
  REQUIRE_FALSE(fixture.get().in_transaction());
  std::filesystem::remove(path);
}

TEST_CASE("An export cancelled after verified progress publishes nothing",
          "[export][cancel][determinism]") {
  dbexplorer_test::TempDatabase fixture{"export_cancel_progress"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 5000)"
                  " INSERT INTO t (v) SELECT 'row ' || i FROM c");
  const auto path = fixture.path().parent_path() / (fixture.path().stem().string() + ".csv");
  {
    std::ofstream file{path};
    file << "previous content\n";
  }

  dbexplorer::services::ExportService service{fixture.get()};
  auto token = dbexplorer::services::make_cancellation_token();
  dbexplorer::services::ExportOptions options;
  options.cancellation = token;
  options.overwrite_existing = true;
  std::size_t verified = 0;
  options.on_progress = [&](std::size_t written) {
    verified = written;
    if (written >= 100) token->request();
  };

  const auto result = service.table_to_csv("t", path, 0, options);
  REQUIRE(result.cancelled);
  // Progress was verified before the stop, so this is the after-progress path
  // rather than a cancellation that never started.
  REQUIRE(verified >= 100);
  REQUIRE(result.rows >= 100);
  REQUIRE_FALSE(result.published);
  REQUIRE_FALSE(result.cleanup_failed);
  // The old target is exactly what it was, and nothing half-written is left.
  REQUIRE(read_file(path) == "previous content\n");
  REQUIRE_FALSE(temporary_left_for(path));
  REQUIRE_FALSE(fixture.get().in_transaction());
  std::filesystem::remove(path);
}

// ---------------------------------------------------------------------------
// T18-R1 export side: a cancelled export must not publish a file.
//
// The audit reproduced a page CSV export that wrote its target while the status
// said "nothing was published": `write_csv` and `write_json` never looked at
// `options.cancellation`, and the publication step was reached regardless. These
// tests pin the guarantee on every export path and at every point where a
// cancellation can arrive, asserted on the filesystem rather than on the message.
// ---------------------------------------------------------------------------
namespace {
// A page of `rows` single-column rows, fetched the way the viewer fetches one.
dbexplorer::services::PageResult page_with_rows(dbexplorer::database::Database& database,
                                                int rows) {
  database.execute("CREATE TABLE IF NOT EXISTS page_rows (id INTEGER PRIMARY KEY, v TEXT)");
  database.execute("DELETE FROM page_rows");
  database.execute("WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < " +
                   std::to_string(rows) +
                   ") INSERT INTO page_rows (v) SELECT 'row-' || i FROM c");
  dbexplorer::services::TableDataService service{database};
  dbexplorer::services::PageRequest request;
  request.table = "page_rows";
  request.page_size = rows;
  return service.fetch_page(request);
}

// The destination a cancellation must leave exactly as it was.
void seed_destination(const std::filesystem::path& target) {
  std::ofstream file{target};
  file << "previous content\n";
}
}  // namespace

TEST_CASE("A page export refuses to publish when cancellation is already requested",
          "[export][cancel][regression]") {
  dbexplorer_test::TempDatabase fixture{"export_page_cancel_before"};
  const auto page = page_with_rows(fixture.get(), 3);
  dbexplorer::services::ExportService service{fixture.get()};
  auto token = dbexplorer::services::make_cancellation_token();
  token->request();
  dbexplorer::services::ExportOptions options;
  options.cancellation = token;
  options.overwrite_existing = true;

  for (const bool json : {false, true}) {
    const auto target = fixture.path().parent_path() /
                        (fixture.path().stem().string() + (json ? "_before.json" : "_before.csv"));
    seed_destination(target);
    INFO("json=" << json);
    const auto result = json ? service.write_json(page, target, options)
                             : service.write_csv(page, target, options);
    REQUIRE(result.cancelled);
    REQUIRE_FALSE(result.published);
    REQUIRE(result.rows == 0);
    // The existing destination keeps its bytes, and nothing was left behind.
    REQUIRE(read_file(target) == "previous content\n");
    REQUIRE_FALSE(temporary_left_for(target));
    std::filesystem::remove(target);
  }
}

TEST_CASE("A page export cancelled mid-way publishes nothing",
          "[export][cancel][regression]") {
  dbexplorer_test::TempDatabase fixture{"export_page_cancel_midway"};
  const auto page = page_with_rows(fixture.get(), 5);
  dbexplorer::services::ExportService service{fixture.get()};

  for (const bool json : {false, true}) {
    // A fresh token per format: a token stays set, and reusing one would make the
    // second export a "cancellation before the first row" case instead.
    auto token = dbexplorer::services::make_cancellation_token();
    dbexplorer::services::ExportOptions options;
    options.cancellation = token;
    options.overwrite_existing = true;
    // Cancelled from the progress hook at a known row, not at a timing guess.
    options.on_progress = [token](std::size_t written) {
      if (written >= 2) token->request();
    };
    const auto target = fixture.path().parent_path() /
                        (fixture.path().stem().string() + (json ? "_mid.json" : "_mid.csv"));
    seed_destination(target);
    INFO("json=" << json);
    const auto result = json ? service.write_json(page, target, options)
                             : service.write_csv(page, target, options);
    REQUIRE(result.cancelled);
    REQUIRE_FALSE(result.published);
    // Stopped at the row the hook named, so exactly two rows had been written.
    REQUIRE(result.rows == 2);
    REQUIRE_FALSE(result.cleanup_failed);
    REQUIRE(read_file(target) == "previous content\n");
    REQUIRE_FALSE(temporary_left_for(target));
    std::filesystem::remove(target);
  }
}

TEST_CASE("A page export cancelled on its last row publishes nothing",
          "[export][cancel][regression]") {
  // The progress callback of the last row is the point where the loop can no
  // longer see the cancellation: the rows are all built and the only remaining
  // step is publication. The check at the last reversible point is what stops it.
  for (const int rows : {1, 4}) {
    dbexplorer_test::TempDatabase fixture{"export_page_cancel_last"};
    const auto page = page_with_rows(fixture.get(), rows);
    dbexplorer::services::ExportService service{fixture.get()};
    auto token = dbexplorer::services::make_cancellation_token();
    dbexplorer::services::ExportOptions options;
    options.cancellation = token;
    options.overwrite_existing = true;
    options.on_progress = [token](std::size_t written) {
      if (written >= 1) token->request();
    };
    INFO("rows=" << rows);
    for (const bool json : {false, true}) {
      const auto target = fixture.path().parent_path() /
                          (fixture.path().stem().string() +
                           (json ? "_last.json" : "_last.csv"));
      seed_destination(target);
      INFO("json=" << json);
      const auto result = json ? service.write_json(page, target, options)
                               : service.write_csv(page, target, options);
      REQUIRE(result.cancelled);
      REQUIRE_FALSE(result.published);
      REQUIRE(read_file(target) == "previous content\n");
      REQUIRE_FALSE(temporary_left_for(target));
      std::filesystem::remove(target);
    }
  }
}

TEST_CASE("A streamed export cancelled on its last row publishes nothing",
          "[export][cancel][regression]") {
  // max_rows equal to the table size makes the final row the last thing the loop
  // does; a cancellation raised there used to reach publication unchecked.
  for (const int total : {1, 2}) {
    dbexplorer_test::TempDatabase fixture{"export_stream_cancel_last"};
    fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
    fixture.execute("WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < " +
                    std::to_string(total) +
                    ") INSERT INTO t (v) SELECT 'row-' || i FROM c");
    const auto target = fixture.path().parent_path() /
                        (fixture.path().stem().string() + "_last.csv");
    seed_destination(target);

    dbexplorer::services::ExportService service{fixture.get()};
    auto token = dbexplorer::services::make_cancellation_token();
    dbexplorer::services::ExportOptions options;
    options.cancellation = token;
    options.overwrite_existing = true;
    options.on_progress = [token](std::size_t) { token->request(); };
    INFO("rows=" << total);
    const auto result = service.table_to_csv("t", target, total, options);
    REQUIRE(result.cancelled);
    REQUIRE_FALSE(result.published);
    // The hook fires after the first row, so the stop happens there or later;
    // either way the last row is never published.
    REQUIRE(result.rows >= 1);
    REQUIRE(result.rows <= static_cast<std::size_t>(total));
    REQUIRE_FALSE(result.cleanup_failed);
    REQUIRE_FALSE(fixture.get().in_transaction());
    REQUIRE(read_file(target) == "previous content\n");
    REQUIRE_FALSE(temporary_left_for(target));
    std::filesystem::remove(target);
  }
}

TEST_CASE("A cancellation after publication is reported as the published file",
          "[export][cancel][regression]") {
  // The publication step is irreversible: once the temporary has become the
  // target there is nothing to un-publish. The Cleanup seam fires inside
  // publication, after the file is already visible, which is exactly the point
  // where a late cancellation has to be reported as what happened.
  dbexplorer_test::TempDatabase fixture{"export_cancel_after_publish"};
  const auto page = page_with_rows(fixture.get(), 3);
  dbexplorer::services::ExportService service{fixture.get()};
  auto token = dbexplorer::services::make_cancellation_token();
  std::filesystem::path retained;
  dbexplorer::services::TransferFaultSeams seams{[&token, &retained](
                                                    dbexplorer::services::TransferFault point,
                                                    const std::string& path, int& error) {
    if (point == dbexplorer::services::TransferFault::Cleanup) {
      // The request lands after the file is published and can no longer be
      // honoured; the removal is refused so both facts are observable.
      token->request();
      retained = path;
      error = EACCES;
      return true;
    }
    return false;
  }};
  dbexplorer::services::ExportOptions options;
  options.cancellation = token;
  options.overwrite_existing = false;
  options.faults = &seams;

  const auto target = fixture.path().parent_path() /
                      (fixture.path().stem().string() + "_published.csv");
  REQUIRE_FALSE(std::filesystem::exists(target));
  const auto result = service.write_csv(page, target, options);

  // The file is there and holds every row, and the result says so.
  REQUIRE(result.published);
  REQUIRE_FALSE(result.cancelled);
  REQUIRE(result.cancelled_after_publish);
  REQUIRE(result.rows == 3);
  REQUIRE(read_file(target).find("id,v\n") == 0);
  REQUIRE(read_file(target).find("row-3") != std::string::npos);
  REQUIRE(result.cleanup_failed);
  REQUIRE(result.retained_temporary == retained);
  const std::string outcome = dbexplorer::services::describe_transfer_outcome(result);
  REQUIRE(outcome.find("Cancelled after the file was published") == 0);
  REQUIRE(outcome.find(target.string()) != std::string::npos);
  REQUIRE(outcome.find("3 row(s)") != std::string::npos);
  REQUIRE(outcome.find("nothing was published") == std::string::npos);

  std::error_code code;
  std::filesystem::remove(retained, code);
  std::filesystem::remove(target, code);
}

TEST_CASE("An uncancelled page export still publishes every row",
          "[export][cancel][regression][control]") {
  // The control for the tests above: with the seams and hooks installed but no
  // cancellation requested, the same paths publish as before.
  dbexplorer_test::TempDatabase fixture{"export_page_cancel_control"};
  const auto page = page_with_rows(fixture.get(), 4);
  dbexplorer::services::ExportService service{fixture.get()};
  auto token = dbexplorer::services::make_cancellation_token();
  dbexplorer::services::ExportOptions options;
  options.cancellation = token;
  std::size_t seen = 0;
  options.on_progress = [&seen](std::size_t written) { seen = written; };

  const auto csv_target = fixture.path().parent_path() /
                          (fixture.path().stem().string() + "_control.csv");
  const auto csv = service.write_csv(page, csv_target, options);
  REQUIRE(csv.warnings.empty());
  REQUIRE(csv.published);
  REQUIRE_FALSE(csv.cancelled);
  REQUIRE_FALSE(csv.cancelled_after_publish);
  REQUIRE(seen == 4);
  REQUIRE_FALSE(temporary_left_for(csv_target));

  const auto json_target = fixture.path().parent_path() /
                           (fixture.path().stem().string() + "_control.json");
  const auto json = service.write_json(page, json_target, options);
  REQUIRE(json.warnings.empty());
  REQUIRE(json.published);
  REQUIRE_FALSE(json.cancelled);
  REQUIRE_FALSE(json.cancelled_after_publish);
  REQUIRE_FALSE(temporary_left_for(json_target));

  const auto stream_target = fixture.path().parent_path() /
                             (fixture.path().stem().string() + "_control_stream.csv");
  const auto streamed = service.table_to_csv("page_rows", stream_target, 0, options);
  REQUIRE(streamed.warnings.empty());
  REQUIRE(streamed.published);
  REQUIRE_FALSE(streamed.cancelled);
  REQUIRE_FALSE(streamed.cancelled_after_publish);
  REQUIRE_FALSE(temporary_left_for(stream_target));

  std::error_code code;
  std::filesystem::remove(csv_target, code);
  std::filesystem::remove(json_target, code);
  std::filesystem::remove(stream_target, code);
}
