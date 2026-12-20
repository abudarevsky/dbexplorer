#include <filesystem>
#include <fstream>

#include "catch_amalgamated.hpp"

#include "dbexplorer/services/query_history.hpp"

TEST_CASE("History persists across instances", "[history]") {
  const auto path = std::filesystem::temp_directory_path() / "dbexplorer_history.json";
  std::filesystem::remove(path);

  {
    dbexplorer::services::QueryHistory history{path};
    history.append("SELECT 1");
    history.append("SELECT 2");
  }
  {
    dbexplorer::services::QueryHistory history{path};
    history.load();
    REQUIRE(history.entries().size() == 2);
    REQUIRE(history.entries().back().sql == "SELECT 2");
    REQUIRE_FALSE(history.entries().back().timestamp.empty());
  }
  std::filesystem::remove(path);
}

TEST_CASE("Repeated statements are not duplicated", "[history]") {
  const auto path = std::filesystem::temp_directory_path() / "dbexplorer_history_dup.json";
  std::filesystem::remove(path);
  dbexplorer::services::QueryHistory history{path};
  history.append("SELECT 1");
  history.append("SELECT 1");
  history.append("   ");  // ignored
  REQUIRE(history.entries().size() == 1);
  std::filesystem::remove(path);
}

TEST_CASE("A broken history file is ignored", "[history]") {
  const auto path = std::filesystem::temp_directory_path() / "dbexplorer_history_broken.json";
  {
    std::ofstream output{path};
    output << "{ not json";
  }
  dbexplorer::services::QueryHistory history{path};
  history.load();
  REQUIRE(history.entries().empty());
  std::filesystem::remove(path);
}
