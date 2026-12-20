#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "dbexplorer/database/sql_value.hpp"

namespace dbexplorer::database {

// Description of one result column.
struct ColumnMeta {
  std::string name;
  // Declared type as reported by sqlite3_column_declared_type(); may be empty
  // for expressions.
  std::string declared_type;
};

// Immutable result of a query: column metadata plus materialised rows.
class ResultSet {
 public:
  ResultSet() = default;
  ResultSet(std::vector<ColumnMeta> columns,
            std::vector<std::vector<SqlValue>> rows);

  [[nodiscard]] const std::vector<ColumnMeta>& columns() const noexcept {
    return columns_;
  }
  [[nodiscard]] std::size_t column_count() const noexcept {
    return columns_.size();
  }
  [[nodiscard]] const std::vector<std::vector<SqlValue>>& rows() const noexcept {
    return rows_;
  }
  [[nodiscard]] std::size_t row_count() const noexcept { return rows_.size(); }
  [[nodiscard]] bool empty() const noexcept { return rows_.empty(); }

  // Row access; `row(i)` is only valid for i < row_count().
  [[nodiscard]] const std::vector<SqlValue>& row(std::size_t index) const noexcept {
    return rows_[index];
  }

 private:
  std::vector<ColumnMeta> columns_;
  std::vector<std::vector<SqlValue>> rows_;
};

}  // namespace dbexplorer::database
