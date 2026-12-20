#include "dbexplorer/database/sql_value.hpp"

#include <sstream>

namespace dbexplorer::database {

namespace {
// Blob payloads larger than this are summarised instead of being rendered.
constexpr std::size_t kBlobPreviewBytes = 32;
}  // namespace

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
    // Only convert when the double has no fractional part.
    const double d = *value;
    if (d == static_cast<double>(static_cast<std::int64_t>(d))) {
      return static_cast<std::int64_t>(d);
    }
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
  const std::size_t size = as_blob().size();
  if (size <= kBlobPreviewBytes) {
    return "<BLOB " + std::to_string(size) + " bytes>";
  }
  return "<BLOB " + std::to_string(size) + " bytes>";
}

}  // namespace dbexplorer::database
