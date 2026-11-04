// Recency list: newest at the back, one entry per value. Touching an
// existing value moves it to the back (M-x history, search/replace
// recall, recent files).

#pragma once

#include <algorithm>
#include <cstddef>
#include <utility>
#include <vector>

namespace otter::history {

template <typename T> class RecencyLog {
public:
  explicit RecencyLog(std::size_t max_size = 100) : max_size_(max_size) {}

  void touch(T item) {
    const auto it = std::find(items_.begin(), items_.end(), item);
    if (it != items_.end())
      items_.erase(it);
    items_.push_back(std::move(item));
    trim_front();
  }

  // The n-th most recent entry (0 = newest); null past the end.
  const T *from_end(std::size_t n) const {
    return n < items_.size() ? &items_[items_.size() - 1 - n] : nullptr;
  }

  // Up to n entries, newest first.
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

  void clear() { items_.clear(); }

  void restore(std::vector<T> items) {
    items_ = std::move(items);
    trim_front();
  }

private:
  void trim_front() {
    if (items_.size() <= max_size_)
      return;
    items_.erase(items_.begin(), items_.begin() + (items_.size() - max_size_));
  }

  std::vector<T> items_;
  std::size_t max_size_;
};

} // namespace otter::history
