#pragma once

#include <atomic>
#include <memory>

namespace dbexplorer::services {

// Cooperative cancellation for operations that run in a loop.
//
// The token owns no thread: whoever runs the work checks `cancelled()` between
// rows, and whoever wants the work to stop sets `request()`. That keeps the
// connection ownership unambiguous - the worker thread is the only one touching
// the database - and it is testable without timing assumptions.
class CancellationToken {
 public:
  void request() const noexcept { cancelled_.store(true, std::memory_order_relaxed); }
  [[nodiscard]] bool cancelled() const noexcept {
    return cancelled_.load(std::memory_order_relaxed);
  }
  void reset() const noexcept { cancelled_.store(false, std::memory_order_relaxed); }

 private:
  mutable std::atomic<bool> cancelled_{false};
};

// A token that is always there, so options do not have to be checked for null.
[[nodiscard]] inline std::shared_ptr<CancellationToken> make_cancellation_token() {
  return std::make_shared<CancellationToken>();
}

}  // namespace dbexplorer::services
