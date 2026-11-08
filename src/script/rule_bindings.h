// The rule driver's Lua-facing side (rulings 2/3): otter.rules is the
// user-facing registration surface (register/unregister/enable/disable/
// list, forwarding the RuleRegistry), otter._internal.rules enumerates
// the registry (should_run-filtered for the focused document) and
// otter._internal.rule_error rate-limits rule failure logs. The
// execution loop itself is the embedded Lua chunk below — the engine's
// run_visible_rules makes one budgeted protected call into it per frame.

#pragma once

#include "script/api_bindings.h"

#include <sol/sol.hpp>

namespace otter::log {
class Logger;
}

namespace otter::script {

// Binds otter._internal.rules / rule_error and installs the Lua
// execution loop. Constructed for the duration of ApiBindings::bind_all.
class Rule_bindings {
  static const otter::log::Logger log_;

public:
  Rule_bindings(ScriptEngine &engine, std::vector<ApiEntry> *manifest);

  void bind_all(sol::state &lua);

private:
  ScriptEngine &engine_;
  std::vector<ApiEntry> *manifest_;
};

} // namespace otter::script
