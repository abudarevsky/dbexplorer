// Deterministic fault injection for the export path.
//
// Every test here refuses one filesystem operation through the seams in
// transfer_faults.hpp and asserts what the service actually did: the bytes at
// the target, whether anything was published, whether the descriptors were
// closed, and whether the owned temporary was removed or reported with its
// exact path. Nothing waits on a sleep and nothing depends on a full disk.
#include <dirent.h>

#include <cerrno>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "catch_amalgamated.hpp"
#include "test_fixture.hpp"

#include "dbexplorer/database/database.hpp"
#include "dbexplorer/services/export_service.hpp"
#include "dbexplorer/services/table_data_service.hpp"
#include "dbexplorer/services/transfer_faults.hpp"

namespace {

using dbexplorer::services::TransferFault;
using dbexplorer::services::TransferFaultSeams;

std::string read_file(const std::filesystem::path& path) {
  std::ifstream input{path};
  return std::string{std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{}};
}

// The temporary files this writer leaves in `directory`, if any.
std::vector<std::filesystem::path> temporary_files(const std::filesystem::path& directory) {
  std::vector<std::filesystem::path> found;
  std::error_code code;
  for (const auto& entry : std::filesystem::directory_iterator{directory, code}) {
    if (entry.path().filename().string().find(".dbexplorer-tmp-") != std::string::npos) {
      found.push_back(entry.path());
    }
  }
  return found;
}

// How many descriptors this process holds. `-1` when the platform exposes no
// descriptor directory, in which case the descriptor assertions are skipped
// rather than silently passing.
int open_descriptors() {
  int count = -1;
  if (::DIR* directory = ::opendir("/dev/fd")) {
    count = 0;
    while (::readdir(directory) != nullptr) ++count;
    ::closedir(directory);
  }
  return count;
}

dbexplorer::services::PageResult three_rows(dbexplorer::database::Database& database) {
  database.execute("CREATE TABLE IF NOT EXISTS t (id INTEGER PRIMARY KEY, v TEXT)");
  database.execute("DELETE FROM t");
  database.execute("INSERT INTO t (v) VALUES ('first'), ('second'), ('third')");
  dbexplorer::services::PageRequest request;
  request.table = "t";
  return dbexplorer::services::TableDataService{database}.fetch_page(request);
}

// Writes `precious` into the target so a test can prove it survived.
void write_precious(const std::filesystem::path& target) {
  std::ofstream output{target};
  output << "precious\n";
}

}  // namespace

TEST_CASE("Fault injection: fdopen failure removes the temporary it created",
          "[fault][export]") {
  const dbexplorer_test::TempDir directory{"dbexplorer_fault_fdopen"};
  const auto target = directory.file("out.csv");
  write_precious(target);
  dbexplorer_test::TempDatabase database{"fault_fdopen"};
  const auto page = three_rows(database.get());
  dbexplorer::services::ExportService service{database.get()};

  // The descriptor the temporary was created with is the interesting resource:
  // a failure here must not leave the file behind either.
  std::vector<std::string> attached;
  TransferFaultSeams seams{[&attached](TransferFault point, const std::string& path, int& error) {
    if (point != TransferFault::AttachStream) return false;
    attached.push_back(path);
    error = ENOSPC;
    return true;
  }};

  const int descriptors_before = open_descriptors();
  dbexplorer::services::ExportOptions options;
  options.overwrite_existing = true;
  options.faults = &seams;
  const auto result = service.write_csv(page, target, options);

  REQUIRE(attached.size() == 1);
  REQUIRE(result.failed());
  REQUIRE_FALSE(result.published);
  // Removal worked here, so nothing is claimed to be left behind.
  REQUIRE_FALSE(result.cleanup_failed);
  REQUIRE(read_file(target) == "precious\n");
  REQUIRE_FALSE(std::filesystem::exists(attached[0]));
  REQUIRE(temporary_files(directory.path()).empty());
  if (descriptors_before >= 0) REQUIRE(open_descriptors() == descriptors_before);
  REQUIRE(result.warnings.front().find("Cannot write to") != std::string::npos);
}

TEST_CASE("Fault injection: write failure removes the temporary and leaves the target",
          "[fault][export]") {
  const dbexplorer_test::TempDir directory{"dbexplorer_fault_write"};
  const auto target = directory.file("out.csv");
  write_precious(target);
  dbexplorer_test::TempDatabase database{"fault_write"};
  const auto page = three_rows(database.get());
  dbexplorer::services::ExportService service{database.get()};

  std::vector<std::string> written;
  TransferFaultSeams seams{[&written](TransferFault point, const std::string& path, int& error) {
    if (point != TransferFault::Write) return false;
    written.push_back(path);
    error = ENOSPC;
    return true;
  }};

  const int descriptors_before = open_descriptors();
  dbexplorer::services::ExportOptions options;
  options.overwrite_existing = true;
  options.faults = &seams;
  const auto result = service.write_csv(page, target, options);

  REQUIRE(written.size() == 1);
  REQUIRE(result.failed());
  REQUIRE_FALSE(result.published);
  REQUIRE_FALSE(result.cleanup_failed);
  REQUIRE(read_file(target) == "precious\n");
  REQUIRE_FALSE(std::filesystem::exists(written[0]));
  REQUIRE(temporary_files(directory.path()).empty());
  if (descriptors_before >= 0) REQUIRE(open_descriptors() == descriptors_before);
  REQUIRE(result.warnings.front().find("Writing") != std::string::npos);
}

TEST_CASE("Fault injection: flush failure removes the temporary and leaves the target",
          "[fault][export]") {
  const dbexplorer_test::TempDir directory{"dbexplorer_fault_flush"};
  const auto target = directory.file("out.csv");
  write_precious(target);
  dbexplorer_test::TempDatabase database{"fault_flush"};
  const auto page = three_rows(database.get());
  dbexplorer::services::ExportService service{database.get()};

  std::vector<std::string> flushed;
  TransferFaultSeams seams{[&flushed](TransferFault point, const std::string& path, int& error) {
    if (point != TransferFault::Flush) return false;
    flushed.push_back(path);
    error = EIO;
    return true;
  }};

  dbexplorer::services::ExportOptions options;
  options.overwrite_existing = true;
  options.faults = &seams;
  const auto result = service.write_csv(page, target, options);

  REQUIRE(flushed.size() == 1);
  REQUIRE(result.failed());
  REQUIRE_FALSE(result.published);
  REQUIRE_FALSE(result.cleanup_failed);
  REQUIRE(read_file(target) == "precious\n");
  REQUIRE_FALSE(std::filesystem::exists(flushed[0]));
  REQUIRE(temporary_files(directory.path()).empty());
  REQUIRE(result.warnings.front().find("Flushing") != std::string::npos);
}

TEST_CASE("Fault injection: close failure removes the temporary and leaves the target",
          "[fault][export]") {
  const dbexplorer_test::TempDir directory{"dbexplorer_fault_close"};
  const auto target = directory.file("out.csv");
  write_precious(target);
  dbexplorer_test::TempDatabase database{"fault_close"};
  const auto page = three_rows(database.get());
  dbexplorer::services::ExportService service{database.get()};

  std::vector<std::string> closed;
  TransferFaultSeams seams{[&closed](TransferFault point, const std::string& path, int& error) {
    if (point != TransferFault::Close) return false;
    closed.push_back(path);
    error = EIO;
    return true;
  }};

  const int descriptors_before = open_descriptors();
  dbexplorer::services::ExportOptions options;
  options.overwrite_existing = true;
  options.faults = &seams;
  const auto result = service.write_csv(page, target, options);

  REQUIRE(closed.size() == 1);
  REQUIRE(result.failed());
  REQUIRE_FALSE(result.published);
  REQUIRE_FALSE(result.cleanup_failed);
  REQUIRE(read_file(target) == "precious\n");
  REQUIRE_FALSE(std::filesystem::exists(closed[0]));
  REQUIRE(temporary_files(directory.path()).empty());
  // The refused close still gave the descriptor back.
  if (descriptors_before >= 0) REQUIRE(open_descriptors() == descriptors_before);
  REQUIRE(result.warnings.front().find("Closing") != std::string::npos);
}

TEST_CASE("Fault injection: publication failure leaves the target untouched",
          "[fault][export]") {
  const dbexplorer_test::TempDir directory{"dbexplorer_fault_publish"};
  const auto target = directory.file("out.csv");
  dbexplorer_test::TempDatabase database{"fault_publish"};
  const auto page = three_rows(database.get());
  dbexplorer::services::ExportService service{database.get()};

  std::vector<std::string> published;
  TransferFaultSeams seams{
      [&published](TransferFault point, const std::string& path, int& error) {
        if (point != TransferFault::Publish) return false;
        published.push_back(path);
        error = EACCES;
        return true;
      }};

  dbexplorer::services::ExportOptions options;
  options.faults = &seams;  // no overwrite: publication links
  const auto result = service.write_csv(page, target, options);

  REQUIRE(published.size() == 1);
  REQUIRE(result.failed());
  REQUIRE_FALSE(result.published);
  REQUIRE_FALSE(result.cleanup_failed);
  REQUIRE_FALSE(std::filesystem::exists(target));
  REQUIRE(temporary_files(directory.path()).empty());
  REQUIRE(result.warnings.front().find("Publishing") != std::string::npos);
}

TEST_CASE("Fault injection: a refused cleanup after publication is reported truthfully",
          "[fault][export]") {
  const dbexplorer_test::TempDir directory{"dbexplorer_fault_cleanup_pub"};
  const auto target = directory.file("out.csv");
  dbexplorer_test::TempDatabase database{"fault_cleanup_pub"};
  const auto page = three_rows(database.get());
  dbexplorer::services::ExportService service{database.get()};

  std::vector<std::string> cleaned;
  TransferFaultSeams seams{[&cleaned](TransferFault point, const std::string& path, int& error) {
    if (point != TransferFault::Cleanup) return false;
    cleaned.push_back(path);
    error = EACCES;
    return true;
  }};

  dbexplorer::services::ExportOptions options;
  options.faults = &seams;
  const auto result = service.write_csv(page, target, options);

  // The export *is* there. Saying "nothing was written" would be false, and
  // deleting the published file to hide the leftover would destroy the output.
  REQUIRE(result.published);
  REQUIRE(result.rows == 3);
  REQUIRE(cleaned.size() == 1);
  REQUIRE(result.cleanup_failed);
  REQUIRE(result.retained_temporary == cleaned[0]);
  REQUIRE(std::filesystem::exists(result.retained_temporary));
  REQUIRE(read_file(target).find("first") != std::string::npos);
  REQUIRE(read_file(target).find("third") != std::string::npos);
  // And the report says both facts, with the exact retained path.
  REQUIRE(result.failed());
  const std::string joined = [&result] {
    std::string text;
    for (const auto& warning : result.warnings) text += warning + "\n";
    return text;
  }();
  REQUIRE(joined.find(result.retained_temporary.string()) != std::string::npos);
  REQUIRE(joined.find("could not be removed") != std::string::npos);
  REQUIRE(joined.find("nothing was written") == std::string::npos);

  std::error_code code;
  std::filesystem::remove(result.retained_temporary, code);
}

TEST_CASE("Fault injection: a refused cleanup on the failure path names the retained file",
          "[fault][export]") {
  const dbexplorer_test::TempDir directory{"dbexplorer_fault_cleanup_err"};
  const auto target = directory.file("out.csv");
  write_precious(target);
  dbexplorer_test::TempDatabase database{"fault_cleanup_err"};
  const auto page = three_rows(database.get());
  dbexplorer::services::ExportService service{database.get()};

  std::vector<std::string> failed_paths;
  std::vector<std::string> retained;
  TransferFaultSeams seams{[&failed_paths, &retained](TransferFault point,
                                                      const std::string& path,
                                                      int& error) {
    if (point == TransferFault::Write) {
      failed_paths.push_back(path);
      error = ENOSPC;
      return true;
    }
    if (point == TransferFault::Cleanup) {
      retained.push_back(path);
      error = EACCES;
      return true;
    }
    return false;
  }};

  dbexplorer::services::ExportOptions options;
  options.overwrite_existing = true;
  options.faults = &seams;
  const auto result = service.write_csv(page, target, options);

  REQUIRE(failed_paths.size() == 1);
  REQUIRE(retained.size() == 1);
  REQUIRE_FALSE(result.published);
  REQUIRE(read_file(target) == "precious\n");
  // Removal was refused, so the report names the file that is still there
  // instead of promising a clean directory.
  REQUIRE(result.cleanup_failed);
  REQUIRE(result.retained_temporary == retained[0]);
  REQUIRE(std::filesystem::exists(result.retained_temporary));
  const std::string joined = [&result] {
    std::string text;
    for (const auto& warning : result.warnings) text += warning + "\n";
    return text;
  }();
  REQUIRE(joined.find(result.retained_temporary.string()) != std::string::npos);
  REQUIRE(joined.find("nothing was published") != std::string::npos);

  std::error_code code;
  std::filesystem::remove(result.retained_temporary, code);
}

TEST_CASE("Fault injection: an inert seam still publishes and leaves no debris",
          "[fault][export]") {
  // The control: the seams are installed and refuse nothing, so this proves the
  // injection points themselves are not what makes the tests above pass.
  const dbexplorer_test::TempDir directory{"dbexplorer_fault_control"};
  const auto target = directory.file("out.csv");
  dbexplorer_test::TempDatabase database{"fault_control"};
  const auto page = three_rows(database.get());
  dbexplorer::services::ExportService service{database.get()};

  TransferFaultSeams seams{[](TransferFault, const std::string&, int& error) {
    error = 0;
    return false;
  }};
  dbexplorer::services::ExportOptions options;
  options.faults = &seams;
  const auto result = service.write_csv(page, target, options);

  REQUIRE(result.warnings.empty());
  REQUIRE(result.published);
  REQUIRE_FALSE(result.cleanup_failed);
  REQUIRE(read_file(target).find("third") != std::string::npos);
  REQUIRE(temporary_files(directory.path()).empty());
}
