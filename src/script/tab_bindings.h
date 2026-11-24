// Tab and session control: otter.tab (the multi-tab list — counts, the
// per-tab info rows and the act surface the C++ commands already own) and
// otter.session (the per-workspace session file). Registered next to the
// other binders by ApiBindings::bind_all; the app module stays free of
// sol — only this binder sees the Lua types.
//
// ERROR POLICY / PATH BASE: the shared binding_support.h helpers (guarded,
// session_guarded, read_string, resolve_path) carry the value contract —
// misuse returns false / "" / an empty table plus one warning, never a
// Lua error; queries with no editor session stay silent, mutating calls
// warn once; a relative path joins the file-tree root, the same rule
// otter.filetree.open applies, so both open entry points agree. What is
// specific to this binder:
//
// INDEX BASE: tab indices are 0-based everywhere — they are App indices,
// so otter.tab.switch_to takes exactly what tab.active_index reports and
// info rows carry the same numbers — while caret positions in the info
// rows are 1-based like the status bar.
//
// CLOSE SEMANTICS: close/close_all run through App::close_tab, so a dirty
// tab opens the Save / Don't save / Cancel card (the binding reports
// false and the user answers it) and an on_before_tab_close veto lands as
// the binding's false. close_all stops at the FIRST refusal — a dirty tab
// opens one card, reports false and ends the loop — and its loop is
// bounded by the tab list at entry: closing the last tab swaps in a fresh
// untitled one, so the list never empties and the loop can never spin.
//
// KNOWN LIMITATION (rollback scope): script/rollback.h's Snapshot does
// not cover the tab list or the session file. A failed init.lua therefore
// does not undo an otter.tab / otter.session side effect (the same
// documented limitation as workspace_bindings.h).

#pragma once

#include "script/api_bindings.h"

#include <sol/sol.hpp>

namespace otter::script {

class ScriptEngine;

// Binds otter.tab / otter.session. Constructed for the duration of
// ApiBindings::bind_all: every closure captures the engine/App by
// pointer, never the binder itself.
class Tab_bindings {
public:
  Tab_bindings(ScriptEngine &engine, std::vector<ApiEntry> *manifest);

  void bind_all(sol::state &lua);

private:
  ScriptEngine &engine_;
  std::vector<ApiEntry> *manifest_;
};

} // namespace otter::script
