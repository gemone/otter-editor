// View control: otter.panel (focus, visibility and per-panel key layers),
// otter.layout (the panel tree and its rectangles) and otter.editor's wrap
// knobs. Registered with the other binders by ApiBindings::bind_all; the
// ui/file modules stay free of sol — only this binder sees the Lua types.
//
// ERROR POLICY: expected misuse (an unknown or hidden panel, a bad binding
// row, a malformed layout spec, an out-of-range ratio) returns false / ""
// / an empty table and logs one warning. No Lua error is raised for it and
// no std::exception crosses the boundary; a rejected otter.panel.bind or
// otter.layout.set leaves the previous state untouched.
//
// KNOWN LIMITATION (rollback scope): script/rollback.h's Snapshot covers
// keymaps, states, modes, rules, slots, config, commands and aliases — it
// does NOT cover panel visibility, a panel key layer installed here, or the
// layout tree. A failed init.lua therefore does not restore those changes.
// (ScriptEngine::reload() separately drops the panel-layer rows whose
// commands died with the generation, but that is a reload concern, not the
// per-file rollback.) Extending the snapshot to them is a later detail
// (deliberately out of scope here).

#pragma once

#include "script/api_bindings.h"

#include <sol/sol.hpp>

namespace otter::script {

class ScriptEngine;

// Binds otter.panel / otter.layout and the otter.editor wrap functions.
// Constructed for the duration of ApiBindings::bind_all: every closure
// captures the engine/App by pointer, never the binder itself.
class View_bindings {
public:
  View_bindings(ScriptEngine &engine, std::vector<ApiEntry> *manifest);

  void bind_all(sol::state &lua);

private:
  ScriptEngine &engine_;
  std::vector<ApiEntry> *manifest_;
};

} // namespace otter::script
