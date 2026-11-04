// Navigation history: a linear timeline with a cursor, like a browser's
// back/forward list. Unlike RecencyLog it keeps duplicates (visiting the
// same spot twice is two entries) and truncates the forward branch when a
// new entry arrives after going back.

#pragma once

#include <algorithm>
#include <cstddef>
#include <utility>
#include <vector>

namespace otter::history {

template <typename T> class NavigableTimeline {
public:
  explicit NavigableTimeline(std::size_t max_size = 200)
      : max_size_(max_size == 0 ? 1 : max_size) {}

  // Append after the cursor, dropping the old forward branch. False when
  // the entry equals the one already at the cursor (no-op moves do not
  // pollute the list).
  bool push(T item) {
    if (!items_.empty() && items_[cursor_] == item)
      return false;
    items_.resize(cursor_ + 1);
    items_.push_back(std::move(item));
    cursor_ = items_.size() - 1;
    trim_front();
    return true;
  }

  // Move one step back; null at the oldest entry.
  const T *back() {
    if (cursor_ == 0)
      return nullptr;
    --cursor_;
    return &items_[cursor_];
  }

  // Move one step forward; null at the newest entry.
  const T *forward() {
    if (cursor_ + 1 >= items_.size())
      return nullptr;
    ++cursor_;
    return &items_[cursor_];
  }

  const T *current() const {
    return items_.empty() ? nullptr : &items_[cursor_];
  }
  bool can_back() const { return cursor_ > 0; }
  bool can_forward() const { return cursor_ + 1 < items_.size(); }
  std::size_t size() const { return items_.size(); }
  std::size_t cursor() const { return cursor_; }
  const std::vector<T> &items() const { return items_; }

  // Restore a persisted list; the cursor is clamped into range.
  void restore(std::vector<T> items, std::size_t cursor) {
    items_ = std::move(items);
    cursor_ = items_.empty() ? 0 : std::min(cursor, items_.size() - 1);
    trim_front();
  }

  void clear() {
    items_.clear();
    cursor_ = 0;
  }

private:
  void trim_front() {
    if (items_.size() <= max_size_)
      return;
    const std::size_t drop = items_.size() - max_size_;
    items_.erase(items_.begin(), items_.begin() + drop);
    cursor_ = cursor_ > drop ? cursor_ - drop : 0;
  }

  std::vector<T> items_;
  std::size_t cursor_ = 0;
  std::size_t max_size_;
};

} // namespace otter::history
