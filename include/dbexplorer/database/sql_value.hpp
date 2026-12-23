#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace dbexplorer::database {

// The five SQLite storage classes, mapped onto C++ alternatives.
enum class SqlType { Null, Integer, Real, Text, Blob };

// Backend independent representation of a single column value.
// A default constructed SqlValue is SQL NULL, which the UI renders distinctly
// from an empty string.
class SqlValue {
 public:
  using Storage =
      std::variant<std::monostate, std::int64_t, double, std::string,
                   std::vector<std::uint8_t>>;

  SqlValue() = default;
  SqlValue(std::int64_t value);
  SqlValue(int value);
  SqlValue(double value);
  SqlValue(std::string value);
  SqlValue(std::string_view value);
  SqlValue(const char* value);
  SqlValue(std::vector<std::uint8_t> value);

  [[nodiscard]] bool is_null() const noexcept;
  [[nodiscard]] SqlType type() const noexcept;

  // Typed accessors. Wrong types are converted where lossless, otherwise the
  // zero value is returned; callers should prefer `type()` when rendering.
  [[nodiscard]] std::optional<std::int64_t> as_integer() const;
  [[nodiscard]] std::optional<double> as_real() const;
  [[nodiscard]] std::optional<std::string> as_text() const;
  [[nodiscard]] const std::vector<std::uint8_t>& as_blob() const;

  // Rendering used by the data grid, exporters and the inspector views.
  [[nodiscard]] std::string to_display_string() const;

  // SQLite stores blobs; the UI shows them as "<BLOB n bytes>".
  [[nodiscard]] std::string blob_description() const;

  const Storage& storage() const noexcept { return storage_; }

 private:
  Storage storage_;
};

// Exact storage-class comparison: same type and same value, byte for byte.
//
// The display string is *not* a serialization (a BLOB renders as
// "<BLOB n bytes>", a REAL is rounded), so anything that has to know whether a
// stored value really changed compares the values themselves.
[[nodiscard]] bool operator==(const SqlValue& left, const SqlValue& right);

}  // namespace dbexplorer::database
