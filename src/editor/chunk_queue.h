// One bulk pipeline for the two frame-sliced jobs: a document-insertion
// stream (a multi-GiB paste) and a resumable history replay (a giant
// undo/redo). Both advance a bounded amount per drain call so neither
// blocks a frame. Insert sources are ordered parts — inline bytes or
// payload-store references (the bytes already live in the journal store);
// a replay source is a Step that owns its own resumable work and commits
// only after its last byte. Each drain call runs until the frame budget or
// the wall-clock cap is reached. The per-frame budget ADAPTS to the
// measured drain time: it doubles while frames stay under the cap and
// halves when they overshoot, so throughput scales toward the safe limit
// instead of hard-coding one.
//
// UI-thread owned. For inserts the sink performs the actual document
// mutation (the caller owns placement/caret semantics); this type only
// meters bytes, orders sources and reports progress. The two producer
// kinds are mutually exclusive: one job owns the queue at a time.

#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "editor/rate_limiter.h"
#include "history/transaction.h"

namespace otter::editor {

class Chunk_queue {
public:
  // A resumable unit of bulk work that is not an insertion byte stream
  // (the history replay). advance() moves at most `budget` bytes, reports
  // how many and sets `complete` when the job is done; finish() runs the
  // job's own completion bookkeeping exactly once, after the last byte.
  class Step {
  public:
    virtual ~Step() = default;
    virtual std::uint64_t advance(std::uint64_t budget, bool &complete) = 0;
    virtual void finish() = 0;
  };

  struct Source {
    history::Text_slot slot{};  // inline bytes or a payload-store reference
    std::size_t offset = 0;     // consumed within the slot
    std::unique_ptr<Step> step; // non-null for a replay source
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

  // Insert sources (the progressive paste): ordered byte parts.
  void enqueue(history::Text_slot slot);
  // A replay source: takes ownership of the step and accounts its bytes.
  void enqueue(std::unique_ptr<Step> step, std::uint64_t total_bytes);
  // Start a new job: drop any residue and reseed the adaptive meter so the
  // first frame is not inherited from the previous job's adaptation.
  void reset();
  bool empty() const { return sources_.empty(); }

  // One frame's worth: bounded slices through `apply` (insert sources)
  // and bounded step advances (replay sources). Returns false when the
  // queue drained completely.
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
