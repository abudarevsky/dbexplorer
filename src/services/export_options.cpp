#include "dbexplorer/services/export_options.hpp"

#include <unistd.h>

#include <cerrno>
#include <cstring>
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

std::string fault_error_text(int error) {
  if (error == 0) return "the operation was refused";
  return std::string{std::system_category().message(error)};
}

std::vector<std::filesystem::path> export_guard_paths(
    const std::filesystem::path& database, const ExportOptions& options) {
  std::vector<std::filesystem::path> guards = options.protected_paths;
  if (database.empty()) return guards;

  // Both the path as given and the file it resolves to: a symlinked database
  // keeps its sidecars next to the real file, not next to the alias.
  std::vector<std::filesystem::path> roots{database};
  std::error_code code;
  const auto canonical = std::filesystem::weakly_canonical(database, code);
  if (!code && !canonical.empty() && canonical != database) roots.push_back(canonical);

  for (const auto& root : roots) {
    guards.push_back(root);
    for (const char* suffix : {"-journal", "-wal", "-shm", "-journal-journal"}) {
      guards.push_back(root.string() + suffix);
    }
  }
  return guards;
}

PublicationResult publish_output(const std::filesystem::path& temporary,
                                 const std::filesystem::path& target,
                                 const PublicationPolicy& policy) {
  // The same file test the pre-export check uses: hard links and symlinks count.
  auto same = [](const std::filesystem::path& left, const std::filesystem::path& right) {
    std::error_code code;
    if (std::filesystem::equivalent(left, right, code)) return !code;
    const auto left_resolved = std::filesystem::weakly_canonical(left, code);
    if (code) return false;
    const auto right_resolved = std::filesystem::weakly_canonical(right, code);
    return !code && left_resolved == right_resolved;
  };

  PublicationResult result;
  for (const auto& guard : policy.forbidden) {
    if (same(target, guard)) {
      result.outcome = PublicationOutcome::Refused;
      result.message = "Refusing to publish: " + target.filename().string() +
                       " is a file the export must not replace";
      return result;
    }
  }

  if (!policy.overwrite_existing) {
    int fault_error = 0;
    if (transfer_fault_refused(policy.faults, TransferFault::Publish, target.string(),
                               fault_error)) {
      result.outcome = PublicationOutcome::Failed;
      result.message = "Publishing " + target.filename().string() + " failed: " +
                       fault_error_text(fault_error);
      return result;
    }
    if (::link(temporary.c_str(), target.c_str()) == 0) {
      // `link()` adds a name, it does not move one: without this unlink the
      // temporary name would stay in the directory forever, pointing at the same
      // inode as the finished export.
      //
      // If the operating system refuses that removal the export *is* published.
      // Saying "nothing was written" there would be false, and removing the
      // published file to make the mess disappear would destroy the user's
      // output, so the truth is reported: published, plus the file that stayed.
      std::error_code cleanup;
      int cleanup_error = 0;
      if (transfer_fault_refused(policy.faults, TransferFault::Cleanup, temporary.string(),
                                 cleanup_error)) {
        cleanup = std::error_code(cleanup_error, std::generic_category());
      } else {
        std::filesystem::remove(temporary, cleanup);
      }
      if (cleanup) {
        result.outcome = PublicationOutcome::PublishedWithCleanupError;
        result.retained_temporary = temporary;
        result.cleanup_error = cleanup.message();
        result.message = "Published " + target.filename().string() + ", but the temporary " +
                         temporary.string() + " could not be removed: " + cleanup.message();
        return result;
      }
      result.outcome = PublicationOutcome::Published;
      return result;
    }
    if (errno == EEXIST) {
      result.outcome = PublicationOutcome::Refused;
      result.message = "Refusing to overwrite " + target.filename().string() +
                       ": it appeared while the export was running";
      return result;
    }
    result.outcome = PublicationOutcome::Failed;
    result.message = "Publishing " + target.filename().string() + " failed: " +
                     std::string{std::system_category().message(errno)};
    return result;
  }

  int fault_error = 0;
  if (transfer_fault_refused(policy.faults, TransferFault::Publish, target.string(),
                             fault_error)) {
    result.outcome = PublicationOutcome::Failed;
    result.message = "Replacing " + target.filename().string() + " failed: " +
                     fault_error_text(fault_error);
    return result;
  }
  std::error_code code;
  std::filesystem::rename(temporary, target, code);
  if (code) {
    result.outcome = PublicationOutcome::Failed;
    result.message = "Replacing " + target.filename().string() + " failed: " + code.message();
    return result;
  }
  result.outcome = PublicationOutcome::Published;
  return result;
}

TargetCheck check_export_target(const std::filesystem::path& target,
                                const std::filesystem::path& database,
                                const ExportOptions& options) {
  TargetCheck check;
  std::error_code exists_code;
  const bool exists = std::filesystem::exists(target, exists_code);
  check.exists = exists && !exists_code;

  if (options.protect_database_files) {
    const auto guards = export_guard_paths(database, ExportOptions{});
    for (const auto& guard : guards) {
      if (same_file(target, guard)) {
        check.refusal = TargetRefusal::DatabaseFile;
        check.reason = "The export target is the open database file (" +
                       guard.filename().string() + "); choose a different file";
        return check;
      }
    }
  }

  for (const auto& guard : options.protected_paths) {
    if (same_file(target, guard)) {
      check.refusal = TargetRefusal::ProtectedPath;
      check.reason = "The export target is a protected file";
      return check;
    }
  }

  if (check.exists && !options.overwrite_existing) {
    check.refusal = TargetRefusal::Exists;
    check.reason = "The file already exists; confirm to overwrite it";
    return check;
  }

  // Only when the directory is already there. A target whose directory does not
  // exist yet is not refused: the writer creates the directory it needs.
  const auto parent = target.parent_path();
  std::error_code status_code;
  if (!parent.empty() && std::filesystem::is_directory(parent, status_code) && !status_code) {
    if (::access(parent.c_str(), W_OK) != 0) {
      check.refusal = TargetRefusal::Unwritable;
      check.reason = "The directory " + parent.string() +
                     " cannot be written into; choose a different location";
      return check;
    }
  }

  check.ok = true;
  check.refusal = TargetRefusal::None;
  return check;
}

}  // namespace dbexplorer::services
