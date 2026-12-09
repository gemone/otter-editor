// otter.git (G-K9): the Lua seam over the git kernel — the status()
// snapshot, the two async runners and cancel. sol types stay in script/;
// the App owns the transport (pending slot, generation, cancel flag), the
// engine owns the callback registry (git_jobs.h) and dispatches completions
// on the main thread.
//
// ERROR POLICY: wrong Lua types raise through sol conversion (a non-function
// cb, a non-string line); expected environmental misuse (no session, no
// repository, a bad argv) returns nil / 0 / false and logs one warning.
// No std::exception crosses into the VM.

#pragma once

#include "git/status.h"
#include "script/api_bindings.h"

#include <sol/sol.hpp>

#include <cstdint>
#include <string>

namespace otter::script {

// The §七 snapshot shape, shared by otter.git.status() and the
// on_git_status hook (one source, no drift): branch fields plus one row per
// changed file with single-letter index/worktree columns (`none` -> " ").
sol::table git_status_table(sol::state_view lua,
                            const git::Repo_status &status);

// The one-letter porcelain spelling of a Change (none -> ' ', modified 'M',
// added 'A', deleted 'D', renamed 'R', copied 'C', type_changed 'T',
// untracked '?', ignored '!', unmerged 'U').
char git_change_letter(git::Change change);

// The G-L4 custom-command context. Pure data filled from the App accessors
// at call time; `file`/`worktree_path` are UTF-8, `line` is decimal.
struct Git_context {
  std::string file;
  std::string line;
  std::string branch;
  std::string commit;
  std::string repo_root;
  std::string worktree_path;
};

// Single pass over the known {{name}} tokens; unknown tokens stay verbatim
// and values are NOT shell-quoted (callers quote: '{{file}}').
std::string substitute_git_context(std::string text,
                                   const Git_context &context);

// Binds otter.git. Constructed for the duration of ApiBindings::bind_all:
// every closure captures the engine/App by pointer, never the binder.
class Git_bindings {
public:
  Git_bindings(ScriptEngine &engine, std::vector<ApiEntry> *manifest);

  void bind_all(sol::state &lua);

private:
  ScriptEngine &engine_;
  std::vector<ApiEntry> *manifest_;
};

} // namespace otter::script
