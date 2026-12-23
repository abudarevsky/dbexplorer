#pragma once

#include <memory>

#include "dbexplorer/services/cancellation.hpp"
#include "dbexplorer/services/transfer_faults.hpp"

#include <cstddef>
#include <filesystem>
#include <functional>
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

  // Checked before the first row, between rows, and once more at the last
  // reversible point before publication — the moment the temporary would become
  // the target. A cancelled export therefore publishes nothing: the temporary
  // output is removed and the target keeps whatever it had before, so no file
  // that looks complete but is not is left behind. The result reports how many
  // rows had been written when it stopped.
  //
  // A cancellation that arrives after the publication step is no longer a stop;
  // it is reported as `TransferResult::cancelled_after_publish` with the path of
  // the file that is there.
  std::shared_ptr<CancellationToken> cancellation = make_cancellation_token();

  // Extra paths that must never be overwritten (reserved for callers that know
  // about other important files).
  std::vector<std::filesystem::path> protected_paths;

  // Called after every row the export wrote, with the number of rows written so
  // far. It runs on the exporting thread and may not throw.
  //
  // Its purpose is to make progress observable from outside the loop: the UI
  // uses it to report how far a long export got, and a test can cancel from
  // inside it at an exact row instead of racing a sleep against the export.
  std::function<void(std::size_t rows_written)> on_progress;

  // Opt-in fault injection for the failure paths (see transfer_faults.hpp).
  // Never installed by the application; it stays null in production.
  const TransferFaultSeams* faults = nullptr;
};

// Why a target was refused. The kind decides what the caller may do about it:
// only `Exists` is a question the user can answer, every other kind is a hard
// refusal that no confirmation could make safe.
enum class TargetRefusal {
  // The check passed: nothing was refused.
  None,
  // The target is the open database file, or the same file through a link.
  DatabaseFile,
  // The target is one of the caller's protected paths.
  ProtectedPath,
  // An ordinary file is already there. This is the only refusal that can be
  // turned into an overwrite confirmation.
  Exists,
  // The directory the target lives in cannot be written into.
  Unwritable,
};

// The result of validating an export target.
struct TargetCheck {
  bool ok = false;
  // Why the target was refused, empty when the check passed.
  std::string reason;
  // True when the file exists and the caller may confirm an overwrite.
  bool exists = false;
  // What kind of refusal this was. `Exists` is the only one a confirmation may
  // resolve; `None` means the check passed.
  TargetRefusal refusal = TargetRefusal::None;

  // True when the refusal is an ordinary existing destination, i.e. the one
  // case where asking the user to confirm an overwrite is meaningful.
  [[nodiscard]] bool asks_for_overwrite() const {
    return !ok && refusal == TargetRefusal::Exists;
  }
};

// Every path an export must never replace: the database file, its canonical
// (symlink resolved) name and the sidecar names SQLite may create next to either,
// plus the caller's protected paths.
//
// The canonical name matters: `alias.db -> real.db` in WAL mode makes SQLite
// write `real.db-wal`, so guarding only the suffixes of the supplied path would
// leave the real sidecar unprotected.
[[nodiscard]] std::vector<std::filesystem::path> export_guard_paths(
    const std::filesystem::path& database, const ExportOptions& options);

// How a finished temporary file may become its target.
struct PublicationPolicy {
  // Without it, publication must not replace a file that exists — including one
  // that appeared *after* the export started.
  bool overwrite_existing = false;
  // Paths that must not be replaced even if the pre-export check passed: the
  // target may have been swapped for a link to the database meanwhile.
  std::vector<std::filesystem::path> forbidden;
  // Opt-in fault injection; null in production.
  const TransferFaultSeams* faults = nullptr;
};

// What publication did, stated separately from cleanup so a caller can never
// confuse "the file is there" with "the file is there and something was left
// behind".
enum class PublicationOutcome {
  // The target holds the new content and every temporary was removed.
  Published,
  // The target holds the new content, but a temporary could not be removed.
  // This is *not* a failure to write: the output exists and is valid. The
  // caller must report the retained temporary instead of claiming nothing was
  // written, and must not delete or revert the published file to hide it.
  PublishedWithCleanupError,
  // The target was refused (a forbidden file, or one that appeared meanwhile).
  // Nothing was published and the temporary still exists.
  Refused,
  // Publishing failed for another reason (the filesystem refused it).
  Failed,
};

struct PublicationResult {
  PublicationOutcome outcome = PublicationOutcome::Refused;
  // Why a refusal or failure happened; for a cleanup error it describes why
  // the temporary was kept.
  std::string message;
  // The exact temporary the operating system kept, when cleanup was refused.
  std::filesystem::path retained_temporary;
  // The errno text of the refused cleanup, when there was one.
  std::string cleanup_error;

  [[nodiscard]] bool published() const {
    return outcome == PublicationOutcome::Published ||
           outcome == PublicationOutcome::PublishedWithCleanupError;
  }
  [[nodiscard]] bool cleanup_failed() const { return !retained_temporary.empty(); }
};

// Publishes `temporary` as `target`, refusing to clobber anything the caller did
// not authorize.
//
// Without overwrite permission this links instead of renaming: `link()` fails
// with EEXIST rather than replacing, which is the no-clobber guarantee a rename
// cannot give. The caller owns and removes the temporary file, except that
// publication itself removes the second name it created; when that removal is
// refused the result says so and names the file that stayed behind.
[[nodiscard]] PublicationResult publish_output(const std::filesystem::path& temporary,
                                               const std::filesystem::path& target,
                                               const PublicationPolicy& policy);

// Checks an export target against the database it would destroy.
[[nodiscard]] TargetCheck check_export_target(const std::filesystem::path& target,
                                              const std::filesystem::path& database,
                                              const ExportOptions& options);

}  // namespace dbexplorer::services
