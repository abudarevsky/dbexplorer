#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "dbexplorer/services/cancellation.hpp"

namespace dbexplorer::database {
class SqliteDatabase;
}  // namespace dbexplorer::database

namespace dbexplorer::ui {

// The owner of one class of long-running operations (T18 ownership contract).
//
// A worker is exactly three things, and nothing else:
//
// - one dedicated thread that runs the class's tasks,
// - one `sqlite3` connection that only that thread may use -- opened on the
//   thread itself, closed on the thread itself before it exits,
// - one cancellation flag whose address is installed as the connection's
//   SQLite progress handler, so a running statement can be interrupted from
//   any thread without any thread touching the connection.
//
// What the application relies on:
//
// - `submit()` hands over one task. A worker runs one task at a time; while a
//   task is running, further submits are refused instead of queued.
// - `cancel()` may be called from any thread at any time and only ever affects
//   this worker's own operation. An interrupted statement is rolled back by
//   SQLite itself; nothing here commits or discards another owner's work.
// - `shutdown()` cancels, waits for the running task to settle, and only then
//   lets the worker close its connection and exit. In the pathological case
//   where a task ignores cancellation for the whole settle window, the worker
//   is detached: `shutdown()` returns while the thread is still running, and
//   the thread finishes the task, closes its connection and exits on its own.
//   The thread holds its own reference to the worker's state, so neither the
//   connection nor the state is destroyed underneath a running task.
//
// What that means for the submitter, the app that owns the workers:
//
// - a detached worker can still be inside its task after the submitter starts
//   to be destroyed, so a task must never depend on the submitter's lifetime.
//   The worker guarantees only its own state and the connection it hands over;
//   everything else a task needs -- the channel to deliver on, the cancellation
//   flag to read, the text to report -- has to be captured at submit time.
// - what the submitter gets instead is that nothing it owns can be reached: a
//   detached thread has no reference to its owner left to follow, so no
//   callback into a destroyed owner is possible.
// - the wait is bounded by `settle_timeout` and never unbounded, so the main
//   thread stays responsive even when a task ignores cancellation for good.
// - The main thread never touches the connection: it submits, cancels and
//   waits. Results are delivered by the task itself, through whatever channel
//   the submitter provided (the application posts them to the main thread).
class BackgroundWorker {
 public:
  // Test seam: called on the worker thread before each task's work. A test
  // that needs to hold a worker at a known point installs a gate here; it is
  // a barrier, never a sleep.
  using Gate = std::function<void(const std::string& worker_name)>;

  explicit BackgroundWorker(std::string name, std::filesystem::path database_path,
                            bool read_only);
  ~BackgroundWorker();

  BackgroundWorker(const BackgroundWorker&) = delete;
  BackgroundWorker& operator=(const BackgroundWorker&) = delete;
  BackgroundWorker(BackgroundWorker&&) = delete;
  BackgroundWorker& operator=(BackgroundWorker&&) = delete;

  // Hands `task` to the worker thread. Refused (false) while a task is running
  // or after shutdown started. Resets the cancellation flag for the new task.
  //
  // The task runs on the worker thread and receives the worker's own database
  // connection -- or a null pointer when the connection could not be opened,
  // which the task must report rather than dereference. The task is the only
  // place that connection is ever used.
  bool submit(std::function<void(database::SqliteDatabase*)> task);

  // Requests that the current (or next) task stop. Safe from any thread; does
  // not wait -- `wait_idle()` observes completion.
  void cancel() noexcept;

  // The token whose flag the connection's progress handler polls. Also the
  // token handed to services that take a `CancellationToken` (export/import),
  // so one cancellation reaches both the cooperative loop and SQLite itself.
  [[nodiscard]] const std::shared_ptr<services::CancellationToken>& token() const noexcept;

  [[nodiscard]] bool cancel_requested() const noexcept;
  [[nodiscard]] bool busy() const noexcept;
  [[nodiscard]] bool shut_down() const noexcept;
  [[nodiscard]] const std::string& name() const noexcept { return name_; }

  // Error text if the connection could not be opened on the worker thread;
  // empty otherwise. Tasks check it before doing any work.
  [[nodiscard]] std::string open_error() const;

  // Blocks until no task is running. Returns false when `timeout` elapsed with
  // the worker still busy: cancellation did not settle the task, which is a
  // defect the caller must report, not paper over.
  bool wait_idle(std::chrono::milliseconds timeout);

  // Installs the test gate (null removes it). Only meaningful before submits.
  void set_gate(Gate gate);

  // Cancels, waits for the running task, lets the worker close its connection
  // and exit, and joins it. Bounded by `settle_timeout`; on timeout the worker
  // is detached and self-sustaining (see the class comment), so this returns
  // while the task may still be running.
  void shutdown(std::chrono::milliseconds settle_timeout = std::chrono::seconds(30));

  // Test seam: blocks until the worker thread has finished its last task,
  // closed its connection on its own thread and reached the end of the thread
  // function. Returns false when `timeout` elapsed first, which means the task
  // is still running. Meaningful after `shutdown()`, on both the joined and
  // the detached path.
  bool wait_stopped(std::chrono::milliseconds timeout = std::chrono::seconds(30));

 private:
  // Everything the worker thread touches lives in a heap state so that even the
  // detached path leaves the thread with valid memory to finish in.
  struct State;

  const std::string name_;
  std::shared_ptr<State> state_;
};

}  // namespace dbexplorer::ui
