#include "dbexplorer/services/sql_statements.hpp"

namespace dbexplorer::services {

std::string trim_whitespace(std::string_view text) {
  const auto first = text.find_first_not_of(" \t\r\n\v\f");
  if (first == std::string_view::npos) return {};
  const auto last = text.find_last_not_of(" \t\r\n\v\f");
  return std::string{text.substr(first, last - first + 1)};
}

}  // namespace dbexplorer::services
