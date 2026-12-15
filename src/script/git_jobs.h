// The pending otter.git callback registry (G-K9, D3): one main-thread map
// from a job id to the Lua callback otter.git.run_async/run_shell_async
// registered. The App owns the transport side (slot, generation, cancel
// flag); this registry owns only the sol handle, so reload() can drop every
// callback while the Lua state is still alive and a late completion becomes
// an unknown id (a no-op), never a dangling handle.
//
// THREAD CONTRACT. Every method is main-thread only: the engine dispatches
// completions from the service frame seam, never from a worker.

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

class Git_jobs {
  static const otter::log::Logger log_;

public:
  // Store the callback for `id` (a re-used id replaces the row; the engine
  // hands out monotonic ids, so that is only a defensive contract).
  // `owner` is the registering plugin's id ("" = host), re-pushed when the
  // completion fires (phase 20).
  void add(std::uint64_t id, sol::protected_function fn,
           std::string owner = {});
  bool has(std::uint64_t id) const;

  // The owner stack is owned by the engine and stable for the registry's
  // lifetime; null is legal in registry-only tests.
  void set_owners(Owner_stack *owners) { owners_ = owners; }

  // Drop the callback without invoking it (explicit cancel, reload).
  void drop(std::uint64_t id);
  void clear();

  // Erase the row FIRST, then invoke it with `args`: the callback may
  // register another job, and the map is then safe to mutate inside the
  // call. A throwing callback logs (rate limited) and is forgotten; the
  // engine and the next callback keep working.
  void complete(std::uint64_t id, sol::table args);

private:
  // At most one warning line per second: a broken callback that fires on a
  // per-frame job stream must not flood the log.
  void warn_limited(std::string_view detail);

  std::unordered_map<std::uint64_t,
                     std::pair<sol::protected_function, std::string>>
      fns_;
  Owner_stack *owners_ = nullptr;
  std::chrono::steady_clock::time_point last_warn_{};
};

} // namespace otter::script
