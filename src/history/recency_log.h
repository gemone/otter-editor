// A most-recently-used list: touch() moves an equal entry to the end
// (dedupe), and the oldest entries fall off past max_size. Used for
// command, search, replace and recent-file history; none of them is
// navigable, the newest entry is always the useful end.

#pragma once

#include <algorithm>
#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

namespace otter::history {

template <typename T> class RecencyLog {
public:
  using value_type = T;

  explicit RecencyLog(std::size_t max_size = 100)
      : max_size_(max_size == 0 ? 1 : max_size) {}

  void touch(T item) {
    const auto it = std::find(items_.begin(), items_.end(), item);
    if (it != items_.end())
      items_.erase(it);
    items_.push_back(std::move(item));
    trim();
  }

  // 0 = newest; nullptr when there are fewer than n+1 entries.
  const T *from_end(std::size_t n) const {
    return n < items_.size() ? &items_[items_.size() - 1 - n] : nullptr;
  }

  // Reopen-style consumption: hand out the newest entry AND drop it. The
  // moved-out copy is the point: from_end hands back a pointer INTO this
  // log, invalidated by the pop, and there is no other erase path (items()
  // is const, touch() would move the entry instead of dropping it).
  std::optional<T> pop_newest() {
    if (items_.empty())
      return std::nullopt;
    T newest = std::move(items_.back());
    items_.pop_back();
    return newest;
  }

  // n newest entries, newest first, as pointers into this log.
  std::vector<const T *> recent(std::size_t n) const {
    const std::size_t count = std::min(n, items_.size());
    std::vector<const T *> out;
    out.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
      out.push_back(&items_[items_.size() - 1 - i]);
    return out;
  }

  const std::vector<T> &items() const { return items_; }
  std::size_t size() const { return items_.size(); }
  bool empty() const { return items_.empty(); }

  void clear() { items_.clear(); }

  // A hand-edited or merged file can repeat a row; keep the LAST
  // occurrence (the one a touch would have produced) so the dedupe
  // invariant survives a reload.
  void restore(std::vector<T> items) {
    std::vector<T> unique;
    unique.reserve(items.size());
    for (auto it = items.rbegin(); it != items.rend(); ++it) {
      if (std::find(unique.begin(), unique.end(), *it) == unique.end())
        unique.push_back(*it);
    }
    items_.assign(std::make_move_iterator(unique.rbegin()),
                  std::make_move_iterator(unique.rend()));
    trim();
  }

  void set_max_size(std::size_t max_size) {
    max_size_ = max_size == 0 ? 1 : max_size;
    trim();
  }

  std::size_t max_size() const { return max_size_; }

private:
  void trim() {
    if (items_.size() <= max_size_)
      return;
    items_.erase(items_.begin(), items_.begin() + (items_.size() - max_size_));
  }

  std::vector<T> items_;
  std::size_t max_size_;
};

} // namespace otter::history
