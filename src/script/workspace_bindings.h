// Workspace control: otter.filetree (root, selection, navigation and icon
// overrides), otter.file (direct file operations), otter.output (the log
// view) and otter.fuzzy (the background index). Registered next to the other
// binders by ApiBindings::bind_all; the ui/file modules stay free of sol —
// only this binder sees the Lua types.
//
// ERROR POLICY: identical to view_bindings. Expected misuse (a non-string
// path, an empty path, a malformed icon row, an unreachable node, a missing
// file) returns false / "" / an empty table and logs one warning. No Lua
// error is raised and no std::exception crosses the boundary. Queries with no
// editor session (app == nullptr) return the fallback silently; mutating
// calls warn once.
//
// PATH BASE: every path argument resolves relative to file_tree().root()
// (otter.filetree.set_root is the exception — it takes a path relative to the
// process cwd). That keeps a script's file references independent of the
// process working directory.
//
// DIRECT OPERATIONS: otter.file calls file::operations directly with no
// prompt or confirmation — the Lua caller owns its UX. new creates a FILE,
// copy refuses directories and delete removes only an EMPTY directory, which
// are the operations.h contracts. On failure the operation's message lands in
// the App status notice.
//
// KNOWN LIMITATION (rollback scope): script/rollback.h's Snapshot does not
// cover the tree root, the selection, icon overrides, panel visibility or
// filesystem side effects. A failed init.lua therefore does not undo them
// (the same documented limitation as view_bindings.h).
//
// FUZZY READINESS: otter.fuzzy.search/ready return their empty/false value
// while the published index belongs to a different root (set_root does not
// rebuild it). otter.fuzzy.rebuild() is the explicit refresh; opening the
// finder also rebuilds lazily.

#pragma once

#include "script/api_bindings.h"

#include <sol/sol.hpp>

namespace otter::script {

class ScriptEngine;

// Binds otter.filetree / otter.file / otter.output / otter.fuzzy.
// Constructed for the duration of ApiBindings::bind_all: every closure
// captures the engine/App by pointer, never the binder itself.
class Workspace_bindings {
public:
  Workspace_bindings(ScriptEngine &engine, std::vector<ApiEntry> *manifest);

  void bind_all(sol::state &lua);

private:
  ScriptEngine &engine_;
  std::vector<ApiEntry> *manifest_;
};

} // namespace otter::script
