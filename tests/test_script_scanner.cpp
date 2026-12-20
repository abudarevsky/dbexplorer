#include <filesystem>

#include "catch_amalgamated.hpp"
#include "test_fixture.hpp"

#include "dbexplorer/database/database.hpp"

namespace {

// Reads every statement the scanner produces.
std::vector<std::string> scan(dbexplorer::database::Database& database,
                              const std::string& script, std::string* error = nullptr) {
  auto scanner = database.open_script(script);
  std::vector<std::string> statements;
  std::string statement;
  while (scanner->next(statement)) statements.push_back(statement);
  if (error != nullptr) *error = scanner->error();
  return statements;
}

}  // namespace

TEST_CASE("A statement without a trailing semicolon is still one statement", "[script]") {
  dbexplorer_test::TempDatabase fixture{"script_single"};
  const auto parts = scan(fixture.get(), "SELECT 1");
  REQUIRE(parts.size() == 1);
  REQUIRE(parts[0].find("SELECT 1") != std::string::npos);
}

TEST_CASE("Empty statements are skipped", "[script]") {
  dbexplorer_test::TempDatabase fixture{"script_empty"};
  const auto parts = scan(fixture.get(), "SELECT 1;;  SELECT 2;   ;");
  REQUIRE(parts.size() == 2);
  REQUIRE(parts[1].find("SELECT 2") != std::string::npos);
}

TEST_CASE("Semicolons inside literals are preserved", "[script]") {
  dbexplorer_test::TempDatabase fixture{"script_literals"};
  fixture.execute("CREATE TABLE q ([e;f] INTEGER, \"g;h\" TEXT)");
  const auto parts =
      scan(fixture.get(), "SELECT 'a;b', [e;f], `g;h`, 1 AS \"i;j\" FROM q; SELECT 2;");
  REQUIRE(parts.size() == 2);
  REQUIRE(parts[0].find("'a;b'") != std::string::npos);
  REQUIRE(parts[0].find("[e;f]") != std::string::npos);
  REQUIRE(parts[1].find("SELECT 2") != std::string::npos);
}

TEST_CASE("Doubled quotes do not end a literal", "[script]") {
  dbexplorer_test::TempDatabase fixture{"script_quotes"};
  const auto parts = scan(fixture.get(), "SELECT 'it''s; fine'");
  REQUIRE(parts.size() == 1);
  REQUIRE(parts[0].find("it''s; fine'") != std::string::npos);
}

TEST_CASE("Comments are kept and do not end a statement", "[script]") {
  dbexplorer_test::TempDatabase fixture{"script_comments"};
  const auto parts =
      scan(fixture.get(), "-- header; comment\nSELECT 1; /* block; comment */ SELECT 2");
  REQUIRE(parts.size() == 2);
  REQUIRE(parts[0].find("header; comment") != std::string::npos);
  REQUIRE(parts[1].find("SELECT 2") != std::string::npos);
}

TEST_CASE("A script of only comments has no statements", "[script]") {
  dbexplorer_test::TempDatabase fixture{"script_only_comments"};
  std::string error;
  const auto parts = scan(fixture.get(), "-- nothing\n/* here */\n   \n", &error);
  REQUIRE(parts.empty());
  REQUIRE(error.empty());
}

TEST_CASE("A trigger body stays in one statement", "[script]") {
  dbexplorer_test::TempDatabase fixture{"script_trigger"};
  fixture.execute("CREATE TABLE a (x INTEGER)");
  const std::string script =
      "CREATE TRIGGER tr AFTER INSERT ON a BEGIN\n"
      "  UPDATE a SET x = x + 1;\n"
      "  DELETE FROM a WHERE x > 10;\n"
      "END;\n"
      "SELECT 'after';";
  const auto parts = scan(fixture.get(), script);
  REQUIRE(parts.size() == 2);
  REQUIRE(parts[0].find("CREATE TRIGGER") != std::string::npos);
  REQUIRE(parts[0].find("END;") != std::string::npos);
  REQUIRE(parts[1].find("SELECT 'after'") != std::string::npos);
}

TEST_CASE("An incomplete statement is reported, not guessed", "[script]") {
  dbexplorer_test::TempDatabase fixture{"script_incomplete"};
  std::string error;
  const auto parts = scan(fixture.get(), "SELECT 1; INSERT INTO missing (a) VALUES (", &error);
  REQUIRE(parts.size() == 1);
  REQUIRE_FALSE(error.empty());
}
