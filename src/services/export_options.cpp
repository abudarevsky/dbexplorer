#include "dbexplorer/services/export_options.hpp"

#include <system_error>

namespace dbexplorer::services {

namespace {

// True when both paths name the same file, following symlinks and comparing
// inodes for hard links. A missing file only compares as text.
bool same_file(const std::filesystem::path& a, const std::filesystem::path& b) {
  std::error_code code;
  if (std::filesystem::equivalent(a, b, code)) return !code;
  const auto left = std::filesystem::weakly_canonical(a, code);
  if (code) return false;
  const auto right = std::filesystem::weakly_canonical(b, code);
  return !code && left == right;
}

}  // namespace

TargetCheck check_export_target(const std::filesystem::path& target,
                                const std::filesystem::path& database,
                                const ExportOptions& options) {
  TargetCheck check;
  std::error_code exists_code;
  const bool exists = std::filesystem::exists(target, exists_code);
  check.exists = exists && !exists_code;

  if (options.protect_database_files && !database.empty()) {
    // The database file and every sidecar SQLite may create next to it.
    std::vector<std::filesystem::path> guards{database};
    for (const char* suffix : {"-journal", "-wal", "-shm", "-journal-journal"}) {
      guards.push_back(database.string() + suffix);
    }
    for (const auto& guard : guards) {
      if (same_file(target, guard)) {
        check.reason = "The export target is the open database file (" + guard.filename().string() +
                       "); choose a different file";
        return check;
      }
    }
  }

  for (const auto& guard : options.protected_paths) {
    if (same_file(target, guard)) {
      check.reason = "The export target is a protected file";
      return check;
    }
  }

  if (check.exists && !options.overwrite_existing) {
    check.reason = "The file already exists; confirm to overwrite it";
    return check;
  }

  check.ok = true;
  return check;
}

}  // namespace dbexplorer::services
