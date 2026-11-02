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
  const auto it = states_.find(target);
  if (it == states_.end())
    throw std::invalid_argument("unknown state: " + target);
  if (target == active_name_)
    return; // idempotent: no exit/enter churn

  if (State *cur = active()) {
    if (cur->on_exit)
      cur->on_exit();
    cur->keymap.reset_pending(); // a half-typed sequence dies with the mode
  }
  previous_name_ = active_name_;
  active_name_ = target;
  if (it->second.on_enter)
    it->second.on_enter();
}

void StateRegistry::switch_back() {
  if (previous_name_.empty())
    switch_to_none();
  else
    switch_to(previous_name_);
}

void StateRegistry::switch_to_none() {
  if (State *cur = active()) {
    if (cur->on_exit)
      cur->on_exit();
    cur->keymap.reset_pending();
  }
  previous_name_ = active_name_;
  active_name_.clear();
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
