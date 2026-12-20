// Regression coverage for R01: row identity must address exactly one row.
//
// The original implementation used only the first primary key column and even
// accepted an unkeyed first INTEGER column, so updates and deletes could touch
// several rows at once.
#include "catch_amalgamated.hpp"
#include "test_fixture.hpp"

#include "dbexplorer/database/database_error.hpp"
#include "dbexplorer/services/data_editor.hpp"
#include "dbexplorer/services/schema_service.hpp"

using namespace dbexplorer;
using namespace dbexplorer_test;

namespace {

std::vector<std::string> names(const database::ResultSet& rows, std::size_t column = 0) {
  std::vector<std::string> out;
  for (const auto& row : rows.rows()) out.push_back(row[column].to_display_string());
  return out;
}

long long count_of(database::Database& db, const std::string& sql) {
  return db.execute(sql).row(0)[0].as_integer().value_or(-1);
}

}  // namespace

TEST_CASE("Composite primary keys keep every component", "[identity]") {
  TempDatabase database{"identity_composite"};
  auto& db = database.get();
  db.execute("CREATE TABLE k (a INTEGER NOT NULL, b INTEGER NOT NULL, value TEXT,"
             "PRIMARY KEY (a, b))");
  db.execute("INSERT INTO k (a, b, value) VALUES (1, 1, 'first'), (1, 2, 'second')");

  services::SchemaService schema{db};
  services::DataEditor editor{db, schema};
  const auto identity = editor.row_identity("k");
  REQUIRE(identity.has_value());
  REQUIRE(identity->columns == std::vector<std::string>{"a", "b"});

  const auto page = db.execute("SELECT a, b, value FROM k ORDER BY b");
  const auto keys = editor.identity_values_for_row(*identity, {"a", "b", "value"}, page.row(0));
  REQUIRE(keys.has_value());
  editor.update_value("k", *identity, *keys, "value", database::SqlValue{"changed"});
  editor.commit();

  REQUIRE(names(db.execute("SELECT value FROM k ORDER BY b")) ==
          std::vector<std::string>{"changed", "second"});
}

TEST_CASE("Deleting with a composite key touches one row only", "[identity]") {
  TempDatabase database{"identity_delete"};
  auto& db = database.get();
  db.execute("CREATE TABLE k (a INTEGER NOT NULL, b INTEGER NOT NULL, value TEXT,"
             "PRIMARY KEY (a, b))");
  db.execute("INSERT INTO k (a, b, value) VALUES (1, 1, 'first'), (1, 2, 'second')");

  services::SchemaService schema{db};
  services::DataEditor editor{db, schema};
  const auto identity = editor.row_identity("k");
  REQUIRE(identity.has_value());
  editor.delete_row("k", *identity, {database::SqlValue{1LL}, database::SqlValue{1LL}});
  editor.commit();

  REQUIRE(count_of(db, "SELECT COUNT(*) FROM k") == 1);
  REQUIRE(names(db.execute("SELECT value FROM k")) == std::vector<std::string>{"second"});
}

TEST_CASE("An unkeyed table with duplicate INTEGER ids has no identity", "[identity]") {
  TempDatabase database{"identity_unkeyed"};
  auto& db = database.get();
  // No primary key at all: column 0 must not be guessed as an identity.
  db.execute("CREATE TABLE no_pk (id INTEGER, value TEXT)");
  db.execute("INSERT INTO no_pk (id, value) VALUES (1, 'a'), (1, 'b')");

  services::SchemaService schema{db};
  services::DataEditor editor{db, schema};
  REQUIRE_FALSE(editor.row_identity("no_pk").has_value());
  REQUIRE_THROWS_AS(editor.update_value(
                        "no_pk", services::RowIdentity{"no_pk", {"id"}, false},
                        {database::SqlValue{1LL}}, "value", database::SqlValue{"x"}),
                    database::DatabaseError);
  REQUIRE_THROWS_AS(editor.delete_row(
                        "no_pk", services::RowIdentity{"no_pk", {"id"}, false},
                        {database::SqlValue{1LL}}),
                    database::DatabaseError);
  // Nothing was changed and nothing was lost.
  REQUIRE(count_of(db, "SELECT COUNT(*) FROM no_pk") == 2);
  REQUIRE(names(db.execute("SELECT value FROM no_pk ORDER BY rowid")) ==
          std::vector<std::string>{"a", "b"});
}

TEST_CASE("A partial identity is refused and keeps earlier edits", "[identity]") {
  TempDatabase database{"identity_partial"};
  auto& db = database.get();
  db.execute("CREATE TABLE k (a INTEGER NOT NULL, b INTEGER NOT NULL, value TEXT,"
             "PRIMARY KEY (a, b))");
  db.execute("INSERT INTO k (a, b, value) VALUES (1, 1, 'first'), (1, 2, 'second')");

  services::SchemaService schema{db};
  services::DataEditor editor{db, schema};
  const auto identity = editor.row_identity("k");
  REQUIRE(identity.has_value());

  // An earlier pending edit must survive a failed one.
  editor.insert_row("k", {database::SqlValue{2LL}, database::SqlValue{1LL},
                          database::SqlValue{"pending"}});
  REQUIRE(editor.has_pending_changes());

  // Passing only the first key component is exactly what made the old editor
  // delete two rows; it must be refused instead.
  REQUIRE_THROWS_AS(editor.update_value(
                        "k", services::RowIdentity{"k", {"a"}, false},
                        {database::SqlValue{1LL}}, "value", database::SqlValue{"x"}),
                    database::DatabaseError);
  REQUIRE_THROWS_AS(editor.delete_row(
                        "k", services::RowIdentity{"k", {"a"}, false},
                        {database::SqlValue{1LL}}),
                    database::DatabaseError);

  REQUIRE(editor.has_pending_changes());
  REQUIRE(editor.in_transaction());
  // Both original rows survived untouched; only the pending insert is new.
  REQUIRE(names(db.execute("SELECT value FROM k ORDER BY a, b")) ==
          std::vector<std::string>{"first", "second", "pending"});
  REQUIRE(count_of(db, "SELECT COUNT(*) FROM k WHERE value = 'x'") == 0);
}

TEST_CASE("A failed delete leaves every row in place", "[identity]") {
  TempDatabase database{"identity_delete_missing"};
  auto& db = database.get();
  db.execute("CREATE TABLE keyed (id INTEGER NOT NULL, value TEXT)");
  db.execute("INSERT INTO keyed (id, value) VALUES (1, 'a'), (2, 'b')");

  services::SchemaService schema{db};
  services::DataEditor editor{db, schema};
  REQUIRE_THROWS_AS(editor.delete_row(
                        "keyed", services::RowIdentity{"keyed", {"id"}, false},
                        {database::SqlValue{99LL}}),
                    database::DatabaseError);
  REQUIRE(count_of(db, "SELECT COUNT(*) FROM keyed") == 2);
}

TEST_CASE("Editing a key value is verified, not silently applied", "[identity]") {
  TempDatabase database{"identity_key_edit"};
  auto& db = database.get();
  db.execute("CREATE TABLE keyed (id INTEGER NOT NULL PRIMARY KEY, value TEXT)");
  db.execute("INSERT INTO keyed (id, value) VALUES (1, 'a'), (2, 'b')");

  services::SchemaService schema{db};
  services::DataEditor editor{db, schema};
  const auto identity = editor.row_identity("keyed");
  REQUIRE(identity.has_value());
  // Re-keying row 1 onto the key of row 2 must not succeed silently.
  REQUIRE_THROWS_AS(editor.update_value(
                        "keyed", *identity, {database::SqlValue{1LL}}, "id",
                        database::SqlValue{2LL}),
                    database::DatabaseError);
  REQUIRE(names(db.execute("SELECT id FROM keyed ORDER BY id")) ==
          std::vector<std::string>{"1", "2"});
}

TEST_CASE("A non-unique key column without a unique index is refused", "[identity]") {
  TempDatabase database{"identity_nullable_key"};
  auto& db = database.get();
  db.execute("CREATE TABLE loose (id INTEGER, value TEXT)");
  db.execute("INSERT INTO loose (id, value) VALUES (1, 'a')");
  services::SchemaService schema{db};
  services::DataEditor editor{db, schema};
  REQUIRE_FALSE(editor.row_identity("loose").has_value());
}

TEST_CASE("A row with a NULL key component is not addressable", "[identity]") {
  TempDatabase database{"identity_null_key"};
  auto& db = database.get();
  db.execute("CREATE TABLE nullable (id INTEGER, value TEXT, UNIQUE (id))");
  db.execute("INSERT INTO nullable (id, value) VALUES (NULL, 'a')");

  services::SchemaService schema{db};
  services::DataEditor editor{db, schema};
  const auto identity = editor.row_identity("nullable");
  REQUIRE_FALSE(identity.has_value());
}

TEST_CASE("WITHOUT ROWID tables are addressed through their key", "[identity]") {
  TempDatabase database{"identity_without_rowid"};
  auto& db = database.get();
  db.execute("CREATE TABLE wr (k TEXT NOT NULL PRIMARY KEY, v TEXT) WITHOUT ROWID");
  db.execute("INSERT INTO wr (k, v) VALUES ('a', 'first'), ('b', 'second')");

  services::SchemaService schema{db};
  REQUIRE(schema.describe_table("wr").without_rowid);
  services::DataEditor editor{db, schema};
  const auto identity = editor.row_identity("wr");
  REQUIRE(identity.has_value());
  REQUIRE(identity->without_rowid);
  editor.update_value("wr", *identity, {database::SqlValue{"a"}}, "v",
                      database::SqlValue{"changed"});
  editor.commit();
  REQUIRE(names(db.execute("SELECT v FROM wr ORDER BY k")) ==
          std::vector<std::string>{"changed", "second"});
}

TEST_CASE("A grid transaction blocks a competing transaction", "[identity]") {
  TempDatabase database{"identity_guard"};
  auto& db = database.get();
  db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY)");

  services::SchemaService schema{db};
  services::DataEditor editor{db, schema};
  editor.insert_row("t", {database::SqlValue{1LL}});

  // Another feature must not silently join (and later commit) the grid's work.
  REQUIRE_THROWS_AS(db.begin_transaction(), database::DatabaseError);
  editor.discard_pending();
  REQUIRE_FALSE(db.in_transaction());
}
