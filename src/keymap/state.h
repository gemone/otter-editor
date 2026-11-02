// States: optional modal overlays on top of the always-on base keymap.
// A state owns a keymap, a text-input policy and enter/exit hooks; the
// dispatcher consults it before falling back to base. Zero active states
// is the default and perfectly legal — that is "insert mode".

#pragma once

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "key/key.h"
#include "keymap/keymap.h"

namespace otter::keymap::state {

// What happens to unmatched printable input while the state is active.
enum class Text_input_policy : std::uint8_t {
  insert,  // type into the document (the base behavior)
  swallow, // ignore — modal states take over the alphabet
  redirect // forward to the state's on_text_input (M-x's echo line)
};

struct State {
  std::string name;
  std::string display_name;
  Keymap keymap;
  std::function<void()> on_enter;
  std::function<void()> on_exit;

  Text_input_policy text_input_policy = Text_input_policy::swallow;
  std::function<void(std::string_view)> on_text_input; // redirect target
};

class StateRegistry {
public:
  // Register a state; a duplicate name throws unless override is set (the
  // replacement keeps the name, so the active-state pointer follows).
  void register_state(State s, bool override = false);
  // Remove a state; if it is active it is exited first.
  bool unregister_state(const std::string &name);

  void switch_to(const std::string &name); // throws when unknown
  void switch_to_none();
  // Back to the state active before the current one (none when there
  // wasn't one) — the echo-line exit dance lives here, once.
  void switch_back();

  State *active();
  const State *active() const;
  State *find(const std::string &name);
  const State *find(const std::string &name) const;

  // The state that was active before the current one ("" when none) —
  // M-x returns here after executing a command.
  const std::string &previous_mode() const { return previous_name_; }
  const std::string &active_name() const { return active_name_; }

  // Move `seq`'s binding from state `from` to state `to`, OR-ing the
  // remap modifier mask onto its first key — "j becomes ctrl-shift-j"
  // before you rebind plain j. Throws when either state or the binding
  // is missing (validate before mutating, per the design).
  void transfer_binding(const std::string &from, const std::string &to,
                        std::span<const key::Key> seq, std::uint8_t remap);

  std::vector<std::string> names() const;

private:
  std::unordered_map<std::string, State> states_;
  std::string active_name_; // "" = no active state
  std::string previous_name_ = "";
};

} // namespace otter::keymap::state
