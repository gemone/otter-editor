#pragma once

#include <chrono>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>

namespace otter::app {

// Message severities: the level decides the colour, the default lifetime and
// the priority when several messages compete for the one visible slot.
enum class Severity { info, success, warn, error };

// Per-message options. `duration_ms == 0` means the severity's default; a
// sticky message (errors by default) ignores its countdown entirely.
struct Message_options {
  std::string detail;
  std::string source;
  std::uint32_t duration_ms = 0;
};

// One user-facing message. The center owns these; drawing only reads them.
struct Message {
  std::uint64_t id = 0;
  Severity severity = Severity::info;
  std::string text;
  std::string detail;
  std::string source;
  std::uint32_t duration_ms = 0; // resolved lifetime; 0 = sticky
  std::uint32_t remaining_ms = 0;
  std::size_t count = 1; // identical posts collapse into one with a count
};

// The message lane's one-line label: a severity marker, the text and the
// dedup count. Shared by the status lane and the history card, and pure so
// the tests can pin the exact bytes.
std::string message_label(const Message &message);

// How many history entries the `M-x messages` card shows, and the Lua
// `otter.message.history(n)` default: the newest slice, more than a card
// can fit, so the two views cannot drift apart.
inline constexpr std::size_t kHistory_view = 20;

// The `M-x messages` card: a plain-text snapshot of the history, newest
// first, capped to kHistory_view entries. Pure so the tests pin the exact
// bytes stored; the popup drawer interprets the body as Markdown when it
// renders (plain log lines are unchanged).
struct Messages_card {
  std::string title;
  std::string body;
};
Messages_card history_card(const std::deque<Message> &history,
                           std::size_t limit = kHistory_view);

// The message center: ONE visible toast, a priority queue behind it, a
// bounded history, dedup and burst limiting. Time is advanced explicitly by
// tick() so tests drive it without sleeping.
class Notifications {
public:
  using Clock = std::chrono::steady_clock;

  static constexpr std::uint32_t kMin_ms = 300;
  static constexpr std::uint32_t kMax_ms = 30000;
  static constexpr std::size_t kHistory = 100;
  // Burst limiter: at most this many posts reach the queue per second; the
  // rest collapse into one "N more messages" info line (history keeps all).
  static constexpr unsigned kPosts_per_second = 5;

  // Post a message; returns its id (0 when burst-dropped).
  std::uint64_t post(Severity severity, std::string text,
                     Message_options options = {});
  // History-only insert: same Message shape, no visible slot, no burst
  // limiter, no dedup. dismiss(id) on such an id returns false.
  std::uint64_t record(Severity severity, std::string text,
                       Message_options options = {});
  // Drop one message (visible or queued) by id; false when it is gone.
  bool dismiss(std::uint64_t id);
  // Drop whatever owns the visible slot (Esc); false when nothing was shown.
  bool dismiss_current();

  // Advance the countdown. `paused` freezes it (the user is typing in the
  // command line, or a bulk paste/replace is running). Returns true when the
  // visible message changed, so the caller can repaint.
  bool tick(Clock::time_point now, bool paused);

  const Message *current() const { return current_ ? &*current_ : nullptr; }
  std::size_t queued() const { return queue_.size(); }
  // Newest first.
  const std::deque<Message> &history() const { return history_; }
  void clear();

  static std::uint32_t default_duration(Severity severity);
  static const char *severity_name(Severity severity);

private:
  void promote();
  static int priority(Severity severity);
  // One Message built from the caller's fields (post and record share it).
  Message make_message(Severity severity, std::string text,
                       Message_options options);
  // Push into the history ring and trim it to kHistory.
  void push_history(Message message);

  std::uint64_t next_id_ = 1;
  std::optional<Message> current_;
  std::deque<Message> queue_;
  std::deque<Message> history_;
  std::optional<Clock::time_point> last_tick_;
  // Burst window state.
  std::optional<Clock::time_point> burst_start_;
  unsigned burst_count_ = 0;
  unsigned burst_suppressed_ = 0;
};

} // namespace otter::app
