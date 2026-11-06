#include "keymap/state.h"

#include <utility>

namespace otter::keymap::state {

std::string message(const Error &error) {
  switch (error.code) {
  case Error_code::empty_name:
    return "state name must not be empty";
  case Error_code::duplicate:
    return "duplicate state: '" + error.name + "'";
  case Error_code::unknown_state:
    return "unknown state: '" + error.name + "'";
  case Error_code::no_binding:
    return "no binding at '" + error.detail + "' in state '" + error.name + "'";
  case Error_code::invalid_binding:
    return "cannot bind '" + error.detail + "' in state '" + error.name + "'";
  case Error_code::hook_failed:
    return "state '" + error.name + "' hook failed: " + error.detail;
  }
  return "invalid state operation";
}

Result<void> StateRegistry::register_state(State s, bool override) {
  if (s.name.empty())
    return std::unexpected(Error{Error_code::empty_name, ""});
  const auto [it, inserted] = states_.try_emplace(s.name, std::move(s));
  if (!inserted) {
    if (!override)
      return std::unexpected(Error{Error_code::duplicate, it->first});
    // name-keyed: the active pointer (if any) now sees the replacement —
    // no on_enter fires, the swap is transparent by design. Observers still
    // need to see it: the policy/keymap under the active name just changed.
    it->second = std::move(s);
    if (it->first == active_name_)
      notify(it->first, it->first);
  }
  return {};
}

void StateRegistry::notify(std::string_view from, std::string_view to) {
  if (!change_hook_ || notifying_)
    return; // a nested switch from inside a hook: the outer one reports
  notifying_ = true;
  change_hook_(from, to);
  notifying_ = false;
}

bool StateRegistry::unregister_state(const std::string &name) {
  if (!states_.contains(name))
    return false;
  if (active_name_ == name)
    (void)switch_to_none(); // removal is best effort; the name is cleared
  states_.erase(name);
  return true;
}

Result<void> StateRegistry::switch_to(const std::string &name) {
  const std::string before = active_name_;
  Result<void> result = switch_to_impl(name);
  if (active_name_ != before)
    notify(before, active_name_);
  return result;
}

Result<void> StateRegistry::switch_to_impl(const std::string &name) {
  // copy first: callers pass previous_mode(), which aliases the member
  // this function reassigns (the reference would flip to the outgoing
  // state's name mid-flight and reinstall it)
  const std::string target = name;
  if (!states_.contains(target))
    return std::unexpected(Error{Error_code::unknown_state, target});
  if (target == active_name_)
    return {}; // idempotent: no exit/enter churn

  const std::string outgoing = active_name_;
  previous_name_ = outgoing;
  // Clear the active name and copy the hooks out BEFORE running them: an
  // on_exit may register (rehash) or remove states, which invalidates any
  // State pointer or iterator held across the call.
  if (!outgoing.empty()) {
    const auto cur = states_.find(outgoing);
    if (cur != states_.end()) {
      Hook exit_hook = cur->second.on_exit;
      cur->second.keymap.reset_pending(); // a half-typed sequence dies here
      active_name_.clear();
      if (exit_hook) {
        auto ran = exit_hook();
        if (!ran)
          return std::unexpected(Error{Error_code::hook_failed, outgoing,
                                       command::message(ran.error())});
      }
    } else {
      active_name_.clear(); // registry already lost it: nothing to exit
    }
  }
  // Re-find: a hook may have added states (rehash) or removed the target.
  const auto it = states_.find(target);
  if (it == states_.end())
    return {}; // the outgoing hook removed it: stay in no state
  Hook enter_hook = it->second.on_enter;
  active_name_ = target;
  if (enter_hook) {
    auto ran = enter_hook();
    if (!ran)
      return std::unexpected(Error{Error_code::hook_failed, target,
                                   command::message(ran.error())});
  }
  return {};
}

Result<void> StateRegistry::switch_back() {
  if (previous_name_.empty())
    return switch_to_none();
  return switch_to(previous_name_);
}

Result<void> StateRegistry::switch_to_none() {
  const std::string before = active_name_;
  Result<void> result = switch_to_none_impl();
  if (active_name_ != before)
    notify(before, active_name_);
  return result;
}

Result<void> StateRegistry::switch_to_none_impl() {
  const std::string outgoing = active_name_;
  previous_name_ = outgoing;
  active_name_.clear(); // before the hook: it may rehash or remove states
  if (outgoing.empty())
    return {};
  const auto cur = states_.find(outgoing);
  if (cur == states_.end())
    return {};
  Hook exit_hook = cur->second.on_exit;
  cur->second.keymap.reset_pending();
  if (exit_hook) {
    auto ran = exit_hook();
    if (!ran)
      return std::unexpected(Error{Error_code::hook_failed, outgoing,
                                   command::message(ran.error())});
  }
  return {};
}

State *StateRegistry::active() {
  if (active_name_.empty())
    return nullptr;
  return &states_.at(active_name_);
}

const State *StateRegistry::active() const {
  return const_cast<StateRegistry *>(this)->active();
}

State *StateRegistry::find(const std::string &name) {
  const auto it = states_.find(name);
  return it == states_.end() ? nullptr : &it->second;
}

const State *StateRegistry::find(const std::string &name) const {
  return const_cast<StateRegistry *>(this)->find(name);
}

Result<void> StateRegistry::transfer_binding(const std::string &from,
                                             const std::string &to,
                                             std::span<const key::Key> seq,
                                             std::uint8_t remap) {
  if (!find(from))
    return std::unexpected(Error{Error_code::unknown_state, from, to});
  if (!find(to))
    return std::unexpected(Error{Error_code::unknown_state, to, from});
  if (seq.empty())
    return std::unexpected(Error{Error_code::no_binding, from, ""});
  State *src = find(from);
  State *dst = find(to);
  const auto id = src->keymap.lookup(seq);
  if (!id)
    return std::unexpected(
        Error{Error_code::no_binding, from, key::format_seq(seq)});

  // bind first (cannot fail on a valid sequence/id), then release the
  // source: a failed validation leaves the registry untouched
  key::KeySequence moved(seq.begin(), seq.end());
  moved.front().mods = static_cast<std::uint8_t>(moved.front().mods | remap);
  if (!dst->keymap.bind(moved, *id))
    return std::unexpected(
        Error{Error_code::invalid_binding, to, key::format_seq(moved)});
  src->keymap.unbind(seq);
  return {};
}

std::vector<std::string> StateRegistry::names() const {
  std::vector<std::string> out;
  out.reserve(states_.size());
  for (const auto &[name, s] : states_)
    out.push_back(name);
  return out;
}

} // namespace otter::keymap::state
