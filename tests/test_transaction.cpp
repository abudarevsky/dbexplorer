// Regression coverage for the transaction ownership seam: real connection
// state, owner-scoped sessions and per-mutation savepoints.
#include <filesystem>

#include "catch_amalgamated.hpp"
#include "test_fixture.hpp"

#include "dbexplorer/database/transaction.hpp"
#include "dbexplorer/services/data_editor.hpp"
#include "dbexplorer/services/schema_service.hpp"

using namespace dbexplorer_test;

namespace {
long long count_rows(dbexplorer::database::Database& db, const std::string& sql) {
  return db.execute(sql).row(0)[0].as_integer().value_or(-1);
}
}  // namespace

TEST_CASE("Connection reports its real transaction state", "[transaction]") {
  TempDatabase database{"tx_state"};
  auto& db = database.get();
  db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");

  REQUIRE_FALSE(db.in_transaction());
  db.begin_transaction();
  REQUIRE(db.in_transaction());
  db.commit_transaction();
  REQUIRE_FALSE(db.in_transaction());

  db.begin_transaction();
  db.rollback_transaction();
  REQUIRE_FALSE(db.in_transaction());
}

TEST_CASE("A failed commit keeps the pending work instead of losing it", "[transaction]") {
  TempDatabase database{"tx_failed_commit"};
  auto& db = database.get();
  db.execute("CREATE TABLE parent (id INTEGER PRIMARY KEY)");
  db.execute("CREATE TABLE child (id INTEGER PRIMARY KEY, parent_id INTEGER REFERENCES parent)");
  db.execute("PRAGMA foreign_keys = OFF");
  db.execute("PRAGMA defer_foreign_keys = ON");
  db.execute("PRAGMA foreign_keys = ON");

  dbexplorer::database::TransactionSession session{db};
  session.begin(dbexplorer::database::SessionOwner::GridEdit);
  db.execute("INSERT INTO child (id, parent_id) VALUES (1, 99)");
  REQUIRE_THROWS_AS(session.commit(), dbexplorer::database::DatabaseError);

  // The deferred foreign key makes COMMIT fail. SQLite keeps the transaction
  // open in that case, so the session must still report the real state instead
  // of pretending the work was saved or discarded.
  REQUIRE(session.active());
  REQUIRE(db.in_transaction());
  REQUIRE(count_rows(db, "SELECT COUNT(*) FROM child") == 1);

  session.rollback();
  REQUIRE_FALSE(db.in_transaction());
  REQUIRE(count_rows(db, "SELECT COUNT(*) FROM child") == 0);
}

TEST_CASE("Two owners cannot share one transaction", "[transaction]") {
  TempDatabase database{"tx_owner"};
  auto& db = database.get();

  dbexplorer::database::TransactionSession grid{db};
  grid.begin(dbexplorer::database::SessionOwner::GridEdit);

  dbexplorer::database::TransactionSession import{db};
  REQUIRE_THROWS_AS(import.begin(dbexplorer::database::SessionOwner::CsvImport),
                    dbexplorer::database::DatabaseError);

  grid.commit();
  REQUIRE_FALSE(db.in_transaction());
}

TEST_CASE("Destroying a session rolls the transaction back without throwing",
          "[transaction]") {
  TempDatabase database{"tx_dtor"};
  auto& db = database.get();
  {
    dbexplorer::database::TransactionSession session{db};
    session.begin(dbexplorer::database::SessionOwner::SqlScript);
    db.execute("CREATE TABLE t (a INTEGER)");
    db.execute("INSERT INTO t VALUES (1)");
    REQUIRE(db.in_transaction());
  }
  REQUIRE_FALSE(db.in_transaction());
}

TEST_CASE("A savepoint undoes only its own mutation", "[transaction]") {
  TempDatabase database{"tx_savepoint"};
  auto& db = database.get();
  db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");

  dbexplorer::database::TransactionSession session{db};
  session.begin(dbexplorer::database::SessionOwner::GridEdit);
  db.execute("INSERT INTO t (id, v) VALUES (1, 'kept')");

  {
    dbexplorer::database::SavepointScope scope{db, "mutate"};
    db.execute("INSERT INTO t (id, v) VALUES (2, 'dropped')");
    scope.cancel();
  }

  REQUIRE(db.execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(-1) == 1);
  REQUIRE(db.execute("SELECT v FROM t").row(0)[0].as_text().value_or("") == "kept");
  session.commit();
  REQUIRE(db.execute("SELECT COUNT(*) FROM t").row(0)[0].as_integer().value_or(-1) == 1);
}

TEST_CASE("Releasing a savepoint keeps its changes", "[transaction]") {
  TempDatabase database{"tx_release"};
  auto& db = database.get();
  db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY)");
  dbexplorer::database::TransactionSession session{db};
  session.begin(dbexplorer::database::SessionOwner::GridEdit);
  {
    dbexplorer::database::SavepointScope scope{db, "insert"};
    db.execute("INSERT INTO t (id) VALUES (7)");
    scope.release();
  }
  session.commit();
  REQUIRE(db.execute("SELECT id FROM t").row(0)[0].as_integer().value_or(-1) == 7);
}
