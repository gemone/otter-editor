// The registration-point identity shared by hooks and slots: an event name
// plus the mode it belongs to (empty mode = the global registration).

#pragma once

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace otter::script {

// One lookup point for a hook or slot. `mode` empty = global; the key
// {name, ""} is what a plain otter.event.on(name, fn) lands in.
struct ModeKey {
  std::string name;
  std::string mode;

  friend bool operator==(const ModeKey &, const ModeKey &) = default;
};

struct ModeKeyHash {
  std::size_t operator()(const ModeKey &key) const noexcept {
    return std::hash<std::string>{}(key.name + '\0' + key.mode);
  }
};

// Registration points to probe for one event name, in dispatch order.
// `mode_stack` is the canonical stack (ruling 5): the major mode at index
// 0, minors after. Walking it in REVERSE probes minors first (later-
// enabled minors win), then the major mode, then the global registration
// {name, ""} — the same minor-priority order hooks fire in and slots
// resolve in (design 3.7/4.2; rulings 4/5).
[[nodiscard]] inline std::vector<ModeKey>
mode_key_candidates(std::string_view name,
                    std::span<const std::string> mode_stack) {
  std::vector<ModeKey> order;
  order.reserve(mode_stack.size() + 1);
  for (auto it = mode_stack.rbegin(); it != mode_stack.rend(); ++it)
    order.push_back({std::string(name), *it});
  order.push_back({std::string(name), std::string{}});
  return order;
}

} // namespace otter::script
