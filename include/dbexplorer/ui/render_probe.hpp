#pragma once

#include <cstddef>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

#include "dbexplorer/database/database.hpp"

namespace dbexplorer::ui {

// One database statement recorded while the render boundary was armed.
struct RecordedQuery {
  // Which entry point was reached: `scan`, `prepare`, `run`, `open_script` or
  // `in_transaction`.
  std::string operation;
  // The statement text; empty for the calls that carry none.
  std::string sql;
};

// Thrown when a frame reaches the database while the probe is in refuse mode.
// A frame is allowed to draw state it already holds; anything else is a defect,
// and a defect that is only counted can be overlooked, so the caller may ask for
// the hard failure instead.
class RenderQueryViolation : public std::runtime_error {
 public:
  explicit RenderQueryViolation(const RecordedQuery& query);
  [[nodiscard]] const RecordedQuery& query() const noexcept { return query_; }

 private:
  RecordedQuery query_;
};

// Records every database statement that happens while a frame is being drawn.
//
// The metadata cache counters in `UiSnapshot` cannot answer that question: they
// only see cache misses, so a direct uncached call inside a draw would go
// unnoticed. This attaches to the connection through
// `database::StatementActivityObserver` and therefore sees every statement the
// connection runs, compiles or re-runs.
//
// Recording is off until `arm()`: the probe is installed for the whole run, and
// only the frames under test are instrumented. `arm(true)` additionally refuses
// the first statement it sees by throwing `RenderQueryViolation`.
class RenderQueryProbe final : public database::StatementActivityObserver {
 public:
  RenderQueryProbe() = default;
  RenderQueryProbe(const RenderQueryProbe&) = delete;
  RenderQueryProbe& operator=(const RenderQueryProbe&) = delete;

  void on_statement(const std::string& operation, const std::string& sql) override;

  // Starts recording. `refuse` turns the first recorded statement into a throw.
  void arm(bool refuse = false) noexcept;
  void disarm() noexcept;
  [[nodiscard]] bool armed() const noexcept;
  [[nodiscard]] bool refusing() const noexcept;

  // Statements recorded since the last `reset()`, armed or not.
  [[nodiscard]] std::size_t queries() const noexcept;
  [[nodiscard]] std::vector<RecordedQuery> recorded_queries() const;
  void reset() noexcept;

  // Arms on construction and disarms on destruction, so a test cannot leave the
  // instrumentation on by returning early.
  class Guard {
   public:
    explicit Guard(RenderQueryProbe& probe, bool refuse = false) : probe_(&probe) {
      probe_->arm(refuse);
    }
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
    ~Guard() {
      if (probe_ != nullptr) probe_->disarm();
    }

   private:
    RenderQueryProbe* probe_;
  };

 private:
  mutable std::mutex mutex_;
  bool armed_ = false;
  bool refuse_ = false;
  std::size_t queries_ = 0;
  std::vector<RecordedQuery> recorded_;
};

}  // namespace dbexplorer::ui
