#include "dbexplorer/ui/render_probe.hpp"

#include <utility>

namespace dbexplorer::ui {

RenderQueryViolation::RenderQueryViolation(const RecordedQuery& query)
    : std::runtime_error{"Drawing reached the database: " + query.operation + " " + query.sql},
      query_(query) {}

void RenderQueryProbe::on_statement(const std::string& operation, const std::string& sql) {
  bool refuse = false;
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (!armed_) return;
    ++queries_;
    recorded_.push_back(RecordedQuery{operation, sql});
    refuse = refuse_;
  }
  // Thrown outside the lock: the caller unwinds through the renderer, and holding
  // a mutex across that would deadlock a second observation on the way out.
  if (refuse) throw RenderQueryViolation{RecordedQuery{operation, sql}};
}

void RenderQueryProbe::arm(bool refuse) noexcept {
  const std::lock_guard<std::mutex> lock(mutex_);
  armed_ = true;
  refuse_ = refuse;
}

void RenderQueryProbe::disarm() noexcept {
  const std::lock_guard<std::mutex> lock(mutex_);
  armed_ = false;
  refuse_ = false;
}

bool RenderQueryProbe::armed() const noexcept {
  const std::lock_guard<std::mutex> lock(mutex_);
  return armed_;
}

bool RenderQueryProbe::refusing() const noexcept {
  const std::lock_guard<std::mutex> lock(mutex_);
  return refuse_;
}

std::size_t RenderQueryProbe::queries() const noexcept {
  const std::lock_guard<std::mutex> lock(mutex_);
  return queries_;
}

std::vector<RecordedQuery> RenderQueryProbe::recorded_queries() const {
  const std::lock_guard<std::mutex> lock(mutex_);
  return recorded_;
}

void RenderQueryProbe::reset() noexcept {
  const std::lock_guard<std::mutex> lock(mutex_);
  armed_ = false;
  refuse_ = false;
  queries_ = 0;
  recorded_.clear();
}

}  // namespace dbexplorer::ui
