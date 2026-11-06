// States: optional modal overlays on top of the always-on base keymap.
// A state owns a keymap, a text-input policy and enter/exit hooks; the
// dispatcher consults it before falling back to base. Zero active states
// is the default and perfectly legal — that is "insert mode".

#pragma once

#include <cstdint>
#include <expected>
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

// Hooks report failures as values, like command handlers.
using Hook = std::function<command::Result<void>()>;
using Text_hook = std::function<command::Result<void>(std::string_view)>;

// Observer for transitions of the active state. `from`/`to` are state names
// ("" = none). Called after the registry settles, including error paths that
// left the registry in a different state, and with from == to when an active
// state object is replaced by an override. Runs on the UI thread; the hook
// must not call switch_to/switch_back/switch_to_none.
using Change_hook =
    std::function<void(std::string_view from, std::string_view to)>;

// Wrap a non-failing C++ action as a hook (the common case; Lua hooks
// come from the binder already returning command::Result).
inline Hook as_hook(std::function<void()> fn) {
  return [fn = std::move(fn)]() -> command::Result<void> {
    fn();
    return {};
  };
}
inline Text_hook as_text_hook(std::function<void(std::string_view)> fn) {
  return [fn = std::move(fn)](std::string_view text) -> command::Result<void> {
    fn(text);
    return {};
  };
}

struct State {
  std::string name;
  std::string display_name;
  Keymap keymap;
  Hook on_enter;
  Hook on_exit;

  Text_input_policy text_input_policy = Text_input_policy::swallow;
  Text_hook on_text_input; // redirect target
};

enum class Error_code {
  empty_name,
  duplicate,
  unknown_state,
  no_binding,
  invalid_binding,
  hook_failed,
};

struct Error {
  Error_code code = Error_code::empty_name;
  std::string name;   // the state the error is about
  std::string detail; // secondary context (sequence text, other state)
};

template <class T> using Result = std::expected<T, Error>;

std::string message(const Error &error);

class StateRegistry {
public:
  // Register a state; a duplicate name fails unless override is set (the
  // replacement keeps the name, so the active-state pointer follows).
  [[nodiscard]] Result<void> register_state(State s, bool override = false);
  // Remove a state; if it is active it is exited first.
  bool unregister_state(const std::string &name);

  [[nodiscard]] Result<void> switch_to(const std::string &name);
  [[nodiscard]] Result<void> switch_to_none();
  // Back to the state active before the current one (none when there
  // wasn't one) — the echo-line exit dance lives here, once.
  [[nodiscard]] Result<void> switch_back();
  // Install the transition observer (empty function clears it).
  void set_change_hook(Change_hook hook) { change_hook_ = std::move(hook); }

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
  // before you rebind plain j. Fails when either state or the binding is
  // missing (validated before any mutation, per the design).
  [[nodiscard]] Result<void> transfer_binding(const std::string &from,
                                              const std::string &to,
                                              std::span<const key::Key> seq,
                                              std::uint8_t remap);

  std::vector<std::string> names() const;

private:
  // Bodies of the public switch entry points; the wrappers notify observers
  // once, after the registry has settled (including error paths).
  Result<void> switch_to_impl(const std::string &name);
  Result<void> switch_to_none_impl();
  void notify(std::string_view from, std::string_view to);

  std::unordered_map<std::string, State> states_;
  std::string active_name_; // "" = no active state
  std::string previous_name_ = "";
  Change_hook change_hook_;
  bool notifying_ = false; // re-entrancy guard: hooks must not switch
};

} // namespace otter::keymap::state
