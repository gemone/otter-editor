#include "keymap/state.h"

#include <stdexcept>
#include <utility>

namespace otter::keymap::state {

void StateRegistry::register_state(State s, bool override) {
  if (s.name.empty())
    throw std::invalid_argument("state name must not be empty");
  const auto [it, inserted] = states_.try_emplace(s.name, std::move(s));
  if (!inserted) {
    if (!override)
      throw std::invalid_argument("duplicate state: " + it->first);
    // name-keyed: the active pointer (if any) now sees the replacement —
    // no on_enter fires, the swap is transparent by design
    it->second = std::move(s);
  }
}

bool StateRegistry::unregister_state(const std::string &name) {
  if (!states_.contains(name))
    return false;
  if (active_name_ == name)
    switch_to_none();
  states_.erase(name);
  return true;
}

void StateRegistry::switch_to(const std::string &name) {
  // copy first: callers pass previous_mode(), which aliases the member
  // this function reassigns (the reference would flip to the outgoing
  // state's name mid-flight and reinstall it)
  const std::string target = name;
  if (!states_.contains(target))
    throw std::invalid_argument("unknown state: " + target);
  if (target == active_name_)
    return; // idempotent: no exit/enter churn

  previous_name_ = active_name_;
  // Clear the active name and copy the hooks out BEFORE running them: an
  // on_exit may register (rehash) or remove states, which invalidates any
  // State pointer or iterator held across the call.
  if (!active_name_.empty()) {
    const auto cur = states_.find(active_name_);
    if (cur != states_.end()) {
      std::function<void()> exit_hook = cur->second.on_exit;
      cur->second.keymap.reset_pending(); // a half-typed sequence dies here
      active_name_.clear();
      if (exit_hook)
        exit_hook();
    } else {
      active_name_.clear(); // registry already lost it: nothing to exit
    }
  }
  // Re-find: a hook may have added states (rehash) or removed the target.
  const auto it = states_.find(target);
  if (it == states_.end())
    return; // the outgoing hook removed it: stay in no state
  std::function<void()> enter_hook = it->second.on_enter;
  active_name_ = target;
  if (enter_hook)
    enter_hook();
}

void StateRegistry::switch_back() {
  if (previous_name_.empty())
    switch_to_none();
  else
    switch_to(previous_name_);
}

void StateRegistry::switch_to_none() {
  const std::string outgoing = active_name_;
  previous_name_ = outgoing;
  active_name_.clear(); // before the hook: it may rehash or remove states
  if (outgoing.empty())
    return;
  const auto cur = states_.find(outgoing);
  if (cur == states_.end())
    return;
  std::function<void()> exit_hook = cur->second.on_exit;
  cur->second.keymap.reset_pending();
  if (exit_hook)
    exit_hook();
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

void StateRegistry::transfer_binding(const std::string &from,
                                     const std::string &to,
                                     std::span<const key::Key> seq,
                                     std::uint8_t remap) {
  State *src = find(from);
  State *dst = find(to);
  if (!src || !dst)
    throw std::invalid_argument("transfer: unknown state");
  const auto id = src->keymap.lookup(seq);
  if (!id)
    throw std::invalid_argument("transfer: no binding at that sequence");
  src->keymap.unbind(seq);

  key::KeySequence moved(seq.begin(), seq.end());
  moved.front().mods = static_cast<std::uint8_t>(moved.front().mods | remap);
  dst->keymap.bind(moved, *id);
}

std::vector<std::string> StateRegistry::names() const {
  std::vector<std::string> out;
  out.reserve(states_.size());
  for (const auto &[name, s] : states_)
    out.push_back(name);
  return out;
}

} // namespace otter::keymap::state
