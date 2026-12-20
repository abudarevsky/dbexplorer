#include "catch_amalgamated.hpp"

#include "dbexplorer/services/sql_statements.hpp"

using dbexplorer::services::split_sql_statements;
using dbexplorer::services::trim_whitespace;

TEST_CASE("Single statement without trailing semicolon", "[sql]") {
  const auto parts = split_sql_statements("SELECT 1");
  REQUIRE(parts.size() == 1);
  REQUIRE(parts[0] == "SELECT 1");
}

TEST_CASE("Semicolons split statements and drop empties", "[sql]") {
  const auto parts = split_sql_statements("SELECT 1;;  SELECT 2;   ;");
  REQUIRE(parts.size() == 2);
  REQUIRE(parts[1] == "SELECT 2");
}

TEST_CASE("Semicolons inside literals are preserved", "[sql]") {
  const auto parts = split_sql_statements("INSERT INTO t VALUES ('a;b'), \"c;d\"");
  REQUIRE(parts.size() == 1);
  REQUIRE(parts[0] == "INSERT INTO t VALUES ('a;b'), \"c;d\"");
}

TEST_CASE("Escaped quotes do not end a literal", "[sql]") {
  const auto parts = split_sql_statements("SELECT 'it''s; fine'");
  REQUIRE(parts.size() == 1);
  REQUIRE(parts[0] == "SELECT 'it''s; fine'");
}

TEST_CASE("Comments are kept but do not start statements", "[sql]") {
  const auto parts = split_sql_statements("-- header; comment\nSELECT 1; /* block; comment */ SELECT 2");
  REQUIRE(parts.size() == 2);
  REQUIRE(parts[0].find("header; comment") != std::string::npos);
  REQUIRE(parts[1].find("SELECT 2") != std::string::npos);
}

TEST_CASE("Whitespace is trimmed", "[sql]") {
  REQUIRE(trim_whitespace("  select 1 \n ") == "select 1");
  REQUIRE(trim_whitespace("") == "");
}
