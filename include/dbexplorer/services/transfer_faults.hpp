#pragma once

#include <cerrno>
#include <functional>
#include <string>

namespace dbexplorer::services {

// The filesystem operations an export or import can be refused at.
//
// These exist so the failure paths of a transfer can be *tested* rather than
// argued about: a disk-full or an EACCES cannot be produced reliably from a
// unit test, but the code that must react to it can.
enum class TransferFault {
  // ::open() of the exclusively created temporary file.
  OpenTemporary,
  // fdopen() of a descriptor that open() already created successfully. The
  // temporary file exists at this point and is owned by the writer.
  AttachStream,
  // fwrite() of a buffer into the temporary.
  Write,
  // fflush() of the temporary.
  Flush,
  // fclose() of the temporary.
  Close,
  // link()/rename(), which is what makes the file visible at its target.
  Publish,
  // remove() of a temporary the transfer owns (cleanup, not publication).
  Cleanup,
};

// Decides whether one operation is refused, and how.
//
// Returning `true` means "the operating system refused this operation"; `error`
// then carries the errno the caller should report; a callback that leaves it at
// zero gets `default_fault_error()`. Callers pass it initialised to zero. The
// path argument is the file involved, so a seam can fail one named file and let
// the others through.
//
// The seams are opt-in and never installed by the application: production code
// passes `nullptr`, and every operation then runs unmodified. They are carried
// in the options so nothing global has to be mutated to inject a fault.
struct TransferFaultSeams {
  std::function<bool(TransferFault point, const std::string& path, int& error)> refuse;
};

// The errno a seam reports when it does not choose one: an I/O error, which is
// the least surprising answer for "the disk would not take this".
[[nodiscard]] inline int default_fault_error(TransferFault) noexcept { return EIO; }

// True when `seams` refuses `point` on `path`, writing the reported errno into
// `error`. Returns false when no seam is installed or the seam lets it pass.
[[nodiscard]] inline bool transfer_fault_refused(const TransferFaultSeams* seams,
                                                 TransferFault point,
                                                 const std::string& path,
                                                 int& error) {
  if (seams == nullptr || seams->refuse == nullptr) return false;
  error = 0;
  if (!seams->refuse(point, path, error)) return false;
  if (error == 0) error = default_fault_error(point);
  return true;
}

// The errno a refused operation reports as text.
[[nodiscard]] std::string fault_error_text(int error);

}  // namespace dbexplorer::services
