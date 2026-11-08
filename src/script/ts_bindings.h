// The otter.ts minimal surface (spec §2): otter.ts.spans(start, end)
// answers the focused document's syntax spans for a byte range — the raw
// {start, finish, scope} rows the render chain turns into faces, served
// from the Syntax_engine's memoized cache. Sol types never leave
// src/script; the engine resolves the App's syntax chain through the
// engine's syntax pointer (set_syntax).

#pragma once

#include "script/api_bindings.h"

#include <sol/sol.hpp>

namespace otter::script {

// Binds otter.ts.spans. Constructed for the duration of
// ApiBindings::bind_all.
class Ts_bindings {
public:
  Ts_bindings(ScriptEngine &engine, std::vector<ApiEntry> *manifest);

  void bind_all(sol::state &lua);

private:
  ScriptEngine &engine_;
  std::vector<ApiEntry> *manifest_;
};

} // namespace otter::script
