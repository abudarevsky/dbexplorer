#pragma once

#include <string>
#include <string_view>

namespace dbexplorer::services {

// Trims whitespace from both ends.
[[nodiscard]] std::string trim_whitespace(std::string_view text);

}  // namespace dbexplorer::services
