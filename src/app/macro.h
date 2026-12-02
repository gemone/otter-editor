// Macro recording storage: the raw key/text events the user produced,
// grouped by name. Recording deliberately happens at the RAW event boundary
// (App::handle_event), not inside the dispatcher: playback and internal
// paste-queue replays re-enter dispatch_key/handle_text_input and must not
// be recorded a second time.
//
// The book owns no App state: dispatch, prompts and the frame tick belong to
// App, which makes the store unit-testable without a window.

#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "key/key.h"

namespace otter::app {

struct Macro_event {
  enum class Kind : std::uint8_t { key, text };
  Kind kind = Kind::key;
  key::Key key;     // kind == key
  std::string text; // kind == text
};

class Macro_book {
public:
  // Begin recording into `name` (empty = "default"); any previous draft is
  // dropped. Recording over an existing name replaces it on stop().
  void start(std::string name);
  // Stop and commit the draft. The stop binding is the same key that starts
  // recording, so the trailing unmodified `q` key event is a stop marker,
  // not part of the macro.
  void stop();
  bool recording() const { return !recording_.empty(); }
  const std::string &recording_name() const { return recording_; }

  void record_key(const key::Key &key);
  void record_text(std::string text);

  // The events under `name`, or null when the name is unset.
  const std::vector<Macro_event> *find(std::string_view name) const;
  // Names in stable (lexicographic) order.
  std::vector<std::string> names() const;
  void clear();
  // The most recently recorded or played macro ("@"), empty when none.
  const std::string &last() const { return last_; }
  void set_last(std::string name) { last_ = std::move(name); }

private:
  std::map<std::string, std::vector<Macro_event>> macros_;
  std::vector<Macro_event> draft_;
  std::string recording_;
  std::string last_;
};

} // namespace otter::app
