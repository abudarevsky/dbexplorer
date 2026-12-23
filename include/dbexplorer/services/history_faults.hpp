#pragma once

#include <cerrno>
#include <functional>
#include <string>

namespace dbexplorer::services {

// The filesystem operations one query-history persistence cycle can be stopped
// at.
//
// These exist for the same reason as the transfer fault seams: the failure paths
// of the locked read -> merge -> validate/recover -> write cycle must be
// *tested* rather than argued about, and a real disk-full, an EACCES or a
// concurrent lock holder cannot be produced reliably from a unit test. What
// must be tested is the code that reacts to them, and that code is only reached
// when an operation can actually be refused.
enum class HistoryFault {
  // ::open() of the lock file `<history>.lock`.
  LockOpen,
  // flock() of the lock file. The descriptor exists at this point.
  LockAcquire,
  // rename() of an unusable history file to its next `<history>.corrupt-N`
  // recovery name.
  RecoveryRename,
  // Creation of the sibling temporary file the new document is written to.
  TemporaryOpen,
  // Writing the serialised document into the temporary.
  Write,
  // Flushing the temporary.
  Flush,
  // Closing the temporary.
  Close,
  // rename() of the temporary onto the history file: the publication itself.
  Publish,
  // remove() of a temporary this writer owns. This is cleanup, not publication,
  // so a refusal here changes what is reported, not what the user has.
  Cleanup,
};

// What a seam does at one point.
enum class HistoryFaultAction {
  // Run the operation unmodified.
  Pass,
  // The operating system refuses the operation; `error` carries the errno to
  // report.
  Refuse,
  // The operation is abandoned with an exception instead of an error code, the
  // way an interruption or a thrown filesystem error would be. The cycle must
  // still release the lock and leave the previous file alone.
  Interrupt,
};

// Decides what happens at a persistence point.
//
// The seams are opt-in and never installed by the application: production code
// leaves the pointer null and every operation runs unmodified. They are carried
// on the `QueryHistory` object rather than in a global, so nothing global has to
// be mutated to inject a fault and two objects in one process can disagree.
struct QueryHistoryFaultSeams {
  std::function<HistoryFaultAction(HistoryFault point, const std::string& path, int& error)>
      decide;
};

// The errno a seam reports when it does not choose one: an I/O error, the least
// surprising answer for "the disk would not take this".
[[nodiscard]] inline int default_history_fault_error(HistoryFault) noexcept { return EIO; }

// Applies `seams` to `point` on `path`. Returns `Pass` when no seam is installed,
// when the installed seam lets the operation through, or when the seam returned
// `Pass`; otherwise it returns the action the seam chose and leaves the errno to
// report in `error` (filled in with `default_history_fault_error()` when the seam
// left it at zero).
[[nodiscard]] inline HistoryFaultAction query_history_fault_action(
    const QueryHistoryFaultSeams* seams, HistoryFault point, const std::string& path,
    int& error) {
  if (seams == nullptr || seams->decide == nullptr) return HistoryFaultAction::Pass;
  error = 0;
  const auto action = seams->decide(point, path, error);
  if (action != HistoryFaultAction::Pass && error == 0) {
    error = default_history_fault_error(point);
  }
  return action;
}

// Text of a refused operation's errno, for the message the caller reports.
[[nodiscard]] std::string history_fault_error_text(int error);

}  // namespace dbexplorer::services
