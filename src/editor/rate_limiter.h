// Adaptive per-frame work budget shared by every bulk pipeline (the paste
// queue, the history replay): doubles while frames stay under the cap and
// halves when they overshoot, so throughput scales toward the safe limit
// instead of hard-coding one rate.

#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace otter::editor {

class Rate_limiter {
public:
  using Clock = std::chrono::steady_clock;
  Rate_limiter(std::uint64_t start, std::uint64_t low, std::uint64_t high)
      : budget_(start), low_(low), high_(high) {}

  std::uint64_t budget() const { return budget_; }

  // Feed one frame's measurement: `spent_fully` says the frame used its
  // whole budget (a frame that drained the backlog must not grow it).
  void record(Clock::duration elapsed, std::chrono::milliseconds cap,
              bool spent_fully) {
    if (elapsed < cap && spent_fully)
      budget_ = std::min<std::uint64_t>(budget_ * 2, high_);
    else if (elapsed > cap)
      budget_ = std::max<std::uint64_t>(budget_ / 2, low_);
  }

private:
  std::uint64_t budget_;
  std::uint64_t low_;
  std::uint64_t high_;
};

} // namespace otter::editor
