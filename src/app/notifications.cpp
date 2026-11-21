#include "app/notifications.h"

#include <algorithm>
#include <utility>

namespace otter::app {

namespace {
std::uint32_t clamp_duration(std::uint32_t ms) {
  return std::clamp(ms, Notifications::kMin_ms, Notifications::kMax_ms);
}

// The single-line summary of the event (spec §2): embedded newlines would
// span several rows of the history card.
void flatten_text(std::string &text) {
  for (char &c : text)
    if (c == '\n' || c == '\r')
      c = ' ';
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

std::string message_label(const Message &message) {
  std::string label;
  switch (message.severity) {
  case Severity::success:
    label = "\xE2\x9C\x93 "; // U+2713 check
    break;
  case Severity::info:
    label = "\xE2\x93\x98 "; // U+24D8 circled i
    break;
  case Severity::warn:
    label = "\xE2\x9A\xA0 "; // U+26A0 warning
    break;
  case Severity::error:
    label = "\xE2\x9C\x95 "; // U+2715 multiplication x
    break;
  }
  label += message.text;
  if (message.count > 1)
    label += " \xC3\x97" + std::to_string(message.count); // ×N
  return label;
}

// One line per message, newest first; the source module rides along in
// brackets only when the post named one. The title says how much of the
// history is on screen, so a full card never looks like the whole story.
Messages_card history_card(const std::deque<Message> &history,
                           std::size_t limit) {
  Messages_card card;
  if (history.empty()) {
    card.title = "Messages";
    card.body = "No messages";
    return card;
  }
  if (history.size() <= limit)
    card.title = "Messages (" + std::to_string(history.size()) + ")";
  else
    card.title = "Messages (" + std::to_string(limit) + " of " +
                 std::to_string(history.size()) + ")";

  const std::size_t shown = std::min(history.size(), limit);
  card.body.reserve(shown * 32);
  for (std::size_t i = 0; i < shown; ++i) {
    if (i != 0)
      card.body += '\n';
    const Message &message = history[i];
    card.body += message_label(message);
    if (!message.source.empty()) {
      card.body += " [";
      card.body += message.source;
      card.body += ']';
    }
  }
  return card;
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

  // `text` is the single-line summary of the event (spec §2): flatten a
  // caller's embedded newline before dedup compares it, or one message
  // would span several rows of the history card.
  flatten_text(text);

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

  Message message = make_message(severity, std::move(text), std::move(options));
  push_history(message);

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

std::uint64_t Notifications::record(Severity severity, std::string text,
                                    Message_options options) {
  // Same construction as post(), but this message never enters the visible
  // lane or the burst window: it exists for the history card only.
  flatten_text(text);
  Message message = make_message(severity, std::move(text), std::move(options));
  push_history(std::move(message));
  return history_.front().id;
}

Message Notifications::make_message(Severity severity, std::string text,
                                    Message_options options) {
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
  return message;
}

void Notifications::push_history(Message message) {
  history_.push_front(std::move(message));
  if (history_.size() > kHistory)
    history_.pop_back();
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
