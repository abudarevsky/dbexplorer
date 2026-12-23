#include "dbexplorer/ui/signal_watcher.hpp"

#include <poll.h>
#include <unistd.h>

namespace dbexplorer::ui {
namespace {

// The pipe belongs to the instance, but a C signal handler receives no context,
// so exactly one watcher may own the signals per process. The UI creates one;
// anything else is a programming error and is reported rather than crashing.
std::atomic<int> active_write_fd{-1};

// async-signal-safe: one byte identifying the signal, no allocation, no lock.
void write_byte(unsigned char byte) {
  const int fd = active_write_fd.load();
  if (fd < 0) return;
  const ssize_t ignored = ::write(fd, &byte, 1);
  (void)ignored;
}

void handle_interrupt(int) { write_byte(1); }
void handle_hangup(int) { write_byte(2); }

}  // namespace

SignalWatcher::SignalWatcher(std::function<void(Signal)> on_signal)
    : on_signal_(std::move(on_signal)) {
  int fds[2] = {-1, -1};
  if (pipe(fds) != 0) return;  // no watcher: the signals keep their old meaning
  read_fd_ = fds[0];
  write_fd_ = fds[1];
}

void SignalWatcher::install() {
  if (installed_.exchange(true)) return;  // already holding the signals
  if (read_fd_ < 0) return;               // no pipe: nothing to install

  int expected = -1;
  if (!active_write_fd.compare_exchange_strong(expected, write_fd_)) {
    // Another watcher already owns the signals; do not steal them. The pipe goes
    // away so the destructor has nothing to close twice.
    installed_ = false;
    active_write_fd.store(expected);
    ::close(read_fd_);
    ::close(write_fd_);
    read_fd_ = write_fd_ = -1;
    return;
  }
  take_signal_ownership();
  running_ = true;
  thread_ = std::thread([this] { wait(); });
}

void SignalWatcher::take_signal_ownership() {
  previous_interrupt_ = std::signal(SIGINT, &handle_interrupt);
  previous_hangup_ = std::signal(SIGHUP, &handle_hangup);
}

SignalWatcher::~SignalWatcher() {
  if (!running_) {
    if (read_fd_ >= 0) ::close(read_fd_);
    if (write_fd_ >= 0) ::close(write_fd_);
    return;
  }
  running_ = false;
  // Wake the thread with a byte of its own, then reap it before the descriptor
  // goes away.
  const unsigned char stop = 0;
  const ssize_t ignored = ::write(write_fd_, &stop, 1);
  (void)ignored;
  if (thread_.joinable()) thread_.join();
  // The dispositions go back before the pipe closes, so a signal arriving in
  // between reaches the restored handler rather than a descriptor that is gone.
  std::signal(SIGINT, previous_interrupt_);
  std::signal(SIGHUP, previous_hangup_);
  active_write_fd.store(-1);
  if (read_fd_ >= 0) ::close(read_fd_);
  if (write_fd_ >= 0) ::close(write_fd_);
  read_fd_ = write_fd_ = -1;
}

void SignalWatcher::wait() {
  while (running_) {
    pollfd descriptor{read_fd_, POLLIN, 0};
    const int ready = ::poll(&descriptor, 1, 200);
    if (ready < 0) {
      // EINTR just means a signal arrived; loop and check `running_` again.
      continue;
    }
    if (!running_) return;
    if (ready == 0) continue;
    unsigned char byte = 0;
    const ssize_t read_bytes = ::read(read_fd_, &byte, 1);
    if (read_bytes <= 0) return;
    if (byte == 0) return;  // shutdown request from the destructor
    if (byte == 1) {
      if (on_signal_) on_signal_(Signal::Interrupt);
    } else if (byte == 2) {
      if (on_signal_) on_signal_(Signal::Hangup);
    }
  }
}

}  // namespace dbexplorer::ui
