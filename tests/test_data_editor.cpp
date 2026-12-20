#include <filesystem>
#include <vector>

#include "catch_amalgamated.hpp"
#include "test_fixture.hpp"

#include "dbexplorer/database/database.hpp"
#include "dbexplorer/database/database_error.hpp"
#include "dbexplorer/services/data_editor.hpp"
#include "dbexplorer/services/schema_service.hpp"

namespace {
dbexplorer_test::FileGuard fresh_database(const std::string& name) {
  const auto path = dbexplorer_test::unique_temp_path(name);
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(path);
  database->execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT NOT NULL, score REAL)");
  return dbexplorer_test::FileGuard{path};
}
}  // namespace

TEST_CASE("Inserted rows become visible after commit", "[editor]") {
  const auto path = fresh_database("dbexplorer_editor_commit.db");
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(path);
  dbexplorer::services::SchemaService schema{*database};
  dbexplorer::services::DataEditor editor{*database, schema};

  // Values are aligned with the full column list: a partial list is rejected
  // instead of silently dropping data.
  editor.insert_row("t", {dbexplorer::database::SqlValue{}, dbexplorer::database::SqlValue{"Ada"},
                          dbexplorer::database::SqlValue{}});
  REQUIRE(editor.in_transaction());
  REQUIRE(editor.has_pending_changes());

  editor.commit();
  REQUIRE_FALSE(editor.in_transaction());

  const auto rows = database->execute("SELECT name FROM t");
  REQUIRE(rows.row_count() == 1);
  REQUIRE(rows.row(0)[0].as_text().value_or("") == "Ada");
  std::filesystem::remove(path);
}

TEST_CASE("Rollback discards pending edits", "[editor]") {
  const auto path = fresh_database("dbexplorer_editor_rollback.db");
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(path);
  dbexplorer::services::SchemaService schema{*database};
  dbexplorer::services::DataEditor editor{*database, schema};

  editor.insert_row("t", {dbexplorer::database::SqlValue{}, dbexplorer::database::SqlValue{"ghost"},
                          dbexplorer::database::SqlValue{}});
  editor.rollback();

  REQUIRE(database->execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(-1) == 0);
  REQUIRE_FALSE(editor.in_transaction());
  std::filesystem::remove(path);
}

TEST_CASE("Cell updates target a single row by primary key", "[editor]") {
  const auto path = fresh_database("dbexplorer_editor_update.db");
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(path);
  database->execute("INSERT INTO t (name) VALUES ('a'), ('b')");
  dbexplorer::services::SchemaService schema{*database};
  dbexplorer::services::DataEditor editor{*database, schema};

  const auto identity = editor.row_identity("t");
  REQUIRE(identity.has_value());
  REQUIRE(identity->columns == std::vector<std::string>{"id"});
  editor.update_value("t", *identity, {dbexplorer::database::SqlValue{2LL}}, "name",
                      dbexplorer::database::SqlValue{"changed"});
  editor.commit();

  const auto rows = database->execute("SELECT name FROM t WHERE id = 2");
  REQUIRE(rows.row(0)[0].as_text().value_or("") == "changed");
  REQUIRE(database->execute("SELECT name FROM t WHERE id = 1").row(0)[0].as_text().value_or("") ==
          "a");
  std::filesystem::remove(path);
}

TEST_CASE("Updating a missing row is reported, not ignored", "[editor]") {
  const auto path = fresh_database("dbexplorer_editor_missing.db");
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(path);
  dbexplorer::services::SchemaService schema{*database};
  dbexplorer::services::DataEditor editor{*database, schema};

  const auto identity = editor.row_identity("t");
  REQUIRE(identity.has_value());
  REQUIRE_THROWS_AS(editor.update_value("t", *identity, {dbexplorer::database::SqlValue{99LL}},
                                        "name", dbexplorer::database::SqlValue{"x"}),
                    dbexplorer::database::DatabaseError);
  editor.rollback();
  std::filesystem::remove(path);
}

TEST_CASE("Rows can be deleted by primary key", "[editor]") {
  const auto path = fresh_database("dbexplorer_editor_delete.db");
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(path);
  database->execute("INSERT INTO t (name) VALUES ('a'), ('b')");
  dbexplorer::services::SchemaService schema{*database};
  dbexplorer::services::DataEditor editor{*database, schema};

  const auto identity = editor.row_identity("t");
  REQUIRE(identity.has_value());
  editor.delete_row("t", *identity, {dbexplorer::database::SqlValue{1LL}});
  editor.commit();
  REQUIRE(database->execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(-1) == 1);
  std::filesystem::remove(path);
}
