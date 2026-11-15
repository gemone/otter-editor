#include "editor/chunk_queue.h"

namespace otter::editor {

void Chunk_queue::enqueue(history::Text_slot slot) {
  total_ += history::slot_length(slot);
  sources_.push_back(Source{std::move(slot), 0});
}

int Chunk_queue::percent() const {
  if (total_ == 0)
    return 100;
  return static_cast<int>(inserted_ * 100 / total_);
}

bool Chunk_queue::drain(const Sink &apply, const Reader &read) {
  const auto started = std::chrono::steady_clock::now();
  constexpr std::uint64_t kChunk = 256u << 10; // small inserts: short frames
  // Bulk pastes are the ONLY thing this queue does: a ~12 ms work slot
  // keeps frames around 20 ms (50 fps) while the backlog drains 2-3x
  // faster than the interactive-first 5 ms slot allowed.
  constexpr auto kFrameCap = std::chrono::milliseconds(12);
  std::uint64_t frame = 0;
  while (!sources_.empty() && frame < frame_budget_) {
    Source &source = sources_.front();
    std::string slice;
    const bool first = inserted_ == 0;
    if (const std::string *text = history::inline_text(source.slot)) {
      const std::size_t remaining = text->size() - source.offset;
      const std::size_t take = std::min<std::size_t>(remaining, kChunk);
      slice = text->substr(source.offset, take);
      source.offset += take;
      if (source.offset >= text->size())
        sources_.pop_front();
      frame += take;
    } else {
      const history::Payload_ref &ref = *history::payload_of(source.slot);
      const std::uint64_t remaining = ref.length - source.offset;
      const std::uint64_t take = std::min<std::uint64_t>(remaining, kChunk);
      (void)read(ref.offset + source.offset, take, [&](std::string_view chunk) {
        slice += chunk;
        return true;
      });
      source.offset += take;
      if (source.offset >= ref.length)
        sources_.pop_front();
      frame += take;
    }
    apply(slice, first);
    inserted_ += slice.size();
    if (std::chrono::steady_clock::now() - started > kFrameCap * 2)
      break; // way over: yield the frame even mid-budget
  }
  // Rate limiter: grow while drains stay under the cap, shrink past it.
  const auto elapsed = std::chrono::steady_clock::now() - started;
  if (elapsed < kFrameCap && frame == frame_budget_)
    frame_budget_ = std::min<std::uint64_t>(frame_budget_ * 2, 16u << 20);
  else if (elapsed > kFrameCap)
    frame_budget_ = std::max<std::uint64_t>(frame_budget_ / 2, 256u << 10);
  return !sources_.empty();
}

} // namespace otter::editor
