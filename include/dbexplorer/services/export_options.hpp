#pragma once

#include <memory>

#include "dbexplorer/services/cancellation.hpp"

#include <filesystem>
#include <string>
#include <vector>

namespace dbexplorer::services {

// How an export is allowed to touch the filesystem.
//
// Exports write user visible files, and the database itself is such a file, so
// the checks below happen before a single byte is written.
struct ExportOptions {
  // Refuse to replace an existing file unless this is set. The UI asks for
  // confirmation first and only then sets it.
  bool overwrite_existing = false;

  // Refuse any target that resolves to the same file as the open database or
  // one of its sidecar files (journal, WAL, SHM), including through a symlink
  // or hard link. On by default: exporting over the database destroys data that
  // no confirmation dialog could undo.
  bool protect_database_files = true;

  // Checked between rows. An export that is cancelled keeps the header and the
  // rows written so far and reports the cut, because a half-written file is a
  // fact the user needs to see rather than something to hide.
  std::shared_ptr<CancellationToken> cancellation = make_cancellation_token();

  // Extra paths that must never be overwritten (reserved for callers that know
  // about other important files).
  std::vector<std::filesystem::path> protected_paths;
};

// The result of validating an export target.
struct TargetCheck {
  bool ok = false;
  // Why the target was refused, empty when the check passed.
  std::string reason;
  // True when the file exists and the caller may confirm an overwrite.
  bool exists = false;
};

// Checks an export target against the database it would destroy.
[[nodiscard]] TargetCheck check_export_target(const std::filesystem::path& target,
                                              const std::filesystem::path& database,
                                              const ExportOptions& options);

}  // namespace dbexplorer::services
