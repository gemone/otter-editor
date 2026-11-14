// A linear history with a cursor: pushing truncates the forward tail (the
// redo path), back()/forward() move the cursor. The navigation history is
// the one owner of this shape; a bounded max_size drops the oldest entry
// and shifts the cursor with it.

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

  // Append after the cursor and drop the old forward tail. Pushing the
  // entry the cursor already names is a no-op (a jump to the same point
  // must not create a second history row).
  bool push(T item) {
    if (!items_.empty() && items_[cursor_] == item)
      return false;
    if (!items_.empty())
      items_.resize(cursor_ + 1);
    items_.push_back(std::move(item));
    cursor_ = items_.size() - 1;
    trim();
    return true;
  }

  const T *back() {
    if (cursor_ == 0)
      return nullptr;
    --cursor_;
    return &items_[cursor_];
  }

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
  const std::vector<T> &items() const { return items_; }
  std::size_t cursor() const { return cursor_; }

  void restore(std::vector<T> items, std::size_t cursor) {
    items_ = std::move(items);
    cursor_ = items_.empty() ? 0 : std::min(cursor, items_.size() - 1);
    trim();
  }

  void clear() {
    items_.clear();
    cursor_ = 0;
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
    const std::size_t drop = items_.size() - max_size_;
    items_.erase(items_.begin(), items_.begin() + drop);
    cursor_ = cursor_ >= drop ? cursor_ - drop : 0;
  }

  std::vector<T> items_;
  std::size_t cursor_ = 0;
  std::size_t max_size_;
};

} // namespace otter::history
