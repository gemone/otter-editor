// otter.terminal: open / close / running / send / spawn. The App owns the
// built-in panel and the lazily spawned shell; this binder is a thin,
// value-returning adapter so a script can drive the terminal (run a build,
// feed a command) without touching C++ types.
//
// ERROR POLICY: identical to the other binders (binding_support.h) — expected
// misuse returns false and logs one warning, no Lua error is raised, and a
// missing editor session is a false value.

#pragma once

#include "script/api_bindings.h"

#include <sol/sol.hpp>

namespace otter::script {

class ScriptEngine;

class Terminal_bindings {
public:
  Terminal_bindings(ScriptEngine &engine, std::vector<ApiEntry> *manifest);

  void bind_all(sol::state &lua);

private:
  ScriptEngine &engine_;
  std::vector<ApiEntry> *manifest_;
};

} // namespace otter::script
