#include <algorithm>
#include <filesystem>
#include <fstream>

#include "catch_amalgamated.hpp"
#include "test_fixture.hpp"

#include "dbexplorer/services/query_history.hpp"

TEST_CASE("History persists across instances", "[history]") {
  const auto path = dbexplorer_test::FileGuard{
      dbexplorer_test::unique_temp_path("dbexplorer_history.json")};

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
  const auto path = dbexplorer_test::FileGuard{
      dbexplorer_test::unique_temp_path("dbexplorer_history_dup.json")};
  dbexplorer::services::QueryHistory history{path};
  history.append("SELECT 1");
  history.append("SELECT 1");
  history.append("   ");  // ignored
  REQUIRE(history.entries().size() == 1);
  std::filesystem::remove(path);
}

TEST_CASE("A broken history file is kept for recovery", "[history]") {
  const auto path = dbexplorer_test::FileGuard{
      dbexplorer_test::unique_temp_path("dbexplorer_history_broken.json")};
  {
    std::ofstream output{path.path()};
    output << "{ not json";
  }
  dbexplorer::services::QueryHistory history{path};
  history.load();
  REQUIRE(history.entries().empty());
  // The unreadable file is reported and moved aside rather than deleted.
  REQUIRE_FALSE(history.last_error().empty());
  REQUIRE(history.last_error().find("not valid JSON") != std::string::npos);
  REQUIRE(std::filesystem::exists(path.path().string() + ".corrupt"));
  std::error_code code;
  std::filesystem::remove(path.path().string() + ".corrupt", code);
}

TEST_CASE("A failed save is reported and leaves the old file alone", "[history]") {
  const dbexplorer_test::TempDir directory{"dbexplorer_history_dir"};
  // A regular file in place of the parent directory: the write must fail no
  // matter which user runs the tests.
  const auto blocker = directory.file("not_a_directory");
  {
    std::ofstream output{blocker};
    output << "blocker";
  }
  const auto target = blocker / "history.json";

  dbexplorer::services::QueryHistory history{target};
  history.load();
  history.append("SELECT 1");
  REQUIRE(history.entries().size() == 1);
  // The statement is still in memory, so the database stays usable.
  REQUIRE(history.entries().back().sql == "SELECT 1");
  REQUIRE_FALSE(history.last_error().empty());
  REQUIRE_FALSE(std::filesystem::exists(target));
}

TEST_CASE("Entries written by another instance are merged in", "[history][concurrent]") {
  const auto path = dbexplorer_test::FileGuard{
      dbexplorer_test::unique_temp_path("dbexplorer_history_two_instances.json")};

  dbexplorer::services::QueryHistory first{path};
  first.load();
  first.append("SELECT first");

  // A second instance writes its own statement afterwards.
  dbexplorer::services::QueryHistory second{path};
  second.load();
  second.append("SELECT second");

  // The first instance now saves; the second instance's statement must survive.
  first.append("SELECT third");
  REQUIRE(first.last_error().empty());

  dbexplorer::services::QueryHistory reload{path};
  reload.load();
  REQUIRE(reload.entries().size() == 3);
  REQUIRE(reload.entries().back().sql == "SELECT third");
  const bool kept_second =
      std::any_of(reload.entries().begin(), reload.entries().end(),
                  [](const dbexplorer::services::HistoryEntry& entry) {
                    return entry.sql == "SELECT second";
                  });
  REQUIRE(kept_second);
}

TEST_CASE("No temporary history files are left behind", "[history]") {
  const auto path = dbexplorer_test::FileGuard{
      dbexplorer_test::unique_temp_path("dbexplorer_history_atomic.json")};
  dbexplorer::services::QueryHistory history{path};
  history.load();
  history.append("SELECT 1");
  REQUIRE(history.save());

  int temporaries = 0;
  for (const auto& entry : std::filesystem::directory_iterator{path.path().parent_path()}) {
    const auto name = entry.path().filename().string();
    if (name.find(".tmp-") != std::string::npos) ++temporaries;
  }
  REQUIRE(temporaries == 0);
}
