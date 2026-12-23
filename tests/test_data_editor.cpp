#include <filesystem>
#include <functional>
#include <string>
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

TEST_CASE("An identity captured for another table is refused", "[editor]") {
  const auto path = dbexplorer_test::unique_temp_path("dbexplorer_editor_identity.db");
  {
    auto database = dbexplorer::database::make_sqlite_database();
    database->open(path);
    database->execute("CREATE TABLE alpha (id INTEGER PRIMARY KEY, v TEXT)");
    database->execute("CREATE TABLE beta (id INTEGER PRIMARY KEY, v TEXT)");
    database->execute("INSERT INTO alpha VALUES (1, 'alpha-row')");
    database->execute("INSERT INTO beta VALUES (1, 'beta-row')");

    dbexplorer::services::SchemaService schema{*database};
    dbexplorer::services::DataEditor editor{*database, schema};
    const auto identity = editor.row_identity("alpha");
    REQUIRE(identity.has_value());
    REQUIRE(identity->table == "alpha");
    REQUIRE(identity->columns == std::vector<std::string>{"id"});

    const std::vector<dbexplorer::database::SqlValue> keys{
        dbexplorer::database::SqlValue{static_cast<long long>(1)}};

    // alpha was dropped and beta now occupies its place: the captured identity
    // must not address beta's row.
    REQUIRE_THROWS_AS(editor.update_value("beta", *identity, keys, "v",
                                          dbexplorer::database::SqlValue{"clobbered"}),
                      dbexplorer::database::DatabaseError);
    REQUIRE_THROWS_AS(editor.delete_row("beta", *identity, keys),
                      dbexplorer::database::DatabaseError);
    // The refusal happens before any session is opened, so nothing is pending and
    // beta's bytes are untouched.
    REQUIRE_FALSE(editor.in_transaction());
    REQUIRE_FALSE(editor.has_pending_changes());
    const auto rows = database->execute("SELECT v FROM beta");
    REQUIRE(rows.row(0)[0].as_text().value_or("") == "beta-row");
    database->close();
  }
  std::filesystem::remove(path);
}

namespace {
// Opens a database on `path` with the editor and schema service wired up.
struct EditorFixture {
  dbexplorer_test::FileGuard path;
  std::unique_ptr<dbexplorer::database::Database> database;
  std::unique_ptr<dbexplorer::services::SchemaService> schema;
  std::unique_ptr<dbexplorer::services::DataEditor> editor;

  explicit EditorFixture(std::string name, std::vector<std::string> setup)
      : path{[&] {
          const auto file = dbexplorer_test::unique_temp_path(name);
          auto connection = dbexplorer::database::make_sqlite_database();
          connection->open(file);
          for (const auto& statement : setup) connection->execute(statement);
          return file;
        }()} {
    database = dbexplorer::database::make_sqlite_database();
    database->open(path);
    schema = std::make_unique<dbexplorer::services::SchemaService>(*database);
    editor = std::make_unique<dbexplorer::services::DataEditor>(*database, *schema);
  }
};
}  // namespace

TEST_CASE("An ordinary constraint failure keeps the pending edits", "[editor]") {
  EditorFixture fixture{"dbexplorer_editor_constraint.db",
                        {"CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT NOT NULL)"}};
  fixture.editor->insert_row("t", {dbexplorer::database::SqlValue{},
                                   dbexplorer::database::SqlValue{"first"}});
  REQUIRE(fixture.editor->pending_count() == 1);

  REQUIRE_THROWS_AS(
      fixture.editor->insert_row("t", {dbexplorer::database::SqlValue{},
                                       dbexplorer::database::SqlValue{}}),
      dbexplorer::database::DatabaseError);

  // The savepoint undid only the failed insert.
  REQUIRE(fixture.editor->in_transaction());
  REQUIRE(fixture.editor->pending_count() == 1);
  REQUIRE(fixture.editor->rollback_notice().empty());
  fixture.editor->commit();
  REQUIRE(fixture.database->execute("SELECT COUNT(*) FROM t").row(0)[0]
              .as_integer()
              .value_or(-1) == 1);
}

TEST_CASE("ON CONFLICT ROLLBACK ends the whole transaction and is reported", "[editor]") {
  EditorFixture fixture{"dbexplorer_editor_conflict_rollback.db",
                        {"CREATE TABLE t (id INTEGER PRIMARY KEY ON CONFLICT ROLLBACK, v TEXT)"}};
  fixture.editor->insert_row("t", {dbexplorer::database::SqlValue{static_cast<long long>(1)},
                                   dbexplorer::database::SqlValue{"first"}});
  REQUIRE(fixture.editor->pending_count() == 1);

  REQUIRE_THROWS_AS(
      fixture.editor->insert_row("t", {dbexplorer::database::SqlValue{static_cast<long long>(1)},
                                       dbexplorer::database::SqlValue{"duplicate"}}),
      dbexplorer::database::DatabaseError);

  // SQLite ignored the savepoint and rolled the whole transaction back. The
  // session must say so instead of claiming the first row is still pending.
  REQUIRE_FALSE(fixture.editor->in_transaction());
  REQUIRE_FALSE(fixture.editor->connection_in_transaction());
  REQUIRE_FALSE(fixture.editor->has_pending_changes());
  REQUIRE(fixture.editor->rollback_notice().find("rolled the whole transaction back") !=
          std::string::npos);
  REQUIRE(fixture.database->execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(-1) == 0);

  // And the next operation starts cleanly rather than autocommitting onto a stale
  // session.
  fixture.editor->clear_rollback_notice();
  fixture.editor->insert_row("t", {dbexplorer::database::SqlValue{static_cast<long long>(5)},
                                   dbexplorer::database::SqlValue{"later"}});
  REQUIRE(fixture.editor->pending_count() == 1);
  fixture.editor->commit();
  REQUIRE(fixture.database->execute("SELECT v FROM t").row(0)[0].as_text().value_or("") == "later");
}

TEST_CASE("RAISE(ROLLBACK) from a trigger ends the whole transaction", "[editor]") {
  EditorFixture fixture{"dbexplorer_editor_raise_rollback.db",
                        {"CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)",
                         "CREATE TABLE guard (id INTEGER PRIMARY KEY, v TEXT NOT NULL)",
                         "CREATE TRIGGER stop_insert BEFORE INSERT ON t BEGIN"
                         " SELECT RAISE(ROLLBACK, 'blocked'); END"}};
  fixture.editor->insert_row("guard", {dbexplorer::database::SqlValue{},
                                       dbexplorer::database::SqlValue{"kept"}});
  REQUIRE(fixture.editor->pending_count() == 1);

  REQUIRE_THROWS_AS(
      fixture.editor->insert_row("t", {dbexplorer::database::SqlValue{},
                                       dbexplorer::database::SqlValue{"blocked"}}),
      dbexplorer::database::DatabaseError);

  REQUIRE_FALSE(fixture.editor->in_transaction());
  REQUIRE(fixture.editor->rollback_notice().find("rolled the whole transaction back") !=
          std::string::npos);
  // The pending guard row is gone with the transaction, and the editor admits it.
  REQUIRE(fixture.database->execute("SELECT COUNT(*) FROM guard").row(0)[0].as_integer().value_or(-1) == 0);
}

TEST_CASE("A failed first mutation does not leave an empty session", "[editor]") {
  EditorFixture fixture{"dbexplorer_editor_empty_session.db",
                        {"CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT NOT NULL)"}};

  REQUIRE_THROWS_AS(
      fixture.editor->insert_row("t", {dbexplorer::database::SqlValue{},
                                       dbexplorer::database::SqlValue{}}),
      dbexplorer::database::DatabaseError);

  // Nothing was changed, so no transaction, no lock and no phantom pending work.
  REQUIRE_FALSE(fixture.editor->in_transaction());
  REQUIRE_FALSE(fixture.editor->connection_in_transaction());
  REQUIRE_FALSE(fixture.editor->has_pending_changes());
  REQUIRE(fixture.editor->rollback_notice().empty());

  // A later operation can open its own session normally.
  fixture.editor->insert_row("t", {dbexplorer::database::SqlValue{},
                                   dbexplorer::database::SqlValue{"ok"}});
  REQUIRE(fixture.editor->pending_count() == 1);
  fixture.editor->commit();
  REQUIRE(fixture.database->execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(-1) == 1);
}

namespace {
// A connection that fails on demand, so a test can inject a metadata failure at
// the exact statement instead of contriving one from the schema.
class FaultDatabase final : public dbexplorer::database::Database {
 public:
  explicit FaultDatabase(dbexplorer::database::Database& inner) : inner_(inner) {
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
    maybe_fail(sql);
    return inner_.execute(sql, params);
  }
  [[nodiscard]] std::unique_ptr<dbexplorer::database::PreparedStatement> prepare(
      const std::string& sql) override {
    maybe_fail(sql);
    return inner_.prepare(sql);
  }
  [[nodiscard]] std::unique_ptr<dbexplorer::database::RowCursor> scan(
      const std::string& sql,
      const std::vector<dbexplorer::database::SqlValue>& params = {}) override {
    maybe_fail(sql);
    return inner_.scan(sql, params);
  }
  [[nodiscard]] std::unique_ptr<dbexplorer::database::ScriptScanner> open_script(
      std::string sql) const override {
    return inner_.open_script(std::move(sql));
  }
  [[nodiscard]] bool in_transaction() const noexcept override {
    return inner_.in_transaction();
  }

  // Any statement whose text contains `needle` throws instead of running.
  void fail_on(std::string needle) const { fail_on_ = std::move(needle); }
  void stop_failing() const { fail_on_.clear(); }

 private:
  void maybe_fail(const std::string& sql) const {
    if (!fail_on_.empty() && sql.find(fail_on_) != std::string::npos) {
      throw dbexplorer::database::DatabaseError("injected failure on: " + sql);
    }
  }
  dbexplorer::database::Database& inner_;
  mutable std::string fail_on_;
};

void require_metadata_refusal(FaultDatabase& fault, dbexplorer::services::DataEditor& editor) {
  using dbexplorer::database::SqlValue;
  fault.fail_on("PRAGMA table_info");
  REQUIRE_THROWS_MATCHES(
      editor.insert_row("t", {SqlValue{2}, SqlValue{"second"}}),
      dbexplorer::database::DatabaseError,
      Catch::Matchers::MessageMatches(
          Catch::Matchers::StartsWith("injected failure on: PRAGMA table_info")));
  fault.stop_failing();
}
}  // namespace

TEST_CASE("A refused first operation leaves no session behind", "[editor][validation]") {
  EditorFixture fixture{"dbexplorer_editor_validate_first.db",
                        {"CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)"}};
  auto& editor = *fixture.editor;
  const auto identity = editor.row_identity("t");
  REQUIRE(identity.has_value());
  const dbexplorer::services::RowIdentity invalid{"t", {"v"}};

  struct {
    const char* what;
    std::function<void()> action;
  } refused[] = {
      {"zero values", [&] { editor.insert_row("t", {}); }},
      {"wrong arity", [&] { editor.insert_row("t", {dbexplorer::database::SqlValue{1}}); }},
      {"missing column",
       [&] { editor.update_value("t", *identity, {dbexplorer::database::SqlValue{1}}, "nope",
                                 dbexplorer::database::SqlValue{"x"}); }},
      {"incomplete identity",
       [&] { editor.delete_row("t", *identity, {}); }},
      {"invalid identity",
       [&] { editor.delete_row("t", invalid, {dbexplorer::database::SqlValue{"x"}}); }},
      {"unknown table",
       [&] { editor.insert_row("absent_table", {dbexplorer::database::SqlValue{}}); }},
  };
  for (const auto& attempt : refused) {
    INFO(attempt.what);
    REQUIRE_THROWS_AS(attempt.action(), dbexplorer::database::DatabaseError);
    // Nothing was opened, so there is no write lock and no phantom edit.
    REQUIRE_FALSE(editor.in_transaction());
    REQUIRE_FALSE(editor.connection_in_transaction());
    REQUIRE(editor.pending_count() == 0);
  }

  // An injected metadata failure behaves the same way: the schema read failed
  // before any transaction existed.
  {
    auto connection = dbexplorer::database::make_sqlite_database();
    connection->open(fixture.path);
    FaultDatabase fault{*connection};
    dbexplorer::services::SchemaService schema{fault};
    dbexplorer::services::DataEditor injected{fault, schema};
    require_metadata_refusal(fault, injected);
    REQUIRE_FALSE(injected.in_transaction());
    REQUIRE_FALSE(connection->in_transaction());
    REQUIRE(injected.pending_count() == 0);
    REQUIRE(connection->execute("SELECT v FROM t").row_count() == 0);
    // The very next valid operation can still start a session.
    injected.insert_row("t", {dbexplorer::database::SqlValue{1},
                              dbexplorer::database::SqlValue{"x"}});
    REQUIRE(injected.in_transaction());
    REQUIRE(connection->in_transaction());
    REQUIRE(injected.pending_count() == 1);
    injected.rollback();
    REQUIRE_FALSE(injected.in_transaction());
    REQUIRE_FALSE(connection->in_transaction());
    REQUIRE(injected.pending_count() == 0);
  }
}

TEST_CASE("A refused operation preserves an earlier pending edit", "[editor][validation]") {
  EditorFixture fixture{"dbexplorer_editor_validate_pending.db",
                        {"CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)"}};
  auto& editor = *fixture.editor;
  editor.insert_row("t", {dbexplorer::database::SqlValue{1},
                          dbexplorer::database::SqlValue{"keep-me"}});
  REQUIRE(editor.pending_count() == 1);
  REQUIRE(editor.in_transaction());

  REQUIRE_THROWS_AS(editor.insert_row("t", {}), dbexplorer::database::DatabaseError);
  // The session that edit A is running in is untouched: it is not this
  // operation's to close, and discarding it would lose A.
  REQUIRE(editor.in_transaction());
  REQUIRE(editor.pending_count() == 1);
  REQUIRE(editor.rollback_notice().empty());

  // A can still be committed, and its value is really there.
  editor.commit();
  REQUIRE_FALSE(editor.in_transaction());
  const auto rows = fixture.database->execute("SELECT v FROM t");
  REQUIRE(rows.row_count() == 1);
  REQUIRE(rows.row(0)[0].as_text().value_or("") == "keep-me");
}

TEST_CASE("A refused operation preserves an earlier pending edit and can be rolled back",
          "[editor][validation]") {
  EditorFixture fixture{"dbexplorer_editor_validate_pending_rollback.db",
                        {"CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)"}};
  auto& editor = *fixture.editor;
  editor.insert_row("t", {dbexplorer::database::SqlValue{1},
                          dbexplorer::database::SqlValue{"keep-me"}});
  const auto identity = editor.row_identity("t").value_or(dbexplorer::services::RowIdentity{});

  REQUIRE_THROWS_AS(editor.update_value("t", identity, {dbexplorer::database::SqlValue{1}}, "nope",
                                        dbexplorer::database::SqlValue{"x"}),
                    dbexplorer::database::DatabaseError);
  REQUIRE(editor.in_transaction());
  REQUIRE(editor.pending_count() == 1);

  editor.rollback();
  REQUIRE_FALSE(editor.in_transaction());
  REQUIRE(fixture.database->execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(-1) ==
          0);
}

TEST_CASE("Metadata, identity and arity refusals preserve a pending edit for commit or rollback",
          "[editor][validation]") {
  using dbexplorer::database::DatabaseError;
  using dbexplorer::database::SqlValue;
  const bool commit = GENERATE(true, false);
  CAPTURE(commit);
  EditorFixture fixture{"dbexplorer_editor_validate_preserved.db",
                        {"CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)"}};
  // Keep the fixture connection as an independent observer of committed rows.
  auto writer = dbexplorer::database::make_sqlite_database();
  writer->open(fixture.path);
  FaultDatabase fault{*writer};
  dbexplorer::services::SchemaService schema{fault};
  dbexplorer::services::DataEditor editor{fault, schema};
  editor.insert_row("t", {SqlValue{1}, SqlValue{"keep-me"}});
  REQUIRE(editor.pending_count() == 1);
  REQUIRE(editor.in_transaction());
  REQUIRE(writer->in_transaction());

  SECTION("injected metadata failure") {
    require_metadata_refusal(fault, editor);
  }
  SECTION("incomplete identity") {
    const auto identity = editor.row_identity("t");
    REQUIRE(identity.has_value());
    REQUIRE_THROWS_MATCHES(editor.delete_row("t", *identity, {}), DatabaseError,
                           Catch::Matchers::MessageMatches(
                               Catch::Matchers::StartsWith("Row identity is incomplete")));
  }
  SECTION("invalid identity") {
    // The non-key column matches A, so accepting this identity would overwrite it.
    const dbexplorer::services::RowIdentity invalid{"t", {"v"}};
    REQUIRE_THROWS_MATCHES(
        editor.update_value("t", invalid, {SqlValue{"keep-me"}}, "v", SqlValue{"changed"}),
        DatabaseError, Catch::Matchers::MessageMatches(
                           Catch::Matchers::StartsWith("Row identity does not match the key")));
  }
  SECTION("wrong insert arity") {
    REQUIRE_THROWS_AS(editor.insert_row("t", {SqlValue{2}}), DatabaseError);
  }

  REQUIRE(editor.in_transaction());
  REQUIRE(writer->in_transaction());
  REQUIRE(editor.pending_count() == 1);
  REQUIRE(editor.rollback_notice().empty());
  const auto pending = writer->execute("SELECT id, v FROM t");
  REQUIRE(pending.row_count() == 1);
  REQUIRE(pending.row(0)[0].as_integer() == 1);
  REQUIRE(pending.row(0)[1].as_text() == "keep-me");
  REQUIRE(fixture.database->execute("SELECT v FROM t").row_count() == 0);

  if (commit) {
    editor.commit();
  } else {
    editor.rollback();
  }
  REQUIRE_FALSE(editor.in_transaction());
  REQUIRE_FALSE(writer->in_transaction());
  REQUIRE(editor.pending_count() == 0);
  const auto settled = fixture.database->execute("SELECT id, v FROM t");
  REQUIRE(settled.row_count() == (commit ? 1 : 0));
  if (commit) {
    REQUIRE(settled.row(0)[0].as_integer() == 1);
    REQUIRE(settled.row(0)[1].as_text() == "keep-me");
  }
}

TEST_CASE("A deferred foreign key refusal at COMMIT leaves the transaction open",
          "[editor][validation]") {
  EditorFixture fixture{"dbexplorer_editor_deferred_fk.db",
                        {"CREATE TABLE parent (id INTEGER PRIMARY KEY)",
                         "CREATE TABLE child (id INTEGER PRIMARY KEY,"
                         " parent_id INTEGER REFERENCES parent(id) DEFERRABLE"
                         " INITIALLY DEFERRED)"}};
  auto& database = *fixture.database;
  auto& editor = *fixture.editor;

  // Deferred, so the insert succeeds and only COMMIT can refuse it.
  editor.insert_row("child",
                    {dbexplorer::database::SqlValue{1}, dbexplorer::database::SqlValue{99}});
  REQUIRE(editor.pending_count() == 1);
  bool refused = false;
  try {
    editor.commit();
  } catch (const dbexplorer::database::DatabaseError&) {
    refused = true;
  }
  REQUIRE(refused);
  // Measured behaviour, and the reason no caller may assume otherwise: SQLite
  // aborts the COMMIT statement and the transaction is still there to roll back.
  REQUIRE(editor.connection_in_transaction());
  // The aborted COMMIT left the insert pending inside the transaction that is
  // still open, so the editor keeps claiming exactly that rather than reporting
  // work it can see is still there.
  REQUIRE(editor.has_pending_changes());
  REQUIRE(database.execute("SELECT COUNT(*) FROM child").row(0)[0].as_integer().value_or(-1) == 1);
  editor.rollback();
  REQUIRE_FALSE(editor.connection_in_transaction());
  REQUIRE(database.execute("SELECT COUNT(*) FROM child").row(0)[0].as_integer().value_or(-1) == 0);
}

TEST_CASE("A NULL written into a key column is refused", "[editor][identity]") {
  // A nullable declared primary key made addressable by a covering unique index:
  // the backend would store the NULL, so the editor has to refuse it itself.
  const auto path = dbexplorer_test::unique_temp_path("dbexplorer_editor_null_key.db");
  {
    auto database = dbexplorer::database::make_sqlite_database();
    database->open(path);
    // A declared primary key on a TEXT column: SQLite accepts NULL in it, and
    // the covering auto-index is what makes the key usable for addressing.
    database->execute("CREATE TABLE keyed (k TEXT, v TEXT, PRIMARY KEY (k))");
    database->execute("INSERT INTO keyed VALUES ('a', 'row')");

    dbexplorer::services::SchemaService schema{*database};
    dbexplorer::services::DataEditor editor{*database, schema};
    const auto identity = editor.row_identity("keyed");
    REQUIRE(identity.has_value());
    REQUIRE(identity->columns == std::vector<std::string>{"k"});

    REQUIRE_THROWS_AS(editor.update_value("keyed", *identity,
                                          {dbexplorer::database::SqlValue{"a"}}, "k",
                                          dbexplorer::database::SqlValue{}),
                      dbexplorer::database::DatabaseError);
    // The refusal happens before a session exists, and the bytes are unchanged.
    REQUIRE_FALSE(editor.in_transaction());
    REQUIRE(editor.pending_count() == 0);
    REQUIRE(database->execute("SELECT k FROM keyed").row(0)[0].as_text().value_or("") == "a");
    database->close();
  }
  std::filesystem::remove(path);
}

TEST_CASE("Every component of a composite key refuses NULL", "[editor][identity]") {
  const auto path = dbexplorer_test::unique_temp_path("dbexplorer_editor_composite_key.db");
  {
    auto database = dbexplorer::database::make_sqlite_database();
    database->open(path);
    database->execute("CREATE TABLE pair (a TEXT, b TEXT, v TEXT, PRIMARY KEY (a, b))");
    database->execute("INSERT INTO pair VALUES ('a', 'b', 'row')");

    dbexplorer::services::SchemaService schema{*database};
    dbexplorer::services::DataEditor editor{*database, schema};
    const auto identity = editor.row_identity("pair");
    REQUIRE(identity.has_value());
    REQUIRE(identity->columns == std::vector<std::string>{"a", "b"});
    const std::vector<dbexplorer::database::SqlValue> keys{dbexplorer::database::SqlValue{"a"},
                                                           dbexplorer::database::SqlValue{"b"}};

    for (const std::string& column : {"a", "b"}) {
      INFO(column);
      REQUIRE_THROWS_AS(editor.update_value("pair", *identity, keys, column,
                                            dbexplorer::database::SqlValue{}),
                        dbexplorer::database::DatabaseError);
      REQUIRE_FALSE(editor.in_transaction());
    }
    // A non-key column is unaffected by that rule.
    editor.update_value("pair", *identity, keys, "v", dbexplorer::database::SqlValue{"edited"});
    REQUIRE(editor.pending_count() == 1);
    editor.commit();
    const auto rows = database->execute("SELECT v FROM pair");
    REQUIRE(rows.row(0)[0].as_text().value_or("") == "edited");
    database->close();
  }
  std::filesystem::remove(path);
}

TEST_CASE("A table SQLite gives no usable key to is refused, not guessed",
          "[editor][identity]") {
  const auto path = dbexplorer_test::unique_temp_path("dbexplorer_editor_no_key.db");
  {
    auto database = dbexplorer::database::make_sqlite_database();
    database->open(path);
    // No primary key at all: rows can be read and appended, never addressed.
    database->execute("CREATE TABLE loose (k TEXT, v TEXT)");
    database->execute("INSERT INTO loose VALUES ('a', 'row')");

    dbexplorer::services::SchemaService schema{*database};
    dbexplorer::services::DataEditor editor{*database, schema};
    REQUIRE_FALSE(editor.row_identity("loose").has_value());
    dbexplorer::services::RowIdentity manual{};
    manual.table = "loose";
    manual.columns = {"k"};
    REQUIRE_THROWS_AS(editor.update_value("loose", manual,
                                          {dbexplorer::database::SqlValue{"a"}}, "v",
                                          dbexplorer::database::SqlValue{"x"}),
                      dbexplorer::database::DatabaseError);
    REQUIRE_THROWS_AS(editor.delete_row("loose", manual,
                                        {dbexplorer::database::SqlValue{"a"}}),
                      dbexplorer::database::DatabaseError);
    // Refusing costs no session and changes no byte.
    REQUIRE_FALSE(editor.in_transaction());
    REQUIRE(editor.pending_count() == 0);
    REQUIRE(database->execute("SELECT v FROM loose").row(0)[0].as_text().value_or("") == "row");

    // A WITHOUT ROWID table has a composite key SQLite keeps NOT NULL, so it is
    // addressable and its NULL guard still applies.
    database->execute("CREATE TABLE wr (a TEXT, b TEXT, v TEXT, PRIMARY KEY (a, b)) "
                      "WITHOUT ROWID");
    database->execute("INSERT INTO wr VALUES ('a', 'b', 'row')");
    const auto identity = editor.row_identity("wr");
    REQUIRE(identity.has_value());
    REQUIRE(identity->without_rowid);
    REQUIRE(identity->columns == std::vector<std::string>{"a", "b"});
    REQUIRE_THROWS_AS(editor.update_value("wr", *identity,
                                          {dbexplorer::database::SqlValue{"a"},
                                           dbexplorer::database::SqlValue{"b"}},
                                          "b", dbexplorer::database::SqlValue{}),
                      dbexplorer::database::DatabaseError);
    REQUIRE_FALSE(editor.in_transaction());
    database->close();
  }
  std::filesystem::remove(path);
}

TEST_CASE("The pending session names the tables it wrote", "[editor][counts]") {
  const auto path = fresh_database("dbexplorer_editor_pending_tables.db");
  auto database = dbexplorer::database::make_sqlite_database();
  database->open(path);
  database->execute("CREATE TABLE other (id INTEGER PRIMARY KEY, name TEXT NOT NULL)");
  dbexplorer::services::SchemaService schema{*database};
  dbexplorer::services::DataEditor editor{*database, schema};

  REQUIRE(editor.pending_tables().empty());

  database->execute("INSERT INTO t (name, score) VALUES ('a', 1)");
  database->execute("INSERT INTO other (name) VALUES ('b')");
  editor.insert_row("t", {database->execute("SELECT 2").row(0)[0], "inserted", 2.0});
  REQUIRE(editor.pending_count() == 1);
  REQUIRE(editor.pending_tables() == std::vector<std::string>{"t"});

  // The second table makes the list longer, and writing the same table twice does
  // not repeat it: the list is what a caller invalidates counts for.
  editor.insert_row("other", {database->execute("SELECT 2").row(0)[0], "inserted"});
  // Updating the row this session inserted: its key is the id it was given.
  editor.update_value("t", editor.row_identity("t").value(),
                      {database->execute("SELECT 2").row(0)[0]}, "name",
                      dbexplorer::database::SqlValue{"renamed"});
  REQUIRE(editor.pending_count() == 3);
  REQUIRE(editor.pending_tables() ==
          (std::vector<std::string>{"t", "other"}));

  editor.rollback();
  REQUIRE(editor.pending_tables().empty());
  REQUIRE(editor.pending_count() == 0);
}
