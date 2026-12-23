#include <cmath>
#include <limits>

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

TEST_CASE("Exact value comparison ignores display rounding", "[sqlvalue]") {
  using dbexplorer::database::SqlValue;
  // The same displayed string can hide different stored values.
  REQUIRE(SqlValue{3.141592653589793} == SqlValue{3.141592653589793});
  REQUIRE_FALSE(SqlValue{3.141592653589793} == SqlValue{3.14159265359});
  REQUIRE(SqlValue{std::string{"a"}} == SqlValue{std::string{"a"}});
  REQUIRE_FALSE(SqlValue{std::int64_t{1}} == SqlValue{std::string{"1"}});
  REQUIRE(SqlValue{} == SqlValue{});
  REQUIRE(SqlValue{std::vector<std::uint8_t>{0, 1, 255}} ==
          SqlValue{std::vector<std::uint8_t>{0, 1, 255}});
  REQUIRE_FALSE(SqlValue{std::vector<std::uint8_t>{0, 1, 255}} ==
                SqlValue{std::vector<std::uint8_t>{0, 1, 254}});
}


TEST_CASE("Only representable doubles become integers", "[sql_value][boundary]") {
  // INT64_MAX is not representable as a double: it rounds up to 2^63, which is
  // one past the largest int64. Comparing against `double(INT64_MAX)` therefore
  // let 2^63 through into a cast that is undefined behaviour.
  constexpr double kTwoTo63 = 9223372036854775808.0;
  REQUIRE_FALSE(SqlValue{std::ldexp(1.0, 63)}.as_integer().has_value());
  REQUIRE_FALSE(SqlValue{kTwoTo63}.as_integer().has_value());
  REQUIRE_FALSE(SqlValue{std::ldexp(1.0, 64)}.as_integer().has_value());
  // Two steps below -2^63: one step of 1024 would round back onto -2^63 itself.
  REQUIRE_FALSE(SqlValue{-kTwoTo63 - 2048.0}.as_integer().has_value());

  // The largest and smallest doubles that *are* int64 values still convert.
  const double largest = std::ldexp(1.0, 63) - 1024.0;  // 2^63 - 2^10
  REQUIRE(SqlValue{largest}.as_integer().value_or(0) == 9223372036854774784LL);
  REQUIRE(SqlValue{-kTwoTo63}.as_integer().value_or(0) ==
          std::numeric_limits<std::int64_t>::min());
  // `double(INT64_MAX)` is 2^63, which is *not* an int64: rejecting it is the
  // whole point of the exclusive bound above.

  // Non-finite values are never integers.
  const double infinity = std::numeric_limits<double>::infinity();
  REQUIRE_FALSE(SqlValue{infinity}.as_integer().has_value());
  REQUIRE_FALSE(SqlValue{-infinity}.as_integer().has_value());
  REQUIRE_FALSE(SqlValue{std::numeric_limits<double>::quiet_NaN()}.as_integer().has_value());
}
