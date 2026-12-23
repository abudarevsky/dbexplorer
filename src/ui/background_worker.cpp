#include "dbexplorer/ui/background_worker.hpp"

#include <utility>

#include "dbexplorer/database/sqlite_database.hpp"

namespace dbexplorer::ui {

struct BackgroundWorker::State {
  mutable std::mutex mutex;
  std::condition_variable cv;

  // The pending task slot. `task` is null when idle; the worker moves it out
  // under the mutex and runs it with the lock released.
  std::function<void(database::SqliteDatabase*)> task;

  // Set by shutdown() once the running task has settled; the worker then closes
  // its connection and exits the loop.
  bool quit = false;

  // The connection belongs to the worker thread: opened there, used there,
  // closed there before the thread exits. No other thread may touch it.
  std::unique_ptr<database::SqliteDatabase> connection;

  // Cooperative cancellation. The token's flag address is installed as the
  // connection's SQLite progress handler, so a running statement is interrupted
  // when `request()` lands -- from any thread.
  std::shared_ptr<services::CancellationToken> token = services::make_cancellation_token();

  // True from submit() until the task finished; atomic so the UI reads it
  // without the mutex.
  std::atomic<bool> busy{false};
  std::atomic<bool> shut_down{false};

  // The worker thread itself, stored in the state so even the detached
  // (pathological) shutdown path leaves it with valid memory to finish in.
  std::thread thread;

  std::string open_error;  // guarded by `mutex`
  Gate gate;               // installed before any submit; read under `mutex`

  // Set by the worker thread itself, as the last thing it does: its connection
  // is closed and nothing it owns is left open. Guarded by `mutex`, published
  // with the same notification that wakes `wait_stopped()`.
  bool thread_stopped = false;
};

BackgroundWorker::BackgroundWorker(std::string name, std::filesystem::path database_path,
                                   bool read_only)
    : name_(std::move(name)), state_(std::make_shared<State>()) {
  auto state = state_;
  state->thread = std::thread([state, name = name_, path = std::move(database_path), read_only] {
    // The connection is opened on this thread and closed on this thread; the
    // interruption flag is installed right after, before any task can run.
    try {
      state->connection = std::make_unique<database::SqliteDatabase>();
      state->connection->open(path, read_only);
      state->connection->set_interruption_flag(state->token->flag());
    } catch (const std::exception& error) {
      std::lock_guard lock(state->mutex);
      state->open_error = error.what();
      state->connection.reset();
    }

    for (;;) {
      std::function<void(database::SqliteDatabase*)> task;
      Gate gate;
      {
        std::unique_lock lock(state->mutex);
        state->cv.wait(lock, [state] { return state->quit || state->task != nullptr; });
        if (state->quit) break;
        task = std::move(state->task);
        state->task = nullptr;
        gate = state->gate;
      }
      if (gate) gate(name);
      if (task) {
        try {
          task(state->connection != nullptr ? state->connection.get() : nullptr);
        } catch (...) {
          // Tasks report their own failures through their result channel; a
          // task that throws anyway must not take the process down, and must
          // not leave the worker wedged.
        }
      }
      state->busy.store(false);
      state->cv.notify_all();
    }

    // The connection dies on its own thread, after the last task, and before
    // the thread exits -- so no task callback can still be in flight when it
    // goes away.
    if (state->connection != nullptr) {
      try {
        state->connection->close();
      } catch (...) {
      }
      state->connection.reset();
    }
    {
      std::lock_guard lock(state->mutex);
      state->thread_stopped = true;
      state->cv.notify_all();
    }
  });
}

BackgroundWorker::~BackgroundWorker() {
  shutdown();
}

bool BackgroundWorker::submit(std::function<void(database::SqliteDatabase*)> task) {
  std::lock_guard lock(state_->mutex);
  if (state_->busy.load() || state_->shut_down.load()) return false;
  // A new task starts with a clean cancellation flag: any earlier request
  // belonged to the task that just finished. `busy` is set under the same lock
  // so a concurrent shutdown can never slip between "accepted" and "running".
  state_->token->reset();
  state_->task = std::move(task);
  state_->busy.store(true);
  state_->cv.notify_all();
  return true;
}

void BackgroundWorker::cancel() noexcept {
  state_->token->request();
}

const std::shared_ptr<services::CancellationToken>& BackgroundWorker::token() const noexcept {
  return state_->token;
}

bool BackgroundWorker::cancel_requested() const noexcept {
  return state_->token->cancelled();
}

bool BackgroundWorker::busy() const noexcept {
  return state_->busy.load();
}

bool BackgroundWorker::shut_down() const noexcept {
  return state_->shut_down.load();
}

std::string BackgroundWorker::open_error() const {
  std::lock_guard lock(state_->mutex);
  return state_->open_error;
}

bool BackgroundWorker::wait_idle(std::chrono::milliseconds timeout) {
  std::unique_lock lock(state_->mutex);
  return state_->cv.wait_for(lock, timeout, [this] { return !state_->busy.load(); });
}

bool BackgroundWorker::wait_stopped(std::chrono::milliseconds timeout) {
  std::unique_lock lock(state_->mutex);
  return state_->cv.wait_for(lock, timeout, [this] { return state_->thread_stopped; });
}

void BackgroundWorker::set_gate(Gate gate) {
  std::lock_guard lock(state_->mutex);
  state_->gate = std::move(gate);
}

void BackgroundWorker::shutdown(std::chrono::milliseconds settle_timeout) {
  {
    std::lock_guard lock(state_->mutex);
    if (state_->shut_down.exchange(true)) return;
  }
  cancel();
  // Wait for the running task to settle. Cancellation interrupts SQLite
  // statements through the progress handler and cooperative transfers check
  // their token between records, so this is bounded in practice.
  const bool settled = wait_idle(settle_timeout);
  {
    std::lock_guard lock(state_->mutex);
    state_->quit = true;
  }
  state_->cv.notify_all();
  if (settled && state_->thread.joinable()) {
    state_->thread.join();
    return;
  }
  // Pathological: the task ignored cancellation for the whole settle window.
  // Detach instead of joining a thread that may still be inside the connection;
  // the thread holds its own reference to the state, so it is not destroyed
  // underneath the task, and it finishes by closing the connection when the
  // task finally ends.
  //
  // This is the one path where work outlives the caller, so it is only safe
  // because the task itself carries no reference to its owner: it reads the
  // connection it was handed and whatever it captured at submit time, and it
  // delivers through a channel that stays alive on its own (see the class
  // comment). A task that reached into a destroyed owner here would be a
  // use-after-free no detach can prevent.
  if (state_->thread.joinable()) state_->thread.detach();
}

}  // namespace dbexplorer::ui
