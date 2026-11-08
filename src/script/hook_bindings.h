// otter.hook — the user-facing hook surface (ruling 4): registration on
// the global point or one mode layer, removal, and the Lua-side emitter
// that runs through the same template as the C++ call sites.

#pragma once

#include "script/api_bindings.h"

#include <sol/sol.hpp>

namespace otter::script {

// Constructed for the duration of ApiBindings::bind_all.
class Hook_bindings {
public:
  Hook_bindings(ScriptEngine &engine, std::vector<ApiEntry> *manifest);

  void bind_all(sol::state &lua);

private:
  ScriptEngine &engine_;
  std::vector<ApiEntry> *manifest_;
};

} // namespace otter::script
