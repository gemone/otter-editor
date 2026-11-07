// otter.editor — batch A exposes only the focused-document surface:
// focused_doc() (the doc object), path() and line_count() (computed from
// the focused document, throwing "no focused document" when none).
// caret()/selection()/mode() join in batch B through the Editor channel.

#pragma once

#include "script/api_bindings.h"

#include <sol/sol.hpp>

namespace otter::script {

// Binds the otter.editor table. Constructed for the duration of
// ApiBindings::bind_all.
class Editor_bindings {
public:
  Editor_bindings(ScriptEngine &engine, std::vector<ApiEntry> *manifest);

  void bind_all(sol::state &lua);

private:
  ScriptEngine &engine_;
  std::vector<ApiEntry> *manifest_;
};

} // namespace otter::script
