// The document-insertion queue: bytes for the document, drained in
// rate-limited slices so huge insertions (a multi-GiB paste) never block
// a frame. Sources are ordered parts — inline bytes or payload-store
// references (the bytes already live in the journal store); each drain
// call delivers bounded slices through a sink until the frame budget or
// the wall-clock cap is reached. The per-frame budget ADAPTS to the
// measured drain time: it doubles while frames stay under the cap and
// halves when they overshoot, so insertion throughput scales toward the
// safe limit instead of hard-coding one.
//
// UI-thread owned. The sink performs the actual document mutation (the
// caller owns placement/caret semantics); this type only meters bytes
// and reports progress.

#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <string_view>

#include "history/transaction.h"

namespace otter::editor {

// Adaptive per-frame work budget shared by every bulk pipeline (the paste
// queue, the history replay): doubles while frames stay under the cap and
// halves when they overshoot, so throughput scales toward the safe limit
// instead of hard-coding one rate.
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

class Chunk_queue {
public:
  struct Source {
    history::Text_slot slot; // inline bytes or a payload-store reference
    std::size_t offset = 0;  // consumed within the slot
  };

  // One slice: inline sources carry the bytes, payload sources carry the
  // reference so the caller can splice the store's mapping in ZERO-COPY
  // (a 2 GiB paste then materializes nothing). `first` marks the very first
  // slice of this queue (callers replace a selection then).
  struct Slice {
    std::string_view text;    // inline sources only
    // BY VALUE: the source is consumed (and possibly popped) before the
    // sink runs, so a dangling view is impossible and a throw from the
    // sink cannot re-queue the same slice forever.
    history::Payload_ref ref{};
    bool is_payload = false;  // payload sources only
    std::uint64_t source_offset = 0; // within the payload
    std::size_t take = 0;            // bytes in this slice
    bool first = false;
  };
  using Sink = std::function<void(const Slice &)>;

  void enqueue(history::Text_slot slot);
  bool empty() const { return sources_.empty(); }

  // One frame's worth: bounded slices through `apply`. Returns false when
  // the queue drained completely.
  bool drain(const Sink &apply);

  // Progress surface (the status prompt reads this).
  std::uint64_t total() const { return total_; }
  std::uint64_t inserted() const { return inserted_; }
  std::uint64_t pending() const { return total_ - inserted_; }
  int percent() const;
  std::uint64_t frame_budget() const { return rate_.budget(); }

private:
  std::deque<Source> sources_;
  std::uint64_t total_ = 0;
  std::uint64_t inserted_ = 0;
  Rate_limiter rate_{1u << 20, 256u << 10, 16u << 20}; // adapts per frame
};

} // namespace otter::editor
