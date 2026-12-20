#include <filesystem>

#include "catch_amalgamated.hpp"

#include "dbexplorer/database/database.hpp"
#include "dbexplorer/services/schema_service.hpp"

namespace {

// Creates a small database in a temporary file and returns its path.
std::filesystem::path make_test_database(const std::string& name) {
  const auto path = std::filesystem::temp_directory_path() / name;
  std::filesystem::remove(path);
  return path;
}

}  // namespace

TEST_CASE("Schema service lists tables and views", "[schema]") {
  const auto path = make_test_database("dbexplorer_schema.db");
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(path);

  database->execute("CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT NOT NULL, "
                    "age INTEGER, score REAL, note BLOB)");
  database->execute("CREATE INDEX users_name ON users(name)");
  database->execute("CREATE VIEW adult_users AS SELECT * FROM users WHERE age >= 18");

  dbexplorer::services::SchemaService schema{*database};
  const auto tables = schema.list_tables();
  REQUIRE(tables.size() == 2);
  REQUIRE(tables[0].name == "adult_users");
  REQUIRE(tables[1].name == "users");

  const auto indexes = schema.list_indexes();
  REQUIRE(indexes.size() == 1);
  REQUIRE(indexes[0].name == "users_name");

  std::filesystem::remove(path);
}

TEST_CASE("Schema service describes columns and keys", "[schema]") {
  const auto path = make_test_database("dbexplorer_schema_columns.db");
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(path);
  database->execute("CREATE TABLE parent (id INTEGER PRIMARY KEY)");
  database->execute("CREATE TABLE child (id INTEGER PRIMARY KEY, "
                    "parent_id INTEGER REFERENCES parent(id) ON DELETE CASCADE, "
                    "label TEXT NOT NULL DEFAULT 'x')");

  dbexplorer::services::SchemaService schema{*database};
  const auto child = schema.describe_table("child");
  REQUIRE(child.columns.size() == 3);
  REQUIRE(child.columns[0].name == "id");
  REQUIRE(child.columns[0].primary_key);
  REQUIRE(child.columns[1].name == "parent_id");
  REQUIRE(child.foreign_keys.size() == 1);
  REQUIRE(child.foreign_keys[0].referenced_table == "parent");
  REQUIRE(child.foreign_keys[0].on_delete == "CASCADE");
  REQUIRE(child.columns[2].not_null);
  REQUIRE(child.columns[2].default_value == "'x'");
  REQUIRE(child.sql.find("CREATE TABLE child") != std::string::npos);

  std::filesystem::remove(path);
}

TEST_CASE("Row counts reflect inserted data", "[schema]") {
  const auto path = make_test_database("dbexplorer_schema_counts.db");
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(path);
  database->execute("CREATE TABLE t (a INTEGER)");
  for (int i = 0; i < 5; ++i) database->execute("INSERT INTO t VALUES (?1)", {i});

  dbexplorer::services::SchemaService schema{*database};
  REQUIRE(schema.count_rows("t") == 5);

  std::filesystem::remove(path);
}

TEST_CASE("Identifiers are quoted safely", "[schema]") {
  const auto path = make_test_database("dbexplorer_schema_quote.db");
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(path);
  database->execute("CREATE TABLE \"weird\"\"name\" (a INTEGER)");
  database->execute("INSERT INTO \"weird\"\"name\" VALUES (7)");

  dbexplorer::services::SchemaService schema{*database};
  REQUIRE(schema.count_rows("weird\"name") == 1);

  std::filesystem::remove(path);
}

TEST_CASE("Index and trigger details are reported", "[schema]") {
  const auto path = make_test_database("dbexplorer_schema_details.db");
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(path);
  database->execute("CREATE TABLE a (id INTEGER PRIMARY KEY, name TEXT)");
  database->execute("CREATE TABLE b (a_id INTEGER, note TEXT)");
  database->execute("CREATE UNIQUE INDEX idx_a_name ON a(name)");
  database->execute("CREATE TRIGGER touch_b AFTER INSERT ON b BEGIN "
                    "UPDATE a SET name = name; END");

  dbexplorer::services::SchemaService schema{*database};
  const auto indexes = schema.list_index_details("a");
  REQUIRE(indexes.size() == 1);
  REQUIRE(indexes[0].name == "idx_a_name");
  REQUIRE(indexes[0].unique);
  REQUIRE(indexes[0].columns == std::vector<std::string>{"name"});

  const auto triggers = schema.list_triggers_for("b");
  REQUIRE(triggers.size() == 1);
  REQUIRE(triggers[0].name == "touch_b");
  REQUIRE(triggers[0].events.find("INSERT") != std::string::npos);
  REQUIRE(triggers[0].events.find("UPDATE") != std::string::npos);

  std::filesystem::remove(path);
}
