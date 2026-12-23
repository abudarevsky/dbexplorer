#include "dbexplorer/database/sql_value.hpp"

#include <cmath>
#include <cstdint>
#include <limits>
#include <sstream>

namespace dbexplorer::database {

SqlValue::SqlValue(std::int64_t value) : storage_(value) {}
SqlValue::SqlValue(int value) : storage_(static_cast<std::int64_t>(value)) {}
SqlValue::SqlValue(double value) : storage_(value) {}
SqlValue::SqlValue(std::string value) : storage_(std::move(value)) {}
SqlValue::SqlValue(std::string_view value) : storage_(std::string{value}) {}
SqlValue::SqlValue(const char* value)
    : storage_(value ? std::string{value} : std::string{}) {}
SqlValue::SqlValue(std::vector<std::uint8_t> value)
    : storage_(std::move(value)) {
}

bool SqlValue::is_null() const noexcept {
  return std::holds_alternative<std::monostate>(storage_);
}

SqlType SqlValue::type() const noexcept {
  return static_cast<SqlType>(storage_.index());
}

std::optional<std::int64_t> SqlValue::as_integer() const {
  if (const auto* value = std::get_if<std::int64_t>(&storage_)) return *value;
  if (const auto* value = std::get_if<double>(&storage_)) {
    // Casting a non-finite or out-of-range double to an integer is undefined
    // behaviour, so those values are reported as "not an integer" instead.
    //
    // The upper bound cannot be written as `double(INT64_MAX)`: INT64_MAX is not
    // representable as a double, so it rounds up to exactly 2^63, and a `>` test
    // against that lets 2^63 through into a cast that is out of range. 2^63 is
    // written out instead, as an exclusive bound. The lower bound is fine as a
    // cast because -2^63 *is* representable.
    const double d = *value;
    if (!std::isfinite(d)) return std::nullopt;
    constexpr double kExclusiveUpperBound = 9223372036854775808.0;  // 2^63
    if (d < static_cast<double>(std::numeric_limits<std::int64_t>::min()) ||
        d >= kExclusiveUpperBound) {
      return std::nullopt;
    }
    if (d != std::floor(d)) return std::nullopt;
    return static_cast<std::int64_t>(d);
  }
  if (const auto* value = std::get_if<std::string>(&storage_)) {
    try {
      std::size_t consumed = 0;
      const long long parsed = std::stoll(*value, &consumed);
      if (consumed == value->size()) return parsed;
    } catch (const std::exception&) {
      return std::nullopt;
    }
  }
  return std::nullopt;
}

std::optional<double> SqlValue::as_real() const {
  if (const auto* value = std::get_if<double>(&storage_)) return *value;
  if (const auto* value = std::get_if<std::int64_t>(&storage_)) {
    return static_cast<double>(*value);
  }
  return std::nullopt;
}

std::optional<std::string> SqlValue::as_text() const {
  if (const auto* value = std::get_if<std::string>(&storage_)) return *value;
  return std::nullopt;
}

const std::vector<std::uint8_t>& SqlValue::as_blob() const {
  static const std::vector<std::uint8_t> kEmpty;
  if (const auto* value = std::get_if<std::vector<std::uint8_t>>(&storage_)) {
    return *value;
  }
  return kEmpty;
}

std::string SqlValue::to_display_string() const {
  switch (type()) {
    case SqlType::Null:
      return "NULL";
    case SqlType::Integer:
      return std::to_string(std::get<std::int64_t>(storage_));
    case SqlType::Real: {
      std::ostringstream out;
      out.precision(12);
      out << std::get<double>(storage_);
      return out.str();
    }
    case SqlType::Text:
      return std::get<std::string>(storage_);
    case SqlType::Blob:
      return blob_description();
  }
  return {};
}

std::string SqlValue::blob_description() const {
  // Display only: the payload is never rewritten, and an empty BLOB keeps its
  // own description instead of looking like NULL.
  return "<BLOB " + std::to_string(as_blob().size()) + " bytes>";
}

}  // namespace dbexplorer::database

namespace dbexplorer::database {

bool operator==(const SqlValue& left, const SqlValue& right) {
  if (left.type() != right.type()) return false;
  switch (left.type()) {
    case SqlType::Null:
      return true;
    case SqlType::Integer:
      return left.as_integer() == right.as_integer();
    case SqlType::Real:
      return left.as_real() == right.as_real();
    case SqlType::Text:
      return left.as_text() == right.as_text();
    case SqlType::Blob:
      return left.as_blob() == right.as_blob();
  }
  return false;
}

}  // namespace dbexplorer::database
