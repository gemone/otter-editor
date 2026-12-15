// Event hooks (ruling 4): per-mode callbacks fired along the mode stack
// with a boolean-false stop signal and a mergeable (once-per-frame) path.

#pragma once

#include "script/mode_key.h"
#include "script/plugin_scope.h"

#include <sol/sol.hpp>

#include <chrono>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace otter::log {
class Logger;
}

namespace otter::script {

// Fire order (design 3.7): the caller passes the canonical mode_stack
// (major first, ruling 5); candidates walk it in reverse, so minors fire
// first and the major mode's hook runs after them — any callback may veto
// what follows by returning boolean false. The global registration
// {name, ""} trails everything. A
// callback's failure is logged (rate limited: same event, 60 s) and
// propagation CONTINUES — only boolean false stops.
class HookDispatcher {
  static const otter::log::Logger log_;

public:
  // Register a callback at one registration point. Adding the same key
  // twice keeps both entries (emitted in registration order). `owner` is
  // the registering plugin's id ("" = host), re-pushed when the callback
  // runs (phase 20).
  void add(ModeKey key, sol::protected_function fn, std::string owner = {});

  // The owner stack is owned by the engine and stable for the registry's
  // lifetime; null is legal in registry-only tests.
  void set_owners(Owner_stack *owners) { owners_ = owners; }

  // Remove the first entry whose key AND function match (sol functions
  // compare by underlying reference); false when nothing matched.
  bool remove(const ModeKey &key, const sol::protected_function &fn);

  // Remove every hook of one event name, all modes (otter.event.off).
  void clear(std::string_view name);
  // Remove everything (the reload path).
  void clear();

  // True when any registration point carries this event name: the emit
  // path uses it to skip building argument tables nobody consumes.
  bool has(std::string_view name) const {
    for (const Entry &entry : entries_)
      if (entry.key.name == name)
        return true;
    return false;
  }

  // Fire the hook. Every registered callback runs in its own protected
  // call; returning boolean `false` is the only stop signal (nil, no
  // return value and any other value keep propagating). Returns true when
  // a callback stopped propagation.
  template <class... Args>
  bool emit(std::string_view name, std::span<const std::string> mode_stack,
            Args &&...args) {
    bool stopped = false;
    for (const ModeKey &key : mode_key_candidates(name, mode_stack)) {
      for (const Entry &entry : entries_) {
        if (entry.key != key)
          continue;
        // Args pass as lvalues: the same values reach every callback
        // (forwarding would move-from on the first one). The registering
        // owner is active for the call, so a permission check inside the
        // callback sees its own plugin, not the emitter.
        Plugin_scope scope(owners_, entry.owner);
        const sol::protected_function_result r = entry.fn(args...);
        if (!r.valid()) {
          const sol::error e = r;
          warn_limited(name, e.what());
          continue;
        }
        if (r.return_count() >= 1 && r.get_type(0) == sol::type::boolean &&
            !r.get<bool>(0)) {
          stopped = true;
          break; // false ends the whole walk, same-point callbacks included
        }
      }
      if (stopped)
        break;
    }
    return stopped;
  }

  // The registrations as plain rows: the rollback copies these (a copied
  // sol function is a registry reference, valid while the state lives —
  // exactly as long as the snapshot itself).
  struct Row {
    ModeKey key;
    sol::protected_function fn;
    std::string owner;
  };
  [[nodiscard]] std::vector<Row> snapshot() const;
  // Replace the whole registration set with `rows` (the rollback path).
  void restore(const std::vector<Row> &rows);

  // Mergeable events (ruling 4: no arguments, at most once per frame):
  // queue() records the name, tick_pending() fires the pending set once,
  // without arguments and along the global registration only, then clears
  // it.
  void queue(std::string_view name);
  void tick_pending();

  // For tests: how many queued-but-unfired names are pending.
  std::size_t pending_count() const { return pending_.size(); }

private:
  struct Entry {
    ModeKey key;
    sol::protected_function fn;
    std::string owner;
  };

  // At most one failure line per event name per 60 s.
  void warn_limited(std::string_view name, std::string_view detail);

  Owner_stack *owners_ = nullptr;
  std::vector<Entry> entries_;
  std::unordered_set<std::string> pending_;
  std::unordered_map<std::string, std::chrono::steady_clock::time_point>
      last_warn_;
};

} // namespace otter::script
