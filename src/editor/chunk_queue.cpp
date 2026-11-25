#include "editor/chunk_queue.h"

namespace otter::editor {

void Chunk_queue::enqueue(history::Text_slot slot) {
  total_ += history::slot_length(slot);
  Source source;
  source.slot = std::move(slot);
  sources_.push_back(std::move(source));
}

void Chunk_queue::enqueue(std::unique_ptr<Step> step,
                          std::uint64_t total_bytes) {
  total_ += total_bytes;
  Source source;
  source.step = std::move(step);
  sources_.push_back(std::move(source));
}

void Chunk_queue::reset() {
  sources_.clear();
  total_ = 0;
  inserted_ = 0;
  rate_ = Rate_limiter(1u << 20, 256u << 10, 16u << 20);
}

int Chunk_queue::percent() const {
  if (total_ == 0)
    return 100;
  return static_cast<int>(inserted_ * 100 / total_);
}

bool Chunk_queue::drain(const Sink &apply) {
  const auto started = std::chrono::steady_clock::now();
  constexpr std::uint64_t kChunk = 256u << 10; // small inserts: short frames
  // Bulk jobs are the ONLY thing this queue does: a ~12 ms work slot keeps
  // frames around 20 ms (50 fps) while the backlog drains 2-3x faster than
  // the interactive-first 5 ms slot allowed.
  constexpr auto kFrameCap = std::chrono::milliseconds(12);
  std::uint64_t frame = 0;
  while (!sources_.empty() && frame < rate_.budget()) {
    Source &source = sources_.front();
    if (source.step) {
      // Replay: the step moves its own bounded document work. It commits
      // (finish) only after its last byte, so a mid-replay head never
      // reaches the journal and the job is popped exactly once.
      bool complete = false;
      const std::uint64_t spent =
          source.step->advance(rate_.budget() - frame, complete);
      frame += spent;
      inserted_ += spent;
      if (complete) {
        source.step->finish();
        sources_.pop_front();
      }
    } else {
      Slice slice;
      slice.first = inserted_ == 0;
      // The slice points AT this source's bytes (`text` views them, `ref`
      // is copied by value), so consume it BEFORE the sink runs: a throw
      // from the sink must not leave the same slice queued for the next
      // tick. The LAST slice of an inline source cannot view the slot after
      // the pop destroys it, so that one slice owns a copy.
      std::string owned;
      if (const std::string *text = history::inline_text(source.slot)) {
        const std::size_t remaining = text->size() - source.offset;
        const std::size_t take = std::min<std::size_t>(remaining, kChunk);
        slice.text = std::string_view(*text).substr(source.offset, take);
        slice.take = take;
        source.offset += take;
        if (source.offset >= text->size()) {
          owned.assign(slice.text);
          slice.text = owned;
          sources_.pop_front();
        }
        frame += take;
      } else {
        const history::Payload_ref ref = *history::payload_of(source.slot);
        const std::uint64_t remaining = ref.length - source.offset;
        const std::size_t take = static_cast<std::size_t>(
            std::min<std::uint64_t>(remaining, kChunk));
        slice.is_payload = true;
        slice.ref = ref;
        slice.source_offset = source.offset;
        slice.take = take;
        source.offset += take;
        if (source.offset >= ref.length)
          sources_.pop_front();
        frame += take;
      }
      apply(slice);
      inserted_ += slice.take;
    }
    if (std::chrono::steady_clock::now() - started > kFrameCap * 2)
      break; // way over: yield the frame even mid-budget
  }
  // Rate limiter: grow while drains stay under the cap, shrink past it.
  const auto elapsed = std::chrono::steady_clock::now() - started;
  rate_.record(elapsed, kFrameCap, frame == rate_.budget());
  return !sources_.empty();
}

} // namespace otter::editor
