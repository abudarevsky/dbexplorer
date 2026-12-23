#include <sys/stat.h>

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>

#include <nlohmann/json.hpp>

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
  const auto recovered = path.path().string() + ".corrupt-1";
  REQUIRE(std::filesystem::exists(recovered));
  std::error_code code;
  std::filesystem::remove(recovered, code);
  std::filesystem::remove(path.path().string() + ".lock", code);
}

TEST_CASE("Each recovery copy keeps its own name", "[history]") {
  const auto path = dbexplorer_test::FileGuard{
      dbexplorer_test::unique_temp_path("dbexplorer_history_recovery.json")};
  std::error_code code;

  for (int round = 1; round <= 2; ++round) {
    {
      std::ofstream output{path.path()};
      output << "{ broken " << round;
    }
    dbexplorer::services::QueryHistory history{path};
    history.load();
    const auto recovered = path.path().string() + ".corrupt-" + std::to_string(round);
    REQUIRE(std::filesystem::exists(recovered));
    REQUIRE(std::filesystem::file_size(recovered) > 0);
  }
  // Both originals are still there: the second recovery did not replace the first.
  REQUIRE(std::filesystem::exists(path.path().string() + ".corrupt-1"));
  REQUIRE(std::filesystem::exists(path.path().string() + ".corrupt-2"));
  std::filesystem::remove(path.path().string() + ".corrupt-1", code);
  std::filesystem::remove(path.path().string() + ".corrupt-2", code);
  std::filesystem::remove(path.path().string() + ".lock", code);
}

TEST_CASE("Concurrent instances all keep their statements", "[history][concurrent]") {
  const dbexplorer_test::FileGuard guard{
      dbexplorer_test::unique_temp_path("dbexplorer_history_threads.json")};
  const auto path = guard.path();
  std::error_code code;
  std::filesystem::remove(path, code);

  // Eight instances in one process write at the same time. Each one holds the lock
  // across its read-merge-write, so no instance replaces another's file. This is an
  // in-process check only: the lock between two real processes is pinned by the
  // `[history][process]` cases further down, which start separate executables and
  // synchronize them with FIFO barriers.
  constexpr int kWriters = 8;
  std::vector<std::thread> writers;
  writers.reserve(kWriters);
  for (int i = 0; i < kWriters; ++i) {
    writers.emplace_back([path, i] {
      dbexplorer::services::QueryHistory history{path};
      history.load();
      history.append("SELECT writer-" + std::to_string(i));
    });
  }
  for (auto& writer : writers) writer.join();

  dbexplorer::services::QueryHistory reload{path};
  reload.load();
  REQUIRE(reload.entries().size() == kWriters);
  for (int i = 0; i < kWriters; ++i) {
    const auto needle = "SELECT writer-" + std::to_string(i);
    const bool kept = std::any_of(reload.entries().begin(), reload.entries().end(),
                                  [&](const dbexplorer::services::HistoryEntry& entry) {
                                    return entry.sql == needle;
                                  });
    INFO("missing " << needle);
    REQUIRE(kept);
  }
  std::filesystem::remove(path, code);
  std::filesystem::remove(path.string() + ".lock", code);
}

TEST_CASE("An unreadable history file is never overwritten", "[history]") {
  const dbexplorer_test::TempDir directory{"dbexplorer_history_unreadable"};
  const auto path = directory.file("history.json");
  {
    std::ofstream output{path};
    output << "[{\"sql\":\"SELECT kept\"}]";
  }
  const auto mode = std::filesystem::status(path).permissions();
  std::filesystem::permissions(path, std::filesystem::perms::owner_all,
                               std::filesystem::perm_options::remove);

  dbexplorer::services::QueryHistory history{path};
  history.load();
  REQUIRE_FALSE(history.last_error().empty());
  REQUIRE(history.last_error().find("cannot be opened") != std::string::npos);
  // The statement is not lost from memory, but the file was not replaced.
  history.append("SELECT new");
  std::filesystem::permissions(path, mode, std::filesystem::perm_options::replace);
  std::ifstream input{path};
  const std::string contents{std::istreambuf_iterator<char>{input},
                             std::istreambuf_iterator<char>{}};
  REQUIRE(contents.find("SELECT kept") != std::string::npos);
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

  // Scoped to this fixture's own file. The temporary directory is shared, so
  // counting every ".tmp-" in it also counts another test process's in-flight
  // temporary, which this test neither created nor may remove.
  const auto own = path.path().filename().string();
  int temporaries = 0;
  for (const auto& entry : std::filesystem::directory_iterator{path.path().parent_path()}) {
    const auto name = entry.path().filename().string();
    if (name.size() > own.size() && name.compare(0, own.size(), own) == 0 &&
        name.find(".tmp-") != std::string::npos) {
      ++temporaries;
    }
  }
  REQUIRE(temporaries == 0);
}

// --- V05: one fail-closed locked cycle behind every public write ------------
//
// Everything below drives the two public writes (`save` and `append`) through the
// same failure, because they are the two doors to the persistence cycle and a fix
// that only covers one of them is not a fix. Real operating-system failures are
// used where they are reproducible (a lock path occupied by a directory, a file
// whose permissions forbid reading, a corrupt file); the failures that cannot be
// produced reliably — a refused rename, a refused lock, a disk that will not take
// the bytes, an interrupted write — go through the opt-in seams in
// history_faults.hpp. Every case ends in one of three outcomes: the original
// bytes are still there, a verified recovery copy holds them, or nothing was
// published and the statement is still in memory.

namespace {

using dbexplorer::services::HistoryFault;
using dbexplorer::services::HistoryFaultAction;
using dbexplorer::services::QueryHistory;
using dbexplorer::services::QueryHistoryFaultSeams;

std::string read_file(const std::filesystem::path& path) {
  std::ifstream input{path};
  return std::string{std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{}};
}

bool file_exists(const std::filesystem::path& path) {
  std::error_code code;
  return std::filesystem::exists(path, code);
}

// Runs one of the two public writes. `append` selects `append()`, otherwise
// `save()`.
bool public_write(QueryHistory& history, bool append, const std::string& sql) {
  return append ? history.append(sql) : history.save();
}

const char* public_write_name(bool append) { return append ? "append()" : "save()"; }

// The temporary files this writer leaves beside `path`, if any.
std::vector<std::string> stray_temporaries(const std::filesystem::path& path) {
  std::vector<std::string> found;
  const auto prefix = path.filename().string() + ".tmp-";
  std::error_code code;
  for (const auto& entry : std::filesystem::directory_iterator{path.parent_path(), code}) {
    const auto name = entry.path().filename().string();
    if (name.size() > prefix.size() && name.compare(0, prefix.size(), prefix) == 0) {
      found.push_back(name);
    }
  }
  return found;
}

// Occupies `<history>.corrupt-1` .. `<history>.corrupt-<count>` with empty files,
// so the recovery search has to work around them instead of stopping.
void occupy_recovery_names(const std::filesystem::path& path, int count) {
  for (int attempt = 1; attempt <= count; ++attempt) {
    std::ofstream output{path.string() + ".corrupt-" + std::to_string(attempt)};
    output << "occupied " << attempt;
  }
}

// True when a non-blocking exclusive lock can be taken on the lock file, which is
// how these tests prove the cycle handed the lock back.
bool lock_file_is_free(const std::filesystem::path& history) {
  const int fd = ::open((history.string() + ".lock").c_str(), O_RDWR | O_CLOEXEC);
  if (fd < 0) return false;
  const bool free = ::flock(fd, LOCK_EX | LOCK_NB) == 0;
  ::flock(fd, LOCK_UN);
  ::close(fd);
  return free;
}

int open_descriptors() {
  int count = -1;
  if (::DIR* directory = ::opendir("/dev/fd")) {
    count = 0;
    while (::readdir(directory) != nullptr) ++count;
    ::closedir(directory);
  }
  return count;
}

}  // namespace

TEST_CASE("A stale instance's save keeps what another instance wrote", "[history]") {
  const auto path = dbexplorer_test::FileGuard{
      dbexplorer_test::unique_temp_path("dbexplorer_history_stale.json")};

  QueryHistory first{path};
  first.load();
  first.append("SELECT first");

  QueryHistory second{path};
  second.load();

  // The first instance writes again; the second one is now stale.
  first.append("SELECT second");

  // The stale instance saves. It must read the disk under the lock and merge, not
  // replace the file with the copy it loaded earlier.
  REQUIRE(second.save());

  QueryHistory reload{path};
  reload.load();
  REQUIRE(reload.entries().size() == 2);
  const bool kept = std::any_of(reload.entries().begin(), reload.entries().end(),
                                [](const dbexplorer::services::HistoryEntry& entry) {
                                  return entry.sql == "SELECT second";
                                });
  INFO("the stale save dropped the statement written after it loaded");
  REQUIRE(kept);
}

TEST_CASE("A file corrupted after load is recovered by save, not overwritten",
          "[history]") {
  const auto path = dbexplorer_test::FileGuard{
      dbexplorer_test::unique_temp_path("dbexplorer_history_corrupt_after_load.json")};
  {
    std::ofstream output{path.path()};
    output << "[{\"sql\":\"SELECT kept\",\"timestamp\":\"2026-01-01T00:00:00\"}]";
  }
  QueryHistory history{path};
  history.load();
  REQUIRE(history.last_error().empty());

  // Something corrupts the file while this instance is running.
  {
    std::ofstream output{path.path()};
    output << "{ destroyed by another process";
  }

  REQUIRE(history.save());
  // The broken file is kept for recovery under its own name, and the new file is
  // written over the old name.
  const auto recovered = path.path().string() + ".corrupt-1";
  REQUIRE(file_exists(recovered));
  REQUIRE(read_file(recovered) == "{ destroyed by another process");
  REQUIRE_FALSE(history.last_error().empty());
  REQUIRE(history.last_error().find(recovered) != std::string::npos);
  QueryHistory reload{path};
  reload.load();
  REQUIRE(reload.entries().size() == 1);
  REQUIRE(reload.entries().front().sql == "SELECT kept");
}

TEST_CASE("Recovery works past a thousand occupied recovery names", "[history]") {
  for (const bool append : {false, true}) {
    const dbexplorer_test::TempDir directory{"dbexplorer_history_occupied_names"};
    const auto path = directory.file("history.json");
    {
      std::ofstream output{path};
      output << "[{\"sql\":\"SELECT kept\",\"timestamp\":\"2026-01-01T00:00:00\"}]";
    }
    QueryHistory writer{path};
    writer.load();
    REQUIRE(writer.last_error().empty());

    // The first thousand recovery names are taken by someone else, and the file
    // itself is corrupted afterwards, so the write has to recover it.
    occupy_recovery_names(path, 1000);
    {
      std::ofstream output{path};
      output << "{ corrupted after the first thousand names";
    }

    REQUIRE(public_write(writer, append, "SELECT after the occupied names"));

    const auto recovered = path.string() + ".corrupt-1001";
    INFO("recovery stopped at the round thousand for " << public_write_name(append));
    REQUIRE(file_exists(recovered));
    REQUIRE(read_file(recovered) == "{ corrupted after the first thousand names");
    REQUIRE_FALSE(writer.last_error().empty());

    QueryHistory reload{path};
    reload.load();
    REQUIRE(reload.entries().size() == (append ? 2u : 1u));
    REQUIRE(reload.entries().back().sql ==
            (append ? "SELECT after the occupied names" : "SELECT kept"));
  }
}

TEST_CASE("An unreadable history file is never replaced by save", "[history]") {
  const dbexplorer_test::TempDir directory{"dbexplorer_history_unreadable_save"};
  const auto path = directory.file("history.json");
  {
    std::ofstream output{path};
    output << "[{\"sql\":\"SELECT kept\"}]";
  }
  const auto mode = std::filesystem::status(path).permissions();
  std::filesystem::permissions(path, std::filesystem::perms::owner_all,
                               std::filesystem::perm_options::remove);

  QueryHistory history{path};
  history.load();
  REQUIRE_FALSE(history.last_error().empty());
  history.append("SELECT new");
  REQUIRE_FALSE(history.save());
  // The statement survives in memory for this session.
  REQUIRE(history.entries().size() == 1);
  REQUIRE(history.entries().front().sql == "SELECT new");

  std::filesystem::permissions(path, mode, std::filesystem::perm_options::replace);
  REQUIRE(read_file(path).find("SELECT kept") != std::string::npos);
}

TEST_CASE("A lock path that cannot be opened refuses every public write", "[history]") {
  const dbexplorer_test::TempDir directory{"dbexplorer_history_lock_directory"};
  const auto path = directory.file("history.json");
  // A directory in place of the lock file: the lock can never be taken, whatever
  // user runs the tests.
  std::filesystem::create_directories(path.string() + ".lock");

  QueryHistory history{path};
  REQUIRE_FALSE(history.save());
  REQUIRE_FALSE(history.append("SELECT kept in memory"));
  REQUIRE(history.entries().size() == 1);
  REQUIRE(history.entries().front().sql == "SELECT kept in memory");
  REQUIRE_FALSE(history.last_error().empty());
  // No publication happened without the lock.
  REQUIRE_FALSE(file_exists(path));
}

TEST_CASE("A successful recovery notice survives the next write", "[history]") {
  const auto path = dbexplorer_test::FileGuard{
      dbexplorer_test::unique_temp_path("dbexplorer_history_notice.json")};
  {
    std::ofstream output{path.path()};
    output << "[{\"sql\":\"SELECT kept\",\"timestamp\":\"2026-01-01T00:00:00\"}]";
  }
  QueryHistory history{path};
  history.load();
  {
    std::ofstream output{path.path()};
    output << "{ corrupted mid session";
  }

  REQUIRE(history.append("SELECT appended"));
  // The recovery is reported, not silent.
  REQUIRE_FALSE(history.last_error().empty());
  REQUIRE(history.last_error().find("corrupt-1") != std::string::npos);
  REQUIRE(history.recovered_this_session());

  // A later successful write must not swallow the notice: the user still needs to
  // know where the old file went.
  REQUIRE(history.save());
  REQUIRE_FALSE(history.last_error().empty());
  REQUIRE(history.last_error().find("corrupt-1") != std::string::npos);
}
// --- the failures the operating system cannot be asked for ------------------

namespace {

// A seam that performs `action` at `point` and lets everything else through.
QueryHistoryFaultSeams seams_failing_at(HistoryFault point,
                                        HistoryFaultAction action = HistoryFaultAction::Refuse) {
  QueryHistoryFaultSeams seams;
  seams.decide = [point, action](HistoryFault candidate, const std::string&, int& error) {
    if (candidate != point) return HistoryFaultAction::Pass;
    error = EACCES;
    return action;
  };
  return seams;
}

std::vector<std::string> statements_of(const QueryHistory& history) {
  std::vector<std::string> found;
  for (const auto& entry : history.entries()) found.push_back(entry.sql);
  return found;
}

// Runs one public write that must publish nothing, and checks the whole refusal
// contract: no publication, the bytes that were there still there, the statements
// of the session still in memory and a reason reported.
void require_refused_write(QueryHistory& history, bool append, const std::string& statement,
                           const std::vector<std::string>& expected_entries,
                           const std::filesystem::path& original = {},
                           const std::string& original_bytes = {}) {
  INFO("public write " << public_write_name(append));
  REQUIRE_FALSE(public_write(history, append, statement));
  REQUIRE(statements_of(history) == expected_entries);
  REQUIRE_FALSE(history.last_error().empty());
  if (!original.empty()) {
    REQUIRE(read_file(original) == original_bytes);
  }
}

// The statements an instance holds after loading `published` and then running one
// public write that is refused.
std::vector<std::string> after_load_then_write(bool append, const std::string& statement) {
  std::vector<std::string> expected{"SELECT published"};
  if (append) expected.push_back(statement);
  return expected;
}

}  // namespace

TEST_CASE("An actual quarantine refusal leaves the original in place", "[history]") {
  for (const bool append : {false, true}) {
    const dbexplorer_test::TempDir directory{"dbexplorer_history_unwritable_directory"};
    const auto path = directory.file("history.json");
    {
      std::ofstream output{path};
      output << "[{\"sql\":\"SELECT published\",\"timestamp\":\"2026-01-01T00:00:00\"}]";
    }
    QueryHistory history{path};
    history.load();
    REQUIRE(statements_of(history) == std::vector<std::string>{"SELECT published"});

    // The lock file exists first, so the cycle can take the lock, and then the
    // directory loses its write permission: a recovery rename inside it cannot
    // succeed, whatever user runs the tests.
    {
      std::ofstream lock{path.string() + ".lock"};
      lock << "";
    }
    const auto mode = std::filesystem::status(directory.path()).permissions();
    std::filesystem::permissions(directory.path(), std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::remove);
    {
      std::ofstream output{path};
      output << "{ corrupted while the directory was read-only";
    }

    require_refused_write(history, append, "SELECT kept for this session",
                          after_load_then_write(append, "SELECT kept for this session"), path,
                          "{ corrupted while the directory was read-only");
    // The refusal is the recovery rename itself: the cycle read the file, found
    // it unusable, could not move it aside, and published nothing. It is not a
    // lock failure and not a missing file.
    REQUIRE(history.last_error().find("not valid JSON") != std::string::npos);
    REQUIRE(history.last_error().find(".corrupt-1") != std::string::npos);
    REQUIRE(history.last_error().find("lock") == std::string::npos);
    REQUIRE_FALSE(file_exists(path.string() + ".corrupt-1"));
    REQUIRE_FALSE(history.recovered_this_session());

    std::filesystem::permissions(directory.path(), mode, std::filesystem::perm_options::replace);
  }
}

TEST_CASE("Fault injection: a refused lock publishes nothing and keeps the statement",
          "[history][fault]") {
  for (const HistoryFault point : {HistoryFault::LockOpen, HistoryFault::LockAcquire}) {
    const dbexplorer_test::TempDir directory{"dbexplorer_history_lock_fault"};
    const auto path = directory.file("history.json");
    const auto seams = seams_failing_at(point);
    const int before = open_descriptors();

    for (const bool append : {false, true}) {
      QueryHistory history{path, &seams};
      require_refused_write(history, append, "SELECT not written",
                            append ? std::vector<std::string>{"SELECT not written"}
                                   : std::vector<std::string>{});
    }

    // The lock was never taken, so nothing was published. A refused acquisition
    // may have created the lock file, but it must not be holding it.
    REQUIRE_FALSE(file_exists(path));
    if (file_exists(path.string() + ".lock")) REQUIRE(lock_file_is_free(path));
    const int after = open_descriptors();
    if (before >= 0 && after >= 0) {
      INFO("a refused lock left a descriptor open");
      REQUIRE(after == before);
    }
  }
}

TEST_CASE("Fault injection: a refused recovery rename leaves the original in place",
          "[history][fault]") {
  for (const bool append : {false, true}) {
    const dbexplorer_test::TempDir directory{"dbexplorer_history_recovery_fault"};
    const auto path = directory.file("history.json");
    const std::string original_bytes = "{ the file that could not be recovered";
    {
      std::ofstream output{path};
      output << original_bytes;
    }
    const auto seams = seams_failing_at(HistoryFault::RecoveryRename);
    QueryHistory history{path, &seams};
    history.load();

    require_refused_write(history, append, "SELECT kept for this session",
                          append ? std::vector<std::string>{"SELECT kept for this session"}
                                 : std::vector<std::string>{},
                          path, original_bytes);
    // No recovery copy was made and the unrecovered original was not replaced.
    REQUIRE_FALSE(file_exists(path.string() + ".corrupt-1"));
    REQUIRE_FALSE(history.recovered_this_session());
    REQUIRE(history.last_error().find("recovery-rename") != std::string::npos);
  }
}

TEST_CASE("Fault injection: a refused write leaves the published file untouched",
          "[history][fault]") {
  for (const HistoryFault point : {HistoryFault::TemporaryOpen, HistoryFault::Write,
                                   HistoryFault::Flush, HistoryFault::Close,
                                   HistoryFault::Publish}) {
    const dbexplorer_test::TempDir directory{"dbexplorer_history_write_fault"};
    const auto path = directory.file("history.json");
    const std::string original_bytes =
        "[{\"sql\":\"SELECT published\",\"timestamp\":\"2026-01-01T00:00:00\"}]\n";
    {
      std::ofstream output{path};
      output << original_bytes;
    }
    const auto seams = seams_failing_at(point);
    QueryHistory history{path, &seams};
    history.load();
    REQUIRE(statements_of(history) == std::vector<std::string>{"SELECT published"});

    for (const bool append : {false, true}) {
      require_refused_write(history, append, "SELECT not published",
                            after_load_then_write(append, "SELECT not published"), path,
                            original_bytes);
    }
    // A refused step published nothing and left no temporary behind.
    REQUIRE(stray_temporaries(path).empty());
  }
}

TEST_CASE("Fault injection: an interrupted write releases the lock and the file",
          "[history][fault]") {
  for (const HistoryFault point : {HistoryFault::Write, HistoryFault::Publish}) {
    const dbexplorer_test::TempDir directory{"dbexplorer_history_interrupt"};
    const auto path = directory.file("history.json");
    const std::string original_bytes =
        "[{\"sql\":\"SELECT published\",\"timestamp\":\"2026-01-01T00:00:00\"}]\n";
    {
      std::ofstream output{path};
      output << original_bytes;
    }
    const auto seams = seams_failing_at(point, HistoryFaultAction::Interrupt);
    QueryHistory history{path, &seams};
    history.load();

    for (const bool append : {false, true}) {
      require_refused_write(history, append, "SELECT interrupted",
                            after_load_then_write(append, "SELECT interrupted"), path,
                            original_bytes);
      REQUIRE(history.last_error().find("interrupted") != std::string::npos);
    }
    REQUIRE(stray_temporaries(path).empty());
    // The lock came back even though the write unwound.
    REQUIRE(lock_file_is_free(path));
  }
}

TEST_CASE("Fault injection: a refused cleanup after a failed write names the file",
          "[history][fault]") {
  const dbexplorer_test::TempDir directory{"dbexplorer_history_cleanup_fault"};
  const auto path = directory.file("history.json");
  const std::string original_bytes =
      "[{\"sql\":\"SELECT published\",\"timestamp\":\"2026-01-01T00:00:00\"}]\n";
  {
    std::ofstream output{path};
    output << original_bytes;
  }
  // Publication is refused and so is the removal of the temporary: the writer
  // cannot make the debris disappear, so it has to say where it is.
  QueryHistoryFaultSeams seams;
  seams.decide = [](HistoryFault point, const std::string&, int& error) {
    if (point == HistoryFault::Publish || point == HistoryFault::Cleanup) {
      error = EACCES;
      return HistoryFaultAction::Refuse;
    }
    return HistoryFaultAction::Pass;
  };
  QueryHistory history{path, &seams};
  history.load();

  require_refused_write(history, true, "SELECT not published",
                        after_load_then_write(true, "SELECT not published"), path,
                        original_bytes);
  const auto temporaries = stray_temporaries(path);
  INFO("the retained temporary should be named in the report");
  REQUIRE(temporaries.size() == 1);
  REQUIRE(history.last_error().find(temporaries.front()) != std::string::npos);
}

// --- interprocess coverage (T10) -------------------------------------------
//
// The lock is only interesting between processes: `flock()` on the sibling lock
// file is what stops two instances of the application from publishing over each
// other. Threads in one process would not prove that, and a fixed sleep would
// only guess at the overlap. These cases start the real helper executable
// (`tests/history_process_helper.cpp`, target `dbexplorer_history_writer`) twice
// and synchronize the two processes with FIFO barriers: each one reports that it
// is ready, then blocks until the parent releases its gate. Every wait is bounded
// and every child is killed and reaped, including when a REQUIRE fails.

namespace {

// Timeouts in milliseconds. They are generous relative to the work (a handful of
// appends on a small file) so a loaded machine does not fail the test, and short
// enough that CTest still reports a hung barrier as a failure.
constexpr int kHelperStartupTimeoutMs = 20000;
constexpr int kHelperExitTimeoutMs = 30000;
constexpr int kSecondBoundaryTimeoutMs = 3000;

// Location of the helper executable. CMake compiles it into the test binary so the
// test never has to guess; the environment variable overrides it for a manual run.
std::string process_helper_path() {
  if (const char* override_path = std::getenv("DBEXPLORER_HISTORY_HELPER")) {
    if (*override_path != '\0') return override_path;
  }
#ifdef DBEXPLORER_HISTORY_PROCESS_HELPER
  return DBEXPLORER_HISTORY_PROCESS_HELPER;
#else
  return {};
#endif
}

// One child process of the test, reaped on every path. Its destructor kills and
// waits for it, so an assertion failure in the middle of the case cannot leave a
// process writing the history file behind.
class Process {
 public:
  Process() = default;
  Process(const Process&) = delete;
  Process& operator=(const Process&) = delete;
  ~Process() { terminate(); }

  // Forks and execs `helper`. Returns false when the fork or the exec failed;
  // nothing is left behind either way.
  bool start(const std::string& helper, const std::vector<std::string>& arguments,
             const std::filesystem::path& home) {
    if (pid_ >= 0) return false;
    std::vector<std::string> full;
    full.reserve(arguments.size() + 1);
    full.push_back(helper);
    for (const auto& argument : arguments) full.push_back(argument);
    std::vector<char*> argv;
    argv.reserve(full.size() + 1);
    for (auto& argument : full) argv.push_back(argument.data());
    argv.push_back(nullptr);

    const ::pid_t child = ::fork();
    if (child < 0) return false;
    if (child == 0) {
      // The child gets a disposable HOME: the history path is given explicitly,
      // and nothing in here may reach the real user home.
      ::setenv("HOME", home.string().c_str(), 1);
      ::execv(helper.c_str(), argv.data());
      ::_exit(127);  // exec failed: the parent sees a non-zero status
    }
    pid_ = child;
    return true;
  }

  // Waits up to `timeout_ms` for the child to exit and returns true when it did;
  // `status` then holds its `waitpid()` status. A child still running at the
  // deadline is killed and reaped here, so the caller never leaves it behind.
  bool wait(int timeout_ms, int& status) {
    if (pid_ < 0) return false;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (true) {
      const ::pid_t finished = ::waitpid(pid_, &status, WNOHANG);
      if (finished == pid_) {
        pid_ = -1;
        return true;
      }
      if (finished < 0) {
        pid_ = -1;
        return false;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        terminate();
        return false;
      }
      // Polling for the child's exit: bounded, and it reports a hang as a
      // failure instead of blocking the test process.
      ::usleep(2000);
    }
  }

  void terminate() {
    if (pid_ < 0) return;
    ::kill(pid_, SIGKILL);
    int status = 0;
    while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
    }
    pid_ = -1;
  }

  [[nodiscard]] ::pid_t pid() const noexcept { return pid_; }

 private:
  ::pid_t pid_ = -1;
};

bool make_fifo(const std::filesystem::path& path) {
  std::error_code code;
  if (std::filesystem::exists(path, code)) return true;
  return ::mkfifo(path.c_str(), 0644) == 0;
}

int milliseconds_until(const std::chrono::steady_clock::time_point& deadline) {
  const auto remaining =
      std::chrono::duration_cast<std::chrono::milliseconds>(deadline -
                                                           std::chrono::steady_clock::now())
          .count();
  return remaining > 0 ? static_cast<int>(remaining) : 0;
}

// Reads the child's readiness line from its FIFO, bounded by `timeout_ms`. A
// child that never starts fails the case instead of hanging the run.
bool wait_for_ready(const std::filesystem::path& fifo, int timeout_ms, std::string& line) {
  const int descriptor = ::open(fifo.c_str(), O_RDONLY | O_NONBLOCK);
  if (descriptor < 0) return false;
  struct DescriptorOwner {
    int descriptor;
    ~DescriptorOwner() { ::close(descriptor); }
  } owner{descriptor};

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (true) {
    ::pollfd watch{descriptor, POLLIN, 0};
    const int events = ::poll(&watch, 1, milliseconds_until(deadline));
    if (events < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (events == 0) return false;  // the child never reported readiness
    char buffer[256];
    const ssize_t count = ::read(descriptor, buffer, sizeof(buffer));
    if (count > 0) {
      line.append(buffer, static_cast<std::size_t>(count));
      if (line.find('\n') != std::string::npos) return true;
      continue;
    }
    if (count == 0) return !line.empty();  // the child closed without reporting
    if (errno == EINTR || errno == EAGAIN) continue;
    return false;
  }
}

// Releases one child through its gate FIFO. Opening it for write only succeeds
// once the child is really waiting there, so a child that already died is
// reported instead of silently skipped; the search is bounded.
bool release_gate(const std::filesystem::path& fifo, int timeout_ms) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (true) {
    const int descriptor = ::open(fifo.c_str(), O_WRONLY | O_NONBLOCK);
    if (descriptor >= 0) {
      const char released = 'g';
      const ssize_t written = ::write(descriptor, &released, 1);
      ::close(descriptor);
      return written == 1;
    }
    if (errno != ENXIO) return false;
    if (std::chrono::steady_clock::now() >= deadline) return false;
    ::usleep(2000);
  }
}

// Waits (bounded) until the wall clock has moved to the next second, so two
// processes' statements really carry different timestamps. This observes the
// clock rather than sleeping for a guessed amount of time.
bool wait_for_next_second(int timeout_ms) {
  const std::time_t before = ::time(nullptr);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (::time(nullptr) == before) {
    if (std::chrono::steady_clock::now() >= deadline) return false;
    ::usleep(2000);
  }
  return true;
}

// What a helper process reported after it finished.
struct WorkerReport {
  bool present = false;
  bool ok = false;
  bool recovered = false;
  std::size_t entries = 0;
  std::string error;
};

WorkerReport read_worker_report(const std::filesystem::path& path) {
  WorkerReport report;
  std::ifstream input{path};
  if (!input) return report;
  report.present = true;
  std::string line;
  while (std::getline(input, line)) {
    const auto separator = line.find('=');
    if (separator == std::string::npos) continue;
    const std::string key = line.substr(0, separator);
    const std::string value = line.substr(separator + 1);
    if (key == "ok") report.ok = value == "1";
    if (key == "recovered") report.recovered = value == "1";
    if (key == "error") report.error = value;
    if (key == "entries") {
      report.entries = static_cast<std::size_t>(std::strtoull(value.c_str(), nullptr, 10));
    }
  }
  return report;
}

// One statement as the history file records it.
struct StoredStatement {
  std::string sql;
  std::string timestamp;
};

// The statements a history file holds, in file order. Returns false when the file
// cannot be read or is not the document this format writes, so a caller that is
// only polling (a file mid-publication, say) never turns a missing file into a
// swallowed test failure.
bool read_stored_history(const std::filesystem::path& path,
                         std::vector<StoredStatement>& stored) {
  stored.clear();
  nlohmann::json document;
  try {
    std::ifstream input{path};
    if (!input) return false;
    input >> document;
  } catch (const nlohmann::json::exception&) {
    return false;
  }
  if (!document.is_array()) return false;
  for (const auto& item : document) {
    if (!item.is_object()) return false;
    StoredStatement statement;
    if (item.contains("sql") && item["sql"].is_string()) {
      statement.sql = item["sql"].get<std::string>();
    }
    if (item.contains("timestamp") && item["timestamp"].is_string()) {
      statement.timestamp = item["timestamp"].get<std::string>();
    }
    stored.push_back(statement);
  }
  return true;
}

std::size_t count_statements(const std::vector<StoredStatement>& stored,
                             const std::string& sql) {
  return static_cast<std::size_t>(std::count_if(
      stored.begin(), stored.end(),
      [&](const StoredStatement& entry) { return entry.sql == sql; }));
}

bool holds_statement(const std::vector<StoredStatement>& stored, const std::string& sql) {
  return count_statements(stored, sql) == 1;
}

std::string exit_description(int status) {
  if (!WIFEXITED(status)) return "the process did not exit normally";
  return "exit status " + std::to_string(WEXITSTATUS(status));
}

// Starts one helper and returns its argument list, so a case can build both
// children the same way.
std::vector<std::string> helper_arguments(const std::filesystem::path& history,
                                          const std::filesystem::path& ready,
                                          const std::filesystem::path& gate,
                                          const std::filesystem::path& report,
                                          const std::string& label, int statements,
                                          bool shared, bool load_first) {
  std::vector<std::string> arguments{
      "--history",  history.string(), "--ready",    ready.string(),  "--gate",
      gate.string(), "--report",      report.string(), "--label",   label,
      "--statements", std::to_string(statements)};
  if (shared) arguments.push_back("--shared");
  if (load_first) arguments.push_back("--load-first");
  return arguments;
}

// Everything one scenario needs: a directory, the history file, the four barrier
// FIFOs and the two report files.
struct ProcessScenario {
  dbexplorer_test::TempDir directory{"dbexplorer_history_process"};
  std::filesystem::path history = directory.file("history.json");
  std::filesystem::path ready_first = directory.file("ready-first");
  std::filesystem::path ready_second = directory.file("ready-second");
  std::filesystem::path gate_first = directory.file("gate-first");
  std::filesystem::path gate_second = directory.file("gate-second");
  std::filesystem::path report_first = directory.file("report-first.txt");
  std::filesystem::path report_second = directory.file("report-second.txt");
  std::string helper = process_helper_path();

  bool barriers_ready() const {
    return make_fifo(ready_first) && make_fifo(ready_second) && make_fifo(gate_first) &&
           make_fifo(gate_second);
  }
};

}  // namespace

TEST_CASE("Two independent processes append and save the same history at once",
          "[history][process]") {
  ProcessScenario scenario;
  INFO("process helper: " + scenario.helper);
  REQUIRE_FALSE(scenario.helper.empty());
  REQUIRE(std::filesystem::exists(scenario.helper));
  REQUIRE(scenario.barriers_ready());

  // 90 statements each plus the one they share: both writers' entries stay under
  // the documented cap, so every one of them must survive the overlap.
  Process first;
  Process second;
  REQUIRE(first.start(scenario.helper,
                      helper_arguments(scenario.history, scenario.ready_first,
                                       scenario.gate_first, scenario.report_first, "alpha", 90,
                                       true, false),
                      scenario.directory.path()));
  REQUIRE(second.start(scenario.helper,
                       helper_arguments(scenario.history, scenario.ready_second,
                                        scenario.gate_second, scenario.report_second, "beta", 90,
                                        true, false),
                       scenario.directory.path()));

  std::string line;
  REQUIRE(wait_for_ready(scenario.ready_first, kHelperStartupTimeoutMs, line));
  REQUIRE(wait_for_ready(scenario.ready_second, kHelperStartupTimeoutMs, line));
  // Both are blocked on their gate: releasing them together is what makes the two
  // processes contend for the same file inside the same second.
  REQUIRE(release_gate(scenario.gate_first, kHelperStartupTimeoutMs));
  REQUIRE(release_gate(scenario.gate_second, kHelperStartupTimeoutMs));

  int status = 0;
  REQUIRE(first.wait(kHelperExitTimeoutMs, status));
  INFO("first process: " + exit_description(status));
  REQUIRE(WIFEXITED(status));
  REQUIRE(WEXITSTATUS(status) == 0);
  REQUIRE(second.wait(kHelperExitTimeoutMs, status));
  INFO("second process: " + exit_description(status));
  REQUIRE(WIFEXITED(status));
  REQUIRE(WEXITSTATUS(status) == 0);

  const auto first_report = read_worker_report(scenario.report_first);
  const auto second_report = read_worker_report(scenario.report_second);
  INFO("first report error: " + first_report.error);
  INFO("second report error: " + second_report.error);
  REQUIRE(first_report.present);
  REQUIRE(second_report.present);
  REQUIRE(first_report.ok);
  REQUIRE(second_report.ok);
  REQUIRE(first_report.error.empty());
  REQUIRE(second_report.error.empty());

  std::vector<StoredStatement> stored;
  REQUIRE(read_stored_history(scenario.history, stored));
  INFO("stored statements: " + std::to_string(stored.size()));
  // Neither writer lost the other's statements to the lock it took and released.
  REQUIRE(holds_statement(stored, "SELECT shared statement"));
  REQUIRE(count_statements(stored, "SELECT shared statement") == 1);
  for (int index = 0; index < 90; ++index) {
    REQUIRE(holds_statement(stored, "SELECT alpha statement " + std::to_string(index)));
    REQUIRE(holds_statement(stored, "SELECT beta statement " + std::to_string(index)));
  }
  REQUIRE(stored.size() == 181);
  // The cap is a ceiling, not a target: two writers must never push past it.
  REQUIRE(stored.size() <= QueryHistory::kMaxEntries);

  // A clean cycle leaves no debris beside the published file.
  REQUIRE(stray_temporaries(scenario.history).empty());
  REQUIRE_FALSE(file_exists(scenario.history.string() + ".corrupt-1"));
}

TEST_CASE("A statement recorded in a later second wins its place", "[history][process]") {
  ProcessScenario scenario;
  INFO("process helper: " + scenario.helper);
  REQUIRE_FALSE(scenario.helper.empty());
  REQUIRE(std::filesystem::exists(scenario.helper));
  REQUIRE(scenario.barriers_ready());

  // `alpha` writes three statements and stops; `beta` writes only the statement
  // they share, after the clock has moved on.
  Process alpha;
  Process beta;
  REQUIRE(alpha.start(scenario.helper,
                      helper_arguments(scenario.history, scenario.ready_first,
                                       scenario.gate_first, scenario.report_first, "alpha", 3,
                                       false, false),
                      scenario.directory.path()));
  REQUIRE(beta.start(scenario.helper,
                     helper_arguments(scenario.history, scenario.ready_second,
                                      scenario.gate_second, scenario.report_second, "beta", 0,
                                      true, false),
                     scenario.directory.path()));

  std::string line;
  REQUIRE(wait_for_ready(scenario.ready_first, kHelperStartupTimeoutMs, line));
  REQUIRE(wait_for_ready(scenario.ready_second, kHelperStartupTimeoutMs, line));
  REQUIRE(release_gate(scenario.gate_first, kHelperStartupTimeoutMs));

  int status = 0;
  REQUIRE(alpha.wait(kHelperExitTimeoutMs, status));
  INFO("alpha process: " + exit_description(status));
  REQUIRE(WIFEXITED(status));
  REQUIRE(WEXITSTATUS(status) == 0);

  // The barrier keeps `beta` parked, so the later second is observed rather than
  // assumed: its statement really carries a newer timestamp.
  REQUIRE(wait_for_next_second(kSecondBoundaryTimeoutMs));
  REQUIRE(release_gate(scenario.gate_second, kHelperStartupTimeoutMs));
  REQUIRE(beta.wait(kHelperExitTimeoutMs, status));
  INFO("beta process: " + exit_description(status));
  REQUIRE(WIFEXITED(status));
  REQUIRE(WEXITSTATUS(status) == 0);

  std::vector<StoredStatement> stored;
  REQUIRE(read_stored_history(scenario.history, stored));
  for (int index = 0; index < 3; ++index) {
    REQUIRE(holds_statement(stored, "SELECT alpha statement " + std::to_string(index)));
  }
  // The repeated statement is recorded once, and the later occurrence is the one
  // that stays, last in the file.
  REQUIRE(count_statements(stored, "SELECT shared statement") == 1);
  REQUIRE_FALSE(stored.empty());
  REQUIRE(stored.back().sql == "SELECT shared statement");
  std::string newest;
  for (const auto& entry : stored) newest = std::max(newest, entry.timestamp);
  REQUIRE(stored.back().timestamp == newest);
  REQUIRE(stored.back().timestamp > stored.front().timestamp);
}

TEST_CASE("A stale instance's save keeps the statements of the newer process",
          "[history][process]") {
  ProcessScenario scenario;
  INFO("process helper: " + scenario.helper);
  REQUIRE_FALSE(scenario.helper.empty());
  REQUIRE(std::filesystem::exists(scenario.helper));
  REQUIRE(scenario.barriers_ready());

  // `stale` loads the (then empty) history and parks; `fresh` publishes five
  // statements; only then is the stale instance released to save.
  Process stale;
  Process fresh;
  REQUIRE(stale.start(scenario.helper,
                      helper_arguments(scenario.history, scenario.ready_first,
                                       scenario.gate_first, scenario.report_first, "stale", 2,
                                       false, true),
                      scenario.directory.path()));
  REQUIRE(fresh.start(scenario.helper,
                      helper_arguments(scenario.history, scenario.ready_second,
                                       scenario.gate_second, scenario.report_second, "fresh", 5,
                                       false, false),
                      scenario.directory.path()));

  std::string line;
  REQUIRE(wait_for_ready(scenario.ready_first, kHelperStartupTimeoutMs, line));
  REQUIRE(wait_for_ready(scenario.ready_second, kHelperStartupTimeoutMs, line));
  REQUIRE(release_gate(scenario.gate_second, kHelperStartupTimeoutMs));

  int status = 0;
  REQUIRE(fresh.wait(kHelperExitTimeoutMs, status));
  INFO("fresh process: " + exit_description(status));
  REQUIRE(WIFEXITED(status));
  REQUIRE(WEXITSTATUS(status) == 0);
  const auto fresh_report = read_worker_report(scenario.report_second);
  REQUIRE(fresh_report.present);
  REQUIRE(fresh_report.ok);

  REQUIRE(release_gate(scenario.gate_first, kHelperStartupTimeoutMs));
  REQUIRE(stale.wait(kHelperExitTimeoutMs, status));
  INFO("stale process: " + exit_description(status));
  REQUIRE(WIFEXITED(status));
  REQUIRE(WEXITSTATUS(status) == 0);

  std::vector<StoredStatement> stored;
  REQUIRE(read_stored_history(scenario.history, stored));
  // The stale instance read the disk inside the lock before publishing, so the
  // newer process's statements are merged in rather than replaced.
  for (int index = 0; index < 5; ++index) {
    REQUIRE(holds_statement(stored, "SELECT fresh statement " + std::to_string(index)));
  }
  for (int index = 0; index < 2; ++index) {
    REQUIRE(holds_statement(stored, "SELECT stale statement " + std::to_string(index)));
  }
  REQUIRE(stored.size() == 7);
}

TEST_CASE("A stale instance recovers a file another process corrupted",
          "[history][process]") {
  ProcessScenario scenario;
  INFO("process helper: " + scenario.helper);
  REQUIRE_FALSE(scenario.helper.empty());
  REQUIRE(std::filesystem::exists(scenario.helper));
  REQUIRE(scenario.barriers_ready());

  Process stale;
  Process fresh;
  REQUIRE(stale.start(scenario.helper,
                      helper_arguments(scenario.history, scenario.ready_first,
                                       scenario.gate_first, scenario.report_first, "stale", 1,
                                       false, true),
                      scenario.directory.path()));
  REQUIRE(fresh.start(scenario.helper,
                      helper_arguments(scenario.history, scenario.ready_second,
                                       scenario.gate_second, scenario.report_second, "fresh", 3,
                                       false, false),
                      scenario.directory.path()));

  std::string line;
  REQUIRE(wait_for_ready(scenario.ready_first, kHelperStartupTimeoutMs, line));
  REQUIRE(wait_for_ready(scenario.ready_second, kHelperStartupTimeoutMs, line));
  REQUIRE(release_gate(scenario.gate_second, kHelperStartupTimeoutMs));

  int status = 0;
  REQUIRE(fresh.wait(kHelperExitTimeoutMs, status));
  REQUIRE(WIFEXITED(status));
  REQUIRE(WEXITSTATUS(status) == 0);

  // Another process mangles the published file while the stale instance is parked.
  const std::string corrupted = "{ destroyed between the processes";
  {
    std::ofstream output{scenario.history, std::ios::binary | std::ios::trunc};
    output << corrupted;
  }

  REQUIRE(release_gate(scenario.gate_first, kHelperStartupTimeoutMs));
  REQUIRE(stale.wait(kHelperExitTimeoutMs, status));
  INFO("stale process: " + exit_description(status));
  REQUIRE(WIFEXITED(status));
  REQUIRE(WEXITSTATUS(status) == 0);

  const auto report = read_worker_report(scenario.report_first);
  INFO("stale report error: " + report.error);
  REQUIRE(report.present);
  REQUIRE(report.ok);
  REQUIRE(report.recovered);
  REQUIRE(report.error.find("corrupt-1") != std::string::npos);

  const auto recovered = scenario.history.string() + ".corrupt-1";
  REQUIRE(file_exists(recovered));
  REQUIRE(read_file(recovered) == corrupted);
  std::vector<StoredStatement> stored;
  REQUIRE(read_stored_history(scenario.history, stored));
  REQUIRE(holds_statement(stored, "SELECT stale statement 0"));
}

namespace {

// Arguments of the lock holder: it takes the exclusive lock, reports that it holds
// it and waits to be released.
std::vector<std::string> holder_arguments(const std::filesystem::path& history,
                                          const std::filesystem::path& ready,
                                          const std::filesystem::path& gate,
                                          const std::filesystem::path& report) {
  return {"--history", history.string(),  "--ready", ready.string(), "--gate",
          gate.string(), "--report",      report.string(), "--label", "holder",
          "--hold"};
}

// True while `statement` is absent from the history file, polled until
// `timeout_ms` has passed. It returns as soon as the statement shows up, so the
// caller can tell "still blocked" from "finished early".
bool statement_stays_absent(const std::filesystem::path& history,
                            const std::string& statement, int timeout_ms) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    std::error_code code;
    if (std::filesystem::exists(history, code)) {
      // A file that is mid-publication is not the statement yet; keep polling.
      std::vector<StoredStatement> stored;
      if (read_stored_history(history, stored) && holds_statement(stored, statement)) {
        return false;
      }
    }
    ::usleep(2000);
  }
  return true;
}

}  // namespace

TEST_CASE("One process waits for the lock another process holds", "[history][process]") {
  ProcessScenario scenario;
  INFO("process helper: " + scenario.helper);
  REQUIRE_FALSE(scenario.helper.empty());
  REQUIRE(std::filesystem::exists(scenario.helper));
  REQUIRE(scenario.barriers_ready());

  // The holder takes the exclusive lock on the history file and keeps it. Until it
  // is released, no other process may publish — that is the whole point of the
  // lock, and the only way to show it between real processes.
  Process holder;
  REQUIRE(holder.start(scenario.helper,
                       holder_arguments(scenario.history, scenario.ready_first,
                                        scenario.gate_first, scenario.report_first),
                       scenario.directory.path()));
  std::string line;
  REQUIRE(wait_for_ready(scenario.ready_first, kHelperStartupTimeoutMs, line));

  Process writer;
  // The writer does not wait at a gate: it reports readiness and goes straight for
  // the lock the holder is keeping.
  auto writer_args = helper_arguments(scenario.history, scenario.ready_second,
                                      scenario.gate_second, scenario.report_second, "writer", 1,
                                      false, false);
  writer_args.push_back("--no-gate");
  REQUIRE(writer.start(scenario.helper, writer_args, scenario.directory.path()));
  REQUIRE(wait_for_ready(scenario.ready_second, kHelperStartupTimeoutMs, line));

  // Nothing may be published while the lock is held: the writer is waiting, not
  // writing over the other process.
  REQUIRE(statement_stays_absent(scenario.history, "SELECT writer statement 0", 2000));

  // Releasing the holder gives the writer the lock, and its statement lands.
  REQUIRE(release_gate(scenario.gate_first, kHelperStartupTimeoutMs));
  int status = 0;
  REQUIRE(holder.wait(kHelperExitTimeoutMs, status));
  INFO("holder process: " + exit_description(status));
  REQUIRE(WIFEXITED(status));
  REQUIRE(WEXITSTATUS(status) == 0);

  REQUIRE(writer.wait(kHelperExitTimeoutMs, status));
  INFO("writer process: " + exit_description(status));
  REQUIRE(WIFEXITED(status));
  REQUIRE(WEXITSTATUS(status) == 0);
  const auto report = read_worker_report(scenario.report_second);
  INFO("writer report error: " + report.error);
  REQUIRE(report.present);
  REQUIRE(report.ok);
  std::vector<StoredStatement> written;
  REQUIRE(read_stored_history(scenario.history, written));
  REQUIRE(holds_statement(written, "SELECT writer statement 0"));
}
