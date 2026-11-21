#include "app/notifications.h"

#include <algorithm>
#include <utility>

namespace otter::app {

namespace {
std::uint32_t clamp_duration(std::uint32_t ms) {
  return std::clamp(ms, Notifications::kMin_ms, Notifications::kMax_ms);
}
} // namespace

std::uint32_t Notifications::default_duration(Severity severity) {
  switch (severity) {
  case Severity::success:
  case Severity::info:
    return 3000;
  case Severity::warn:
    return 6000;
  case Severity::error:
    return 0; // sticky: the user dismisses it
  }
  return 3000;
}

const char *Notifications::severity_name(Severity severity) {
  switch (severity) {
  case Severity::info:
    return "info";
  case Severity::success:
    return "success";
  case Severity::warn:
    return "warn";
  case Severity::error:
    return "error";
  }
  return "info";
}

// error > warn > info/success.
int Notifications::priority(Severity severity) {
  switch (severity) {
  case Severity::error:
    return 3;
  case Severity::warn:
    return 2;
  case Severity::info:
  case Severity::success:
    return 1;
  }
  return 0;
}

// No clock here: tick() owns time, so tests drive the whole centre
// deterministically. A message that becomes visible starts counting at the
// next tick.
std::uint64_t Notifications::post(Severity severity, std::string text,
                                  Message_options options) {
  // Burst limiting: past the per-window budget a post is collapsed into the
  // deferred "N more messages" line (history keeps every message).
  if (burst_count_ >= kPosts_per_second) {
    ++burst_suppressed_;
    return 0;
  }
  ++burst_count_;

  // Dedup: the same (severity, text, source) still live collapses into one
  // message with a count, and its countdown restarts.
  const auto same = [&](const Message &m) {
    return m.severity == severity && m.text == text &&
           m.source == options.source;
  };
  const auto refresh = [&](Message &m) {
    ++m.count;
    if (m.duration_ms != 0)
      m.remaining_ms = m.duration_ms;
    for (Message &h : history_)
      if (h.id == m.id) {
        h.count = m.count;
        break;
      }
  };
  if (current_ && same(*current_)) {
    refresh(*current_);
    return current_->id;
  }
  for (Message &queued : queue_)
    if (same(queued)) {
      refresh(queued);
      return queued.id;
    }

  Message message;
  message.id = next_id_++;
  message.severity = severity;
  message.text = std::move(text);
  message.detail = std::move(options.detail);
  message.source = std::move(options.source);
  message.duration_ms = options.duration_ms == 0
                            ? default_duration(severity)
                            : clamp_duration(options.duration_ms);
  message.remaining_ms = message.duration_ms;

  history_.push_front(message);
  if (history_.size() > kHistory)
    history_.pop_back();

  if (!current_) {
    current_ = std::move(message);
    last_tick_.reset(); // the next tick starts the countdown
  } else if (priority(message.severity) > priority(current_->severity)) {
    // Preempt: the visible message keeps its remaining time and goes back to
    // the queue instead of being lost.
    queue_.push_back(std::move(*current_));
    current_ = std::move(message);
    last_tick_.reset();
  } else {
    queue_.push_back(std::move(message));
  }
  return history_.front().id;
}

bool Notifications::dismiss(std::uint64_t id) {
  if (current_ && current_->id == id) {
    current_.reset();
    promote();
    return true;
  }
  const auto it = std::find_if(queue_.begin(), queue_.end(),
                               [id](const Message &m) { return m.id == id; });
  if (it == queue_.end())
    return false;
  queue_.erase(it);
  return true;
}

bool Notifications::dismiss_current() {
  if (!current_)
    return false;
  return dismiss(current_->id);
}

void Notifications::clear() {
  current_.reset();
  queue_.clear();
  last_tick_.reset();
  burst_start_.reset();
  burst_count_ = 0;
  burst_suppressed_ = 0;
}

bool Notifications::tick(Clock::time_point now, bool paused) {
  bool changed = false;

  // Burst window: one second from the first post; the dropped posts flush as
  // a single info line so the user still knows they happened.
  if (!burst_start_) {
    burst_start_ = now;
    burst_count_ = 0;
  } else if (now - *burst_start_ >= std::chrono::seconds(1)) {
    burst_start_ = now;
    burst_count_ = 0;
    if (burst_suppressed_ != 0) {
      const unsigned dropped = std::exchange(burst_suppressed_, 0);
      // Deliberately bypasses the limiter: this IS the overflow notice.
      post(Severity::info, std::to_string(dropped) + " more messages",
           Message_options{.source = "notifications"});
      changed = true;
    }
  }

  if (!last_tick_) {
    last_tick_ = now; // countdown starts here
    return changed;
  }
  if (!paused && current_ && current_->duration_ms != 0) {
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - *last_tick_)
            .count();
    if (elapsed > 0) {
      const auto spent = static_cast<std::uint32_t>(
          std::min<long long>(elapsed, current_->remaining_ms));
      current_->remaining_ms -= spent;
      if (current_->remaining_ms == 0) {
        current_.reset();
        promote();
        changed = true;
      }
    }
  }
  last_tick_ = now;
  return changed;
}

void Notifications::promote() {
  if (current_ || queue_.empty())
    return;
  // Highest severity first, FIFO within a level.
  auto best = queue_.begin();
  for (auto it = queue_.begin(); it != queue_.end(); ++it)
    if (priority(it->severity) > priority(best->severity))
      best = it;
  current_ = std::move(*best);
  queue_.erase(best);
  last_tick_.reset(); // the promoted message starts counting at the next tick
}

} // namespace otter::app
