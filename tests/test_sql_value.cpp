#include "catch_amalgamated.hpp"

#include "dbexplorer/database/sql_value.hpp"

using dbexplorer::database::SqlType;
using dbexplorer::database::SqlValue;

TEST_CASE("SqlValue defaults to NULL", "[sql_value]") {
  const SqlValue value;
  REQUIRE(value.is_null());
  REQUIRE(value.type() == SqlType::Null);
  REQUIRE(value.to_display_string() == "NULL");
}

TEST_CASE("Numeric values keep their storage class", "[sql_value]") {
  REQUIRE(SqlValue{42}.type() == SqlType::Integer);
  REQUIRE(SqlValue{42}.as_integer().value_or(0) == 42);
  REQUIRE(SqlValue{1.5}.type() == SqlType::Real);
  REQUIRE(SqlValue{1.5}.as_real().value_or(0.0) == Catch::Approx(1.5));
  REQUIRE(SqlValue{2.0}.as_integer().value_or(0) == 2);
  REQUIRE(SqlValue{2.5}.as_integer().has_value() == false);
}

TEST_CASE("Text and blob values render for the UI", "[sql_value]") {
  REQUIRE(SqlValue{"text"}.type() == SqlType::Text);
  REQUIRE(SqlValue{"text"}.to_display_string() == "text");
  REQUIRE(SqlValue{std::string_view{"view"}}.as_text().value_or("") == "view");
  REQUIRE(SqlValue{"from pointer"}.as_text().value_or("") == "from pointer");

  const SqlValue blob{std::vector<std::uint8_t>{1, 2, 3}};
  REQUIRE(blob.type() == SqlType::Blob);
  REQUIRE(blob.blob_description() == "<BLOB 3 bytes>");
}

TEST_CASE("Empty string is distinct from NULL", "[sql_value]") {
  REQUIRE(SqlValue{""}.is_null() == false);
  REQUIRE(SqlValue{""}.to_display_string() == "");
}
