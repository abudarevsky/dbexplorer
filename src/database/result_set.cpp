#include "dbexplorer/database/result_set.hpp"

#include <utility>

namespace dbexplorer::database {

ResultSet::ResultSet(std::vector<ColumnMeta> columns,
                     std::vector<std::vector<SqlValue>> rows)
    : columns_(std::move(columns)), rows_(std::move(rows)) {}

}  // namespace dbexplorer::database
