// Generation-tagged action callbacks for otter.message.post opts.actions.
//
// The App never stores a sol handle: a card carries a plain ref
// `(generation << 32) | id` that resolves through this registry. A reload
// bumps the generation and clears the rows, so every old ref reads as
// stale_generation instead of touching the destroyed state; a per-file
// rollback restores the pre-file rows, so a same-generation ref whose row
// vanished reads as gone.

#pragma once

#include "script/plugin_scope.h"

#include <sol/sol.hpp>

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace otter::log {
class Logger;
}

namespace otter::script {

class ActionRegistry {
  static const otter::log::Logger log_;

public:
  struct Row {
    std::uint64_t id = 0;
    std::uint64_t generation = 0;
    std::string label;
    std::string key;
    sol::protected_function run;
    std::string owner;
  };

  // Store one callback; the ref is (generation << 32) | id. Never 0.
  // `owner` is the registering plugin's id ("" = host), re-pushed when
  // the action runs (phase 20).
  std::uint64_t add(std::string label, std::string key,
                    sol::protected_function fn, std::string owner = {});
  // Resolve + call. `ran` also covers a Lua error (logged, rate-limited:
  // actions share the command-handler contract and must not throw).
  enum class Outcome { ran, stale_generation, gone };
  Outcome run(std::uint64_t ref);
  bool alive(std::uint64_t ref) const;
  // Drop one row: the context menu's wrapped callbacks are one-shot (each
  // right-click rebuilds the card), so they must not stay live after the
  // card leaves. Same generation gate as alive(): a stale or unknown ref
  // erases nothing.
  void erase(std::uint64_t ref);
  std::uint64_t generation_of(std::uint64_t ref) const { return ref >> 32; }

  std::uint64_t generation() const { return generation_; }
  // Called by reload(): ++generation_ then clear().
  void next_generation();

  void clear() { rows_.clear(); }
  std::size_t size() const { return rows_.size(); }
  // Rollback rows: a map copy; copied sol refs are valid while the state
  // lives — the snapshot dies synchronously right after restore.
  using Rows = std::unordered_map<std::uint64_t, Row>;
  Rows snapshot() const {
    if (rows_.empty())
      return {}; // most probes/files register nothing: skip the deep copy
    return rows_;
  }
  void restore(Rows rows) { rows_ = std::move(rows); }

  // The owner stack is owned by the engine and stable for the registry's
  // lifetime; null is legal in registry-only tests.
  void set_owners(Owner_stack *owners) { owners_ = owners; }

private:
  // At most one failure line per second (an action error is not fatal).
  void warn_limited(std::string_view detail);

  Rows rows_;
  Owner_stack *owners_ = nullptr;
  std::uint64_t next_id_ = 1; // monotonic, never reset
  std::uint64_t generation_ = 1;
  std::chrono::steady_clock::time_point last_warn_{};
};

} // namespace otter::script
