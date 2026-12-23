#pragma once

#include <functional>
#include <utility>

namespace dbexplorer::database {
namespace detail {

// Test seam (T18): what the SQLite progress handler additionally does while a
// statement is stepping.
//
// `SqliteDatabase::set_interruption_flag` installs a progress handler that
// SQLite calls every N virtual machine instructions *while a statement runs*, on
// the thread that steps it. This hook gives that callback something to observe,
// which is the only way a test can tell "the statement is genuinely stepping"
// from "the task was submitted": a submit-time busy flag says neither. It is
// also the exact point where a cancellation can be requested from inside the
// running statement, so the interruption does not depend on racing another
// thread against a clock.
//
// Scope and limits, stated plainly:
//
// - The probe belongs to the thread that installs it. SQLite calls the handler
//   on the stepping thread, so that is the only thread this affects; another
//   connection stepped elsewhere is untouched.
// - The application never installs one. It is null in production, costs a
//   thread-local check per progress callback, and changes no behaviour.
// - A probe runs inside SQLite's inner loop: it must not block, must not touch
//   the connection and must not throw. Setting the cancellation flag is the
//   intended use.
// - A thread that installs a probe must clear it when it is done, so a later
//   task on the same thread does not step under a stale hook.
inline std::function<void()>& thread_progress_probe() noexcept {
  thread_local std::function<void()> probe;
  return probe;
}

inline void set_thread_progress_probe(std::function<void()> probe) {
  thread_progress_probe() = std::move(probe);
}

inline void clear_thread_progress_probe() noexcept { thread_progress_probe() = nullptr; }

}  // namespace detail
}  // namespace dbexplorer::database
