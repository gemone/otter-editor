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

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <string_view>

#include "history/transaction.h"

namespace otter::editor {

class Chunk_queue {
public:
  struct Source {
    history::Text_slot slot; // inline bytes or a payload-store reference
    std::size_t offset = 0;  // consumed within the slot
  };

  // Sink: apply one slice at the queue's running position. `first` marks
  // the very first slice of this queue (callers replace a selection then).
  using Sink = std::function<void(std::string_view slice, bool first)>;
  // Reader for payload references (the journal's windowed read).
  using Reader =
      std::function<bool(std::uint64_t offset, std::uint64_t length,
                         const std::function<bool(std::string_view)> &sink)>;

  void enqueue(history::Text_slot slot);
  bool empty() const { return sources_.empty(); }

  // One frame's worth: bounded slices through `apply`; `read` resolves
  // payload references. Returns false when the queue drained completely.
  bool drain(const Sink &apply, const Reader &read);

  // Progress surface (the status prompt reads this).
  std::uint64_t total() const { return total_; }
  std::uint64_t inserted() const { return inserted_; }
  std::uint64_t pending() const { return total_ - inserted_; }
  int percent() const;
  std::uint64_t frame_budget() const { return frame_budget_; }

private:
  std::deque<Source> sources_;
  std::uint64_t total_ = 0;
  std::uint64_t inserted_ = 0;
  std::uint64_t frame_budget_ = 1u << 20; // adapts per frame
};

} // namespace otter::editor
