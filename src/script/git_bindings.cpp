#include "script/git_bindings.h"

#include "app/app.h"
#include "git/cache.h"
#include "git/patch.h"
#include "script/binding_support.h"
#include "script/git_jobs.h"
#include "script/script.h"
#include "ui/git_view.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace otter::script {

namespace {

// The G-L4 context for one run_shell_async call. `branch`/`commit` come
// from the INSTALLED snapshot ("" when cold or detached); `repo_root` is
// the cache's bound root, `worktree_path` the workspace root — the two may
// be a subdirectory apart.
Git_context git_context_for(app::App &app) {
  Git_context context;
  context.file = app.canon_path_or_same(app.session_path());
  context.line = std::to_string(app.current_cursor_line());
  if (git::State_cache *cache = app.git_cache(); cache != nullptr) {
    if (cache->get()) {
      context.branch = cache->get()->branch.head;
      context.commit = cache->get()->branch.oid;
    }
    if (cache->root())
      context.repo_root = path_to_utf8(*cache->root()).value_or("");
  }
  context.worktree_path = app.workspace_root_string();
  return context;
}

// The shared run registration: mint the id, store the callback, hand the
// job to the App. A refused submission drops the callback and reports 0.
template <class Submit>
std::uint64_t start_git_job(ScriptEngine &engine, app::App &app,
                            sol::protected_function callback, Submit &&submit) {
  const std::uint64_t id = engine.next_git_job();
  Git_jobs *jobs = engine.git_jobs();
  if (jobs == nullptr)
    return 0;
  jobs->add(id, std::move(callback));
  if (!submit(id)) {
    jobs->drop(id);
    return 0;
  }
  return id;
}

// The active tab label in the contract's spelling ("status", "branches",
// "remotes"), or empty when the view has no such tab.
std::string active_panel_tab(const ui::Git_view &panel) {
  const std::vector<std::string> &tabs = panel.tabs();
  const std::size_t active = panel.active_tab();
  if (active >= tabs.size())
    return {};
  std::string name = tabs[active];
  std::transform(name.begin(), name.end(), name.begin(),
                 [](unsigned char c) {
                   return static_cast<char>(std::tolower(c));
                 });
  return name;
}

} // namespace

sol::table git_status_table(sol::state_view lua,
                            const git::Repo_status &status) {
  sol::table out = lua.create_table();

  sol::table branch = lua.create_table();
  branch["head"] = status.branch.head;
  branch["detached"] = status.branch.detached;
  branch["oid"] = status.branch.oid;
  branch["upstream"] = status.branch.upstream;
  branch["ahead"] = status.branch.ahead;
  branch["behind"] = status.branch.behind;
  branch["merging"] = status.branch.merging;
  branch["rebasing"] = status.branch.rebasing;
  branch["cherry_picking"] = status.branch.cherry_picking;
  // No model field / REVERT_HEAD wiring yet (D8): the key stays truthful.
  branch["reverting"] = false;
  out["branch"] = branch;

  sol::table files = lua.create_table();
  int row = 1;
  for (const git::File_status &file : status.files) {
    sol::table entry = lua.create_table();
    entry["path"] = file.path;
    entry["index"] = std::string(1, git_change_letter(file.index));
    entry["worktree"] = std::string(1, git_change_letter(file.worktree));
    entry["unmerged"] = file.unmerged;
    // A rename/copy carries the source path; every other row omits the key.
    if (!file.orig_path.empty())
      entry["orig_path"] = file.orig_path;
    files[row++] = entry;
  }
  out["files"] = files;
  return out;
}

char git_change_letter(git::Change change) {
  switch (change) {
  case git::Change::none:
    return ' ';
  case git::Change::modified:
    return 'M';
  case git::Change::added:
    return 'A';
  case git::Change::deleted:
    return 'D';
  case git::Change::renamed:
    return 'R';
  case git::Change::copied:
    return 'C';
  case git::Change::type_changed:
    return 'T';
  case git::Change::untracked:
    return '?';
  case git::Change::ignored:
    return '!';
  case git::Change::unmerged:
    return 'U';
  }
  return ' ';
}

std::string substitute_git_context(std::string text,
                                   const Git_context &context) {
  struct Token {
    std::string_view name;
    const std::string *value;
  };
  const Token tokens[] = {
      {"file", &context.file},
      {"line", &context.line},
      {"branch", &context.branch},
      {"commit", &context.commit},
      {"repo_root", &context.repo_root},
      {"worktree_path", &context.worktree_path},
  };

  std::string out;
  std::size_t pos = 0;
  while (pos < text.size()) {
    const std::size_t open = text.find("{{", pos);
    if (open == std::string::npos) {
      out.append(text, pos, std::string::npos);
      break;
    }
    out.append(text, pos, open - pos);
    const std::size_t close = text.find("}}", open + 2);
    if (close == std::string::npos) {
      // An unterminated opener is text, not a token.
      out.append(text, open, std::string::npos);
      break;
    }
    const std::string_view name(text.data() + open + 2, close - open - 2);
    bool replaced = false;
    for (const Token &token : tokens) {
      if (name == token.name) {
        out += *token.value;
        replaced = true;
        break;
      }
    }
    if (!replaced)
      out.append(text, open, close + 2 - open); // unknown stays verbatim
    pos = close + 2;
  }
  return out;
}

Git_bindings::Git_bindings(ScriptEngine &engine,
                           std::vector<ApiEntry> *manifest)
    : engine_(engine), manifest_(manifest) {}

void Git_bindings::bind_all(sol::state &lua) {
  // Closures capture the engine/App by pointer — never `this` (the binder
  // dies when bind_all returns).
  ScriptEngine &engine = engine_;
  std::vector<ApiEntry> *manifest = manifest_;
  app::App *app = engine.app();

  sol::table otter = lua["otter"].get_or_create<sol::table>();
  sol::table git = otter["git"].get_or_create<sol::table>();

  // otter.git.status(): nil when no session, no kernel (OTTER_NO_GIT), no
  // bound repository, or no snapshot installed yet. ensure_fresh() only
  // queues; the installed snapshot is the answer (D2).
  git.set_function("status", [app](sol::this_state ts) -> sol::object {
    sol::state_view view(ts);
    return guarded(
        "otter.git.status", sol::make_object(view, sol::lua_nil),
        [&]() -> sol::object {
          if (app == nullptr)
            return sol::make_object(view, sol::lua_nil);
          git::Client *client = app->git_client();
          git::State_cache *cache = app->git_cache();
          if (client == nullptr || cache == nullptr || !cache->root())
            return sol::make_object(view, sol::lua_nil);
          cache->ensure_fresh();
          if (!cache->get())
            return sol::make_object(view, sol::lua_nil);
          git::Repo_status copy = *cache->get();
          app->git_fill_operation_flags(copy.branch);
          return sol::make_object(view, git_status_table(view, copy));
        });
  });
  record_api_entry(manifest, "git.status", "", "table|nil");

  // otter.git.panel_selection(): the selected row of the panel's ACTIVE tab,
  // or nil. The tab drives the shape: the Status table keeps its porcelain
  // fields, Branches answer {tab, name}, History {tab, oid, subject}, Stash
  // {tab, ref, message}, Worktrees the branch/state tuple, and Remotes have
  // no selection concept. A header (and a missing panel) answers nil.
  git.set_function("panel_selection", [app](sol::this_state ts) -> sol::object {
    sol::state_view view(ts);
    return guarded(
        "otter.git.panel_selection", sol::make_object(view, sol::lua_nil),
        [&]() -> sol::object {
          if (app == nullptr)
            return sol::make_object(view, sol::lua_nil);
          const ui::Git_view *panel = app->git_panel_view();
          if (panel == nullptr)
            return sol::make_object(view, sol::lua_nil);
          const std::string tab = active_panel_tab(*panel);
          if (tab != "status" && tab != "branches" && tab != "history" &&
              tab != "stash" && tab != "worktrees")
            return sol::make_object(view, sol::lua_nil);
          const std::vector<ui::Git_view::Row> &rows = panel->rows();
          const std::size_t selected = panel->selected();
          if (selected >= rows.size() || rows[selected].header)
            return sol::make_object(view, sol::lua_nil);
          const ui::Git_view::Row &row = rows[selected];
          sol::table out = view.create_table();
          out["tab"] = tab;
          if (tab == "branches") {
            out["name"] = row.name;
            return sol::make_object(view, out);
          }
          if (tab == "history") {
            out["oid"] = row.id;
            out["subject"] = row.subject;
            return sol::make_object(view, out);
          }
          if (tab == "stash") {
            out["ref"] = row.id;
            out["message"] = row.message;
            return sol::make_object(view, out);
          }
          if (tab == "worktrees") {
            out["path"] = row.id;
            out["branch"] = row.branch;
            out["current"] = row.current;
            out["dirty"] = row.dirty;
            out["locked"] = row.locked;
            return sol::make_object(view, out);
          }
          out["path"] = row.path;
          out["index"] = std::string(1, row.index);
          out["worktree"] = std::string(1, row.worktree);
          out["unmerged"] = row.unmerged;
          out["group"] = row.unmerged
                             ? "conflicts"
                             : (row.index != ' ' ? "staged" : "unstaged");
          return sol::make_object(view, out);
        });
  });
  record_api_entry(manifest, "git.panel_selection", "", "table|nil");

  // otter.git.refresh_status(): a non-clearing refetch (true when a
  // repository is bound and a job was submitted).
  git.set_function("refresh_status", [app]() -> bool {
    return session_guarded("otter.git.refresh_status", app, false,
                           [&]() -> bool { return app->git_refresh_status(); });
  });
  record_api_entry(manifest, "git.refresh_status", "", "boolean");

  // otter.git.read_only(): the workspace-lock mode (D13). A getter: no
  // session is a silent false, not misuse.
  git.set_function("read_only", [app]() -> bool {
    return guarded("otter.git.read_only", false,
                   [&]() -> bool { return app != nullptr && app->read_only(); });
  });
  record_api_entry(manifest, "git.read_only", "", "boolean");

  // otter.git.panel_toggle(): the plugin's way to show the Status panel.
  git.set_function("panel_toggle", [app]() -> bool {
    return session_guarded("otter.git.panel_toggle", app, false,
                           [&]() -> bool { return app->git_panel_toggle(); });
  });
  record_api_entry(manifest, "git.panel_toggle", "", "boolean");

  // otter.git.run_async(args, cb): `git <args>` on the local lane. argv
  // never splits; a bad table is a value contract, not a Lua error.
  git.set_function(
      "run_async",
      [app, &engine](sol::object args_obj,
                     sol::protected_function cb) -> std::uint64_t {
        return guarded(
            "otter.git.run_async", std::uint64_t{0}, [&]() -> std::uint64_t {
              if (app == nullptr) {
                log_.warning("otter.git.run_async: no editor session");
                return 0;
              }
              if (args_obj.get_type() != sol::type::table) {
                log_.warning("otter.git.run_async: args must be a table");
                return 0;
              }
              const sol::table table = args_obj.as<sol::table>();
              const std::size_t count = table.size();
              if (count > 256) {
                log_.warning("otter.git.run_async: at most 256 arguments");
                return 0;
              }
              std::vector<std::string> argv;
              argv.reserve(count);
              for (std::size_t i = 1; i <= count; ++i) {
                const sol::object item = table[i];
                if (item.get_type() != sol::type::string) {
                  log_.warning("otter.git.run_async: args[{}] must "
                               "be a string",
                               i);
                  return 0;
                }
                argv.push_back(item.as<std::string>());
              }
              return start_git_job(
                  engine, *app, std::move(cb), [app, &argv](std::uint64_t id) {
                    return app->git_run_argv(id, std::move(argv));
                  });
            });
      });
  record_api_entry(manifest, "git.run_async", "args:table, cb:function",
                   "integer");

  // otter.git.run_shell_async(line, cb): the platform shell with the G-L4
  // {{token}} substitution applied first.
  git.set_function(
      "run_shell_async",
      [app, &engine](const std::string &line,
                     sol::protected_function cb) -> std::uint64_t {
        return guarded(
            "otter.git.run_shell_async", std::uint64_t{0},
            [&]() -> std::uint64_t {
              if (app == nullptr) {
                log_.warning("otter.git.run_shell_async: no editor session");
                return 0;
              }
              std::string command =
                  substitute_git_context(line, git_context_for(*app));
              return start_git_job(engine, *app, std::move(cb),
                                   [app, &command](std::uint64_t id) {
                                     return app->git_run_shell(
                                         id, std::move(command));
                                   });
            });
      });
  record_api_entry(manifest, "git.run_shell_async", "line:string, cb:function",
                   "integer");

  // otter.git.cancel(id): drop the callback and mark the App entry. The
  // process is not killed (Client has no per-job cancel); a running command
  // finishes or times out and its result is discarded.
  git.set_function("cancel", [app, &engine](long long id) -> bool {
    return guarded("otter.git.cancel", false, [&]() -> bool {
      if (app == nullptr || id <= 0)
        return false;
      const std::uint64_t job = static_cast<std::uint64_t>(id);
      if (!app->git_cancel_job(job))
        return false;
      if (Git_jobs *jobs = engine.git_jobs())
        jobs->drop(job);
      return true;
    });
  });
  record_api_entry(manifest, "git.cancel", "id:integer", "boolean");

  // otter.git.diff(range, path[, a[, b]]): open (or re-focus) the read-only
  // split view. Wrong types raise through sol (a number cannot name a
  // range); an unknown range, a missing session/repository or a refused
  // request is a value (false + one warning, the K9 error policy). "range"
  // requires both revisions.
  git.set_function(
      "diff",
      [app](sol::object range_obj, sol::object path_obj, sol::object a_obj,
            sol::object b_obj) -> bool {
        // Validate the scalar arguments BEFORE guarded: a wrong type is a
        // script error (sol surfaces the throw), not the value contract.
        if (range_obj.get_type() != sol::type::string)
          throw std::invalid_argument(
              "otter.git.diff: range must be a string");
        if (path_obj.get_type() != sol::type::string)
          throw std::invalid_argument("otter.git.diff: path must be a string");
        const auto optional_string = [](const sol::object &value,
                                        const char *what) {
          if (!value.valid() || value.get_type() == sol::type::lua_nil)
            return std::string{};
          if (value.get_type() != sol::type::string)
            throw std::invalid_argument(std::string("otter.git.diff: ") +
                                        what + " must be a string");
          return value.as<std::string>();
        };
        const std::string range = range_obj.as<std::string>();
        const std::string path = path_obj.as<std::string>();
        const std::string a = optional_string(a_obj, "a");
        const std::string b = optional_string(b_obj, "b");

        if (app == nullptr)
          return warn_false("otter.git.diff", "no editor session");
        git::Diff_range kind;
        if (range == "worktree") {
          kind = git::Diff_range::worktree_vs_index;
        } else if (range == "index") {
          kind = git::Diff_range::index_vs_head;
        } else if (range == "head") {
          kind = git::Diff_range::worktree_vs_head;
        } else if (range == "range") {
          kind = git::Diff_range::commit_range;
        } else {
          log_.warning("otter.git.diff: unknown range '{}'", range);
          return false;
        }
        if (app->git_client() == nullptr || app->git_cache() == nullptr ||
            !app->git_cache()->root())
          return warn_false("otter.git.diff", "no repository");
        return guarded("otter.git.diff", false, [&]() -> bool {
          if (!app->open_diff(path, kind, a, b))
            return warn_false("otter.git.diff", "request refused");
          return true;
        });
      });
  record_api_entry(manifest, "git.diff",
                   "range:string, path:string, a?:string, b?:string",
                   "boolean");
}

} // namespace otter::script
