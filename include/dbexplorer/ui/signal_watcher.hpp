#pragma once

#include <atomic>
#include <csignal>
#include <functional>
#include <thread>

namespace dbexplorer::ui {

// Which terminal signal reached the watcher.
enum class Signal {
  // Delivered SIGINT (distinct from raw terminal input).
  Interrupt,
  // Delivered SIGHUP; not proof that the terminal has disconnected.
  Hangup,
};

// Turns terminal signals into a callback so the application can route them
// through its own guarded quit path instead of being killed or ending its event
// loop mid-edit.
//
// A signal handler may only call async-signal-safe functions, so each handler
// writes one byte into a pipe and a worker thread turns that byte into the
// callback. The same pipe lets the program shut the thread down cleanly.
//
// Installation is separate from construction, and that ordering matters. A
// terminal framework installs its own dispositions when its event loop starts,
// which is after anything constructed beforehand; ftxui 7 does exactly that for
// SIGINT even when the application takes over Ctrl+C key handling. A watcher
// that installed in its constructor therefore loses the race and the framework's
// disposition runs instead. `install()` is idempotent and may be called again
// once the loop is up, which is what `App::run()` does through a task posted to
// the loop.
//
// After successful installation the worker reports SIGINT and SIGHUP to the
// callback. App::run posts the same guarded quit event as raw Ctrl+C for both
// on a live terminal. Only independent evidence of disconnection (POLLHUP on
// terminal input) permits abandoning the session instead. The watcher neither
// reads key bytes nor intercepts SIGTERM. Forced termination cannot guarantee
// interactive confirmation; SQLite, not ~App, handles crash recovery.
//
// tests/test_ui_keyboard.cpp checks signal delivery in isolation. The `pty`
// CTest scenarios exercise the loop with raw Ctrl+C, delivered SIGINT and live
// SIGHUP, and separately with the terminal master closed.
class SignalWatcher {
 public:
  explicit SignalWatcher(std::function<void(Signal)> on_signal);
  ~SignalWatcher();

  SignalWatcher(const SignalWatcher&) = delete;
  SignalWatcher& operator=(const SignalWatcher&) = delete;

  // Takes over SIGINT and SIGHUP and starts the delivery thread. Safe to call
  // more than once and safe to call from inside the event loop; a watcher that
  // could not take the signals (another watcher owns them, or the pipe failed)
  // simply never calls back.
  void install();

 private:
  void wait();
  void take_signal_ownership();

  int read_fd_ = -1;
  int write_fd_ = -1;
  std::function<void(Signal)> on_signal_;
  void (*previous_interrupt_)(int) = SIG_DFL;
  void (*previous_hangup_)(int) = SIG_DFL;
  std::atomic<bool> installed_{false};
  std::atomic<bool> running_{false};
  std::thread thread_;
};

}  // namespace dbexplorer::ui
