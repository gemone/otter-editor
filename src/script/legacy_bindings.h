// The legacy otter.* surface (batch A4): the old otter::lua Binder's
// key/keymap/state/command/mx/lsp/event tables, migrated API-shape for
// API-shape so modal_vim.lua and existing init.lua files keep working
// unchanged, plus otter.mode.define (spec §3's A4 binding) and
// otter.plugin.load. The parse/expansion helpers (expand_key_name,
// flatten, resolve_command, guarded...) live here too — the one shared
// implementation the rest of src/script references.
//
// Like every binder, constructed for the duration of ApiBindings::bind_all:
// closures capture the ScriptEngine (by pointer) and never the binder.
// Every set_function sits beside its manifest row.

#pragma once

#include "script/api_bindings.h"

#include <sol/sol.hpp>

#include <string>
#include <vector>

namespace otter::app {
class App;
}

namespace otter::keymap {
class Keymap;
}

namespace otter::script {

class ScriptEngine;

// The diagnostics of one URI as a Lua table ({start, end, severity,
// message, source} rows) — the payload otter.lsp.diagnostics(path)
// returns and the on_diagnostics_changed hook receives.
sol::table diagnostics_table(app::App &app, sol::state_view lua,
                             const std::string &uri);

// One key-name from a binding table (or a plugin `keys` trigger): the
// shared expansion the rest of src/script references. See the cpp for
// the accepted shapes — including the "<leader>ot" mixed group form.
key::KeySequence expand_key_name(const std::string &name,
                                 const key::alias::Name_registry &aliases);

// Flatten one binding table into `km` with the shared expansion rules
// (nested sequences, aliases, command names and Lua functions) — the same
// path otter.keymap.bind and mode/state specs use. Also accepts the
// single-row { seq = "...", command = ... } form. Throws
// std::invalid_argument on a bad row; callers on the no-throw Lua boundary
// (otter.panel.bind) catch it and undo the partial attempt.
void flatten_bindings(app::App &app, ScriptEngine &engine, sol::table table,
                      keymap::Keymap &km);

// Binds the legacy otter.* tables onto one state. Registered LAST in
// ApiBindings::bind_all so `otter` already carries the A3 tables.
class Legacy_bindings {
  static const otter::log::Logger log_;

public:
  Legacy_bindings(ScriptEngine &engine, std::vector<ApiEntry> *manifest);

  void bind_all(sol::state &lua);

private:
  ScriptEngine &engine_;
  std::vector<ApiEntry> *manifest_;
};

} // namespace otter::script
