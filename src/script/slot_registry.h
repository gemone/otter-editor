// Editor ask-points (ruling 13): the first slot found along the mode stack
// answers, with a three-state result (value / nil / error).

#pragma once

#include "script/mode_key.h"
#include "script/plugin_scope.h"

#include <sol/sol.hpp>

#include <chrono>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace otter::log {
class Logger;
}

namespace otter::script {

// The outcome of one slot invocation (ruling 13). The contract mapping —
// error → C++ default, nil → next link in the default chain (hover: Lua →
// LSP → none) — is the CALLER's job; invoke only reports the state.
struct Slot_result {
  enum class Status { value, nil, error };

  Status status = Status::nil;
  // Valid only when status == value: the Lua call's return values.
  sol::protected_function_result value;
  // The script error, when status == error.
  std::string error_text;
};

class SlotRegistry {
  static const otter::log::Logger log_;

public:
  // One function per registration point: re-registering REPLACES.
  // `owner` is the registering plugin's id ("" = host), re-pushed when the
  // slot runs (phase 20).
  void register_slot(ModeKey key, sol::protected_function fn,
                     std::string owner = {});
  void unregister_slot(const ModeKey &key);
  bool has_slot(const ModeKey &key) const;

  // The owner stack is owned by the engine and stable for the registry's
  // lifetime; null is legal in registry-only tests.
  void set_owners(Owner_stack *owners) { owners_ = owners; }
  // Whether ANY registration point answers `name` (any mode layer) — the
  // no-slot fast path's one name-only scan per rebuild: the tab bar's
  // per-tab ask is skipped entirely (zero Lua work per frame) when
  // nothing registered tabbar.render.
  bool has_named_slot(std::string_view name) const;
  // Remove everything (the reload path).
  void clear() { slots_.clear(); }

  // The registrations as plain rows (rollback copies, like the hook
  // dispatcher's).
  struct Row {
    ModeKey key;
    sol::protected_function fn;
    std::string owner;
  };
  [[nodiscard]] std::vector<Row> snapshot() const;
  // Replace the whole registration set with `rows` (the rollback path).
  void restore(const std::vector<Row> &rows);

  // Ask the slot. Candidates walk the mode stack in reverse (major mode
  // first, global {name, ""} last); the FIRST registered slot answers.
  // A miss is Status::nil; a raising slot is Status::error (the text is
  // carried and logged, at most one line per key per 60 s).
  template <class... Args>
  Slot_result invoke(std::string_view name,
                     std::span<const std::string> mode_stack, Args &&...args) {
    for (const ModeKey &key : mode_key_candidates(name, mode_stack)) {
      const auto it = slots_.find(key);
      if (it == slots_.end())
        continue;
      // The registering owner is active for the answer, so a permission
      // check inside the slot sees its own plugin, not the caller.
      Plugin_scope scope(owners_, it->second.owner);
      sol::protected_function_result r = it->second.fn(args...);
      if (!r.valid()) {
        const sol::error e = r;
        warn_limited(key, e.what());
        Slot_result failed;
        failed.status = Slot_result::Status::error;
        failed.error_text = e.what();
        return failed;
      }
      if (r.return_count() == 0 || r.get_type(0) == sol::type::lua_nil) {
        Slot_result empty;
        empty.status = Slot_result::Status::nil;
        return empty;
      }
      Slot_result answered;
      answered.status = Slot_result::Status::value;
      answered.value = std::move(r);
      return answered;
    }
    return Slot_result{}; // nothing registered: the default chain continues
  }

private:
  struct Entry {
    sol::protected_function fn;
    std::string owner;
  };

  // At most one failure line per registration point per 60 s.
  void warn_limited(const ModeKey &key, std::string_view detail);

  Owner_stack *owners_ = nullptr;
  std::unordered_map<ModeKey, Entry, ModeKeyHash> slots_;
  std::unordered_map<ModeKey, std::chrono::steady_clock::time_point,
                     ModeKeyHash>
      last_warn_;
};

} // namespace otter::script
