// otter.history: read-only views and maintenance for the linear histories
// (navigation timeline, recent files, command history). Undo history has
// its own module and is not part of this surface yet.
//
// ERROR POLICY: same as the other binders — expected misuse (a negative
// index, a non-number limit, an out-of-range size) returns false / an
// empty table and logs one warning; no Lua error crosses the boundary.

#pragma once

#include "script/api_bindings.h"

#include <sol/sol.hpp>

namespace otter::script {

class ScriptEngine;

class History_bindings {
public:
  History_bindings(ScriptEngine &engine, std::vector<ApiEntry> *manifest);

  void bind_all(sol::state &lua);

private:
  ScriptEngine &engine_;
  std::vector<ApiEntry> *manifest_;
};

} // namespace otter::script
