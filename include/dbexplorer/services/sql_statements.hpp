#pragma once

#include <string>
#include <vector>

namespace dbexplorer::services {

// Splits a SQL script into individual statements on top level semicolons.
// String literals ("...", '...', [..], `..`), line comments (--), block
// comments (/* */) and doubled quote escapes are respected, so a semicolon
// inside a literal never ends a statement.
[[nodiscard]] std::vector<std::string> split_sql_statements(std::string_view sql);

// Trims whitespace from both ends.
[[nodiscard]] std::string trim_whitespace(std::string_view text);

}  // namespace dbexplorer::services
