#include "script/git_bindings.h"

#include "app/app.h"
#include "git/cache.h"
#include "git/client.h"
#include "git/command.h"
#include "git/overwrite.h"
#include "git/patch.h"
#include "platform/path.h"
#include "script/binding_support.h"
#include "script/git_jobs.h"
#include "script/script.h"
#include "ui/git_view.h"

#include <chrono>
#include <cstddef>
#include <cmath>
#include <optional>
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
//
// The panel selection refines the two ref tokens ONLY while its tab is
// active: a History selection supplies the commit oid, a Branches selection
// the branch name. Everywhere else (and on a header/missing panel)
// `{{commit}}`/`{{branch}}` mean HEAD, as before. The substitution happens
// at run_shell_async call time, so a tab switch between opening a picker and
// picking its row is honoured.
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
  if (ui::Git_view *panel = app.git_panel_view(); panel != nullptr) {
    const std::string tab = panel->active_tab_name();
    const std::vector<ui::Git_view::Row> &rows = panel->rows();
    const std::size_t selected = panel->selected();
    if (selected < rows.size() && !rows[selected].header) {
      const ui::Git_view::Row &row = rows[selected];
      if (tab == "history" && !row.id.empty())
        context.commit = row.id;
      else if (tab == "branches" && !row.name.empty())
        context.branch = row.name;
    }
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
  jobs->add(id, std::move(callback), std::string(engine.current_owner()));
  if (!submit(id)) {
    jobs->drop(id);
    return 0;
  }
  return id;
}

// The active tab label in the contract's spelling: the view's own lowercase
// mapping (Git_view::active_tab_name).

// A typed write's index argument: a non-negative integral Lua number within
// a sane bound. Wrong type, a negative value, a fractional value or an
// out-of-range one is misuse (one warning, no job), matching run_async's
// value contract.
std::optional<std::size_t> stash_index_arg(sol::object value) {
  if (value.get_type() != sol::type::number)
    return std::nullopt;
  const double raw = value.as<double>();
  if (!(raw >= 0.0) || raw > 1'000'000'000.0 || raw != std::floor(raw))
    return std::nullopt;
  return static_cast<std::size_t>(raw);
}

// A typed worktree path argument: a non-empty, absolute, representable
// UTF-8 path. Empty/unrepresentable/relative is misuse (one warning, no
// job); the kernel validates again, but the seam should fail early.
std::optional<std::filesystem::path> worktree_path_arg(sol::object value) {
  if (value.get_type() != sol::type::string)
    return std::nullopt;
  const auto text = value.as<std::string>();
  auto path = path_from_utf8(text);
  if (!path || path->empty() || path->is_relative())
    return std::nullopt;
  return path;
}

// A worktree move/repair path with otter.git.worktree_add's contract: a
// non-string is misuse; a leading '~' is refused rather than expanded; a
// relative path joins the parent directory of the bound repository root (the
// base a worktree lives beside, never inside); the result must be absolute.
// No session or repository is a refusal too. Returns nullopt after one
// warning, so the caller answers id 0 without a callback.
std::optional<std::filesystem::path>
resolve_worktree_write_path(app::App *app, std::string_view where,
                            sol::object value) {
  if (app == nullptr) {
    log_.warning("{}: no editor session", where);
    return std::nullopt;
  }
  const auto text = read_string(where, value);
  if (!text)
    return std::nullopt;
  // '~' is never expanded: a relative path would become a literal "~"
  // directory beside the repo.
  if (!text->empty() && text->front() == '~') {
    log_.warning("{}: '~' paths are not expanded; use an absolute path",
                 where);
    return std::nullopt;
  }
  auto path = path_from_utf8(*text);
  if (!path || path->empty()) {
    log_.warning("{}: invalid path", where);
    return std::nullopt;
  }
  git::State_cache *cache = app->git_cache();
  if (cache == nullptr || !cache->root()) {
    log_.warning("{}: no bound repository", where);
    return std::nullopt;
  }
  if (path->is_relative())
    *path = (cache->root()->parent_path() / *path).lexically_normal();
  if (path->is_relative()) {
    log_.warning("{}: path must be absolute", where);
    return std::nullopt;
  }
  return path;
}

// A stash message is any string (git accepts an empty -m value); only a
// non-string is misuse.
std::optional<std::string> stash_message_arg(sol::object value) {
  if (value.get_type() != sol::type::string)
    return std::nullopt;
  return value.as<std::string>();
}

// A tag or remote name is any string: the kernel rejects an empty name, a
// leading '-' (which would read as an option) or a control byte by settling
// a failed slot without spawning git, so only a non-string is misuse here.
std::optional<std::string> git_name_arg(sol::object value) {
  if (value.get_type() != sol::type::string)
    return std::nullopt;
  return value.as<std::string>();
}

// The shared typed-write seam: validate the one positional argument, then
// hand the App a job id. Misuse is one warning and id 0 (no callback), the
// same value contract as run_async.
template <class Value, class Submit>
std::uint64_t typed_git_job(ScriptEngine &engine, app::App *app,
                            std::string_view where, sol::object arg,
                            sol::protected_function callback,
                            std::optional<Value> (*validate)(sol::object),
                            Submit submit,
                            Permission permission = Permission::git_write) {
  return guarded(where, std::uint64_t{0}, [&]() -> std::uint64_t {
    engine.require_permission(permission, where);
    if (app == nullptr) {
      log_.warning("{}: no editor session", where);
      return 0;
    }
    const auto value = validate(arg);
    if (!value) {
      log_.warning("{}: invalid argument", where);
      return 0;
    }
    return start_git_job(engine, *app, std::move(callback),
                         [app, value = *value, &submit](std::uint64_t id) {
                           return submit(*app, id, value);
                         });
  });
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
  branch["reverting"] = status.branch.reverting;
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
  // The panel's context menu is declarative data (G-V2c-1): a plain field, an
  // empty table on every state build. Providers assign per-tab arrays; the
  // reader (ScriptEngine::build_git_menu) takes the array assigned to the tab
  // the panel asks for, so every assigned tab builds a card.
  git["menu"] = lua.create_table();
  // The custom command table (G-L4): another plain field, reset to empty on
  // every state build; the git plugin reads it live when its picker opens.
  git["custom_commands"] = lua.create_table();
  // The undo mode (G-L5): a plain field, "soft" on every state build. The git
  // plugin reads it live on every undo/redo; anything but "hard" means
  // "soft". A config that assigns "hard" opts into the confirmation card.
  git["undo_mode"] = "soft";
  // The configuration table (G-L6): another plain field, reset to empty on
  // every state build. The git plugin reads smart.stash_prefix,
  // commit.template, status.ttl_ms and undo.mode live when the matching flow
  // runs; nothing here is validated at assignment time.
  git["config"] = lua.create_table();
  // The panel configuration table (G18-EXT4): another plain field, reset to
  // empty on every state build. The App reads position, tab_order and
  // collapse_on_conflict through ScriptEngine::git_panel_config when the
  // panel shows; nothing here is validated at assignment time.
  git["panel"] = lua.create_table();

  // otter.git.status(): nil when no session, no kernel (OTTER_NO_GIT), no
  // bound repository, or no snapshot installed yet. ensure_fresh() only
  // queues; the installed snapshot is the answer (D2).
  git.set_function("status", [app, &engine](sol::this_state ts)
                                      -> sol::object {
    sol::state_view view(ts);
    return guarded(
        "otter.git.status", sol::make_object(view, sol::lua_nil),
        [&]() -> sol::object {
          engine.require_permission(Permission::git_read, "otter.git.status");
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

  // otter.git.repo_root(): the bound repository's root as UTF-8 — the base
  // every status row's path is relative to (G18-EXT2). A getter: no session,
  // no kernel (OTTER_NO_GIT) and no bound repository all answer the silent
  // "", never a misuse.
  git.set_function("repo_root", [app, &engine]() -> std::string {
    return guarded("otter.git.repo_root", std::string{}, [&]() -> std::string {
      engine.require_permission(Permission::git_read, "otter.git.repo_root");
      if (app == nullptr)
        return {};
      git::State_cache *cache = app->git_cache();
      if (cache == nullptr || !cache->root())
        return {};
      return path_to_utf8(*cache->root()).value_or("");
    });
  });
  record_api_entry(manifest, "git.repo_root", "", "string");

  // otter.git.panel_selection(): the selected row of the panel's ACTIVE tab,
  // or nil. The tab drives the shape: the Status table keeps its porcelain
  // fields, Branches answer {tab, name, oid}, Tags {tab, name, oid}, Remotes
  // {tab, name}, History {tab, oid, subject}, Stash {tab, ref, message} and
  // Worktrees the branch/state tuple. A header (and a missing panel)
  // answers nil.
  git.set_function("panel_selection", [app, &engine](sol::this_state ts) -> sol::object {
    sol::state_view view(ts);
    return guarded(
        "otter.git.panel_selection", sol::make_object(view, sol::lua_nil),
        [&]() -> sol::object {
          engine.require_permission(Permission::git_read,
                                    "otter.git.panel_selection");
          if (app == nullptr)
            return sol::make_object(view, sol::lua_nil);
          const ui::Git_view *panel = app->git_panel_view();
          if (panel == nullptr)
            return sol::make_object(view, sol::lua_nil);
          const std::string tab = panel->active_tab_name();
          if (tab != "status" && tab != "branches" && tab != "tags" &&
              tab != "remotes" && tab != "history" && tab != "stash" &&
              tab != "worktrees")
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
            out["oid"] = row.id;
            return sol::make_object(view, out);
          }
          if (tab == "tags") {
            out["name"] = row.name;
            out["oid"] = row.id;
            return sol::make_object(view, out);
          }
          if (tab == "remotes") {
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
  git.set_function("refresh_status", [app, &engine]() -> bool {
    return session_guarded("otter.git.refresh_status", app, false,
                           [&]() -> bool {
                             engine.require_permission(
                                 Permission::git_read,
                                 "otter.git.refresh_status");
                             return app->git_refresh_status();
                           });
  });
  record_api_entry(manifest, "git.refresh_status", "", "boolean");

  // otter.git.set_status_ttl(ms): retarget the status cache TTL (G-L6). A
  // number 100..60000 (an integral millisecond count); any other type, an
  // out-of-range value or a fractional one is misuse (one warning, false).
  // False when no cache exists (no session or OTTER_NO_GIT: no kernel).
  git.set_function("set_status_ttl", [app, &engine](sol::object value) -> bool {
    return guarded("otter.git.set_status_ttl", false, [&]() -> bool {
      engine.require_permission(Permission::ui_control,
                                "otter.git.set_status_ttl");
      if (value.get_type() != sol::type::number)
        return warn_false("otter.git.set_status_ttl",
                          "argument must be a number");
      const double raw = value.as<double>();
      if (!(raw >= 100.0) || raw > 60000.0 || raw != std::floor(raw))
        return warn_false("otter.git.set_status_ttl",
                          "ms must be an integer in 100..60000");
      if (app == nullptr)
        return warn_false("otter.git.set_status_ttl", "no editor session");
      git::State_cache *cache = app->git_cache();
      if (cache == nullptr)
        return warn_false("otter.git.set_status_ttl", "no git cache");
      cache->set_ttl(std::chrono::milliseconds(static_cast<long long>(raw)));
      return true;
    });
  });
  record_api_entry(manifest, "git.set_status_ttl", "ms:number", "boolean");

  // otter.git.set_untracked_mode(mode): how status enumerates untracked paths
  // (G18-EXT5). "normal" (-unormal) aggregates an untracked directory into
  // one "dir/" row; "all" (-uall) lists every file. A valid value also marks
  // the status cache dirty, so the next refresh reads the new shape. Any
  // other type/value is misuse (one warning, false); false also when no
  // kernel/cache exists.
  git.set_function("set_untracked_mode", [app, &engine](sol::object value) -> bool {
    return guarded("otter.git.set_untracked_mode", false, [&]() -> bool {
      engine.require_permission(Permission::ui_control,
                                "otter.git.set_untracked_mode");
      if (value.get_type() != sol::type::string)
        return warn_false("otter.git.set_untracked_mode",
                          "argument must be a string");
      const std::string mode = value.as<std::string>();
      if (mode != "normal" && mode != "all")
        return warn_false("otter.git.set_untracked_mode",
                          "mode must be 'normal' or 'all'");
      if (app == nullptr)
        return warn_false("otter.git.set_untracked_mode",
                          "no editor session");
      git::Client *client = app->git_client();
      git::State_cache *cache = app->git_cache();
      if (client == nullptr || cache == nullptr)
        return warn_false("otter.git.set_untracked_mode", "no git kernel");
      const git::Untracked_mode target = mode == "all"
                                             ? git::Untracked_mode::all
                                             : git::Untracked_mode::normal;
      // Repeating the current mode is a no-op: no dirty bump, no needless
      // status run.
      if (client->untracked_mode() == target)
        return true;
      client->set_untracked_mode(target);
      cache->mark_dirty();
      return true;
    });
  });
  record_api_entry(manifest, "git.set_untracked_mode", "mode:string",
                   "boolean");

  // otter.git.set_history_all(all): whether History lists the current HEAD
  // plus every local/remote branch and tag (`git log HEAD --branches
  // --remotes --tags`; no reflog, stash, notes, replace or bisect WIP)
  // instead of HEAD's ancestors only (G18-EXT8). A change writes the kernel
  // policy, invalidates the cached pages and refreshes a visible History tab;
  // an unchanged value is a no-op. A non-boolean is misuse (one warning,
  // false); false also when no git kernel exists.
  git.set_function("set_history_all", [app, &engine](sol::object value) -> bool {
    return guarded("otter.git.set_history_all", false, [&]() -> bool {
      engine.require_permission(Permission::ui_control,
                                "otter.git.set_history_all");
      if (value.get_type() != sol::type::boolean)
        return warn_false("otter.git.set_history_all",
                          "argument must be a boolean");
      const bool target = value.as<bool>();
      if (app == nullptr)
        return warn_false("otter.git.set_history_all", "no editor session");
      git::Client *client = app->git_client();
      if (client == nullptr)
        return warn_false("otter.git.set_history_all", "no git kernel");
      // Repeating the current scope is a no-op: no cache invalidation and no
      // needless refetch.
      if (client->history_all() == target)
        return true;
      client->set_history_all(target);
      app->git_history_mode_changed();
      return true;
    });
  });
  record_api_entry(manifest, "git.set_history_all", "all:boolean", "boolean");

  // otter.git.read_only(): the workspace-lock mode (D13). A getter: no
  // session is a silent false, not misuse.
  git.set_function("read_only", [app]() -> bool {
    return guarded("otter.git.read_only", false,
                   [&]() -> bool { return app != nullptr && app->read_only(); });
  });
  record_api_entry(manifest, "git.read_only", "", "boolean");

  // otter.git.panel_toggle(): the plugin's way to show the Status panel.
  git.set_function("panel_toggle", [app, &engine]() -> bool {
    return session_guarded("otter.git.panel_toggle", app, false,
                           [&]() -> bool {
                             engine.require_permission(
                                 Permission::ui_control,
                                 "otter.git.panel_toggle");
                             return app->git_panel_toggle();
                           });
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
              // Read-only git argv needs git_read; anything that can write
              // the index/worktree/repo needs git_write.
              engine.require_permission(
                  git::argv_is_read_only(argv) ? Permission::git_read
                                               : Permission::git_write,
                  "otter.git.run_async");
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
              engine.require_permission(Permission::process_spawn,
                                        "otter.git.run_shell_async");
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

  // otter.git.commit_editor(cb): `git commit` through the interactive
  // GIT_EDITOR bridge (G-K10). The App opens the message tab and completes
  // the job through the same registry as run_async once git settles; the
  // callback's result table carries cancelled for a rejected/cancelled
  // message. Returns the job id or 0 (no session/kernel/repository).
  git.set_function(
      "commit_editor",
      [app, &engine](sol::protected_function cb) -> std::uint64_t {
        return guarded(
            "otter.git.commit_editor", std::uint64_t{0},
            [&]() -> std::uint64_t {
              engine.require_permission(Permission::git_write,
                                        "otter.git.commit_editor");
              if (app == nullptr) {
                log_.warning("otter.git.commit_editor: no editor session");
                return 0;
              }
              return start_git_job(
                  engine, *app, std::move(cb), [app](std::uint64_t id) {
                    return app->git_commit_editor(id);
                  });
            });
      });
  record_api_entry(manifest, "git.commit_editor", "cb:function", "integer");

  // Typed writes (G-V2c-2): the kernel's stash/worktree writes carry the
  // G-K8 safeguards (path validation, the worktree remove pre-flight), so
  // the seam exposes them as typed functions instead of raw argv. Each
  // returns the job id or 0 (misuse/no session/no job); the callback gets
  // the same {code, out, err, timed_out, cancelled} table as run_async.
  git.set_function(
      "stash_pop",
      [app, &engine](sol::object index_obj,
                     sol::protected_function cb) -> std::uint64_t {
        return typed_git_job<std::size_t>(
            engine, app, "otter.git.stash_pop", index_obj, std::move(cb),
            &stash_index_arg, [](app::App &a, std::uint64_t id,
                                 std::size_t index) {
              return a.git_stash_pop(id, index);
            });
      });
  record_api_entry(manifest, "git.stash_pop", "index:integer, cb:function",
                   "integer");

  git.set_function(
      "stash_apply",
      [app, &engine](sol::object index_obj,
                     sol::protected_function cb) -> std::uint64_t {
        return typed_git_job<std::size_t>(
            engine, app, "otter.git.stash_apply", index_obj, std::move(cb),
            &stash_index_arg, [](app::App &a, std::uint64_t id,
                                 std::size_t index) {
              return a.git_stash_apply(id, index);
            });
      });
  record_api_entry(manifest, "git.stash_apply", "index:integer, cb:function",
                   "integer");

  git.set_function(
      "stash_drop",
      [app, &engine](sol::object index_obj,
                     sol::protected_function cb) -> std::uint64_t {
        return typed_git_job<std::size_t>(
            engine, app, "otter.git.stash_drop", index_obj, std::move(cb),
            &stash_index_arg, [](app::App &a, std::uint64_t id,
                                 std::size_t index) {
              return a.git_stash_drop(id, index);
            });
      });
  record_api_entry(manifest, "git.stash_drop", "index:integer, cb:function",
                   "integer");

  git.set_function(
      "worktree_remove",
      [app, &engine](sol::object path_obj,
                     sol::variadic_args va) -> std::uint64_t {
        return guarded("otter.git.worktree_remove", std::uint64_t{0},
                       [&]() -> std::uint64_t {
                         engine.require_permission(Permission::git_write,
                                                   "otter.git.worktree_remove");
                         if (app == nullptr) {
                           log_.warning(
                               "otter.git.worktree_remove: no editor session");
                           return 0;
                         }
                         sol::protected_function cb;
                         bool force = false;
                         // (path, cb) stays the compatibility spelling; the
                         // force flag is an explicit boolean or nil (false),
                         // never a truthy stand-in.
                         if (va.size() < 1 || va.size() > 2 ||
                             va[va.size() - 1].get_type() !=
                                 sol::type::function) {
                           log_.warning("otter.git.worktree_remove: expected "
                                        "path, force?, cb");
                           return 0;
                         }
                         if (va.size() == 2) {
                           if (va[0].get_type() == sol::type::boolean) {
                             force = va[0].as<bool>();
                           } else if (va[0].get_type() != sol::type::lua_nil) {
                             log_.warning("otter.git.worktree_remove: force "
                                          "must be a boolean or nil");
                             return 0;
                           }
                         }
                         const auto path = worktree_path_arg(path_obj);
                         if (!path) {
                           log_.warning(
                               "otter.git.worktree_remove: invalid argument");
                           return 0;
                         }
                         cb = va[va.size() - 1].as<sol::protected_function>();
                         return start_git_job(
                             engine, *app, std::move(cb),
                             [app, path = std::move(*path),
                              force](std::uint64_t id) {
                               return app->git_worktree_remove(id, path, force);
                             });
                       });
      });
  record_api_entry(manifest, "git.worktree_remove",
                   "path:string, force:boolean?, cb:function", "integer");

  git.set_function(
      "worktree_lock",
      [app, &engine](sol::object path_obj,
                     sol::protected_function cb) -> std::uint64_t {
        return typed_git_job<std::filesystem::path>(
            engine, app, "otter.git.worktree_lock", path_obj, std::move(cb),
            &worktree_path_arg, [](app::App &a, std::uint64_t id,
                                   const std::filesystem::path &path) {
              return a.git_worktree_lock(id, path);
            });
      });
  record_api_entry(manifest, "git.worktree_lock", "path:string, cb:function",
                   "integer");

  git.set_function(
      "worktree_unlock",
      [app, &engine](sol::object path_obj,
                     sol::protected_function cb) -> std::uint64_t {
        return typed_git_job<std::filesystem::path>(
            engine, app, "otter.git.worktree_unlock", path_obj, std::move(cb),
            &worktree_path_arg, [](app::App &a, std::uint64_t id,
                                   const std::filesystem::path &path) {
              return a.git_worktree_unlock(id, path);
            });
      });
  record_api_entry(manifest, "git.worktree_unlock", "path:string, cb:function",
                   "integer");

  // otter.git.worktree_move(from, to, cb): move a linked worktree. Both
  // paths follow worktree_add's contract (a '~' prefix is refused, a
  // relative path resolves beside the repository root); a destination that
  // is already a worktree is refused by the kernel's pre-flight, which also
  // refuses the current worktree (the entry that contains repo_root, the
  // main one included) before git runs. git itself still refuses locked
  // worktrees; the current workspace is refused here as well, up front. A
  // dirty worktree moves (reversible).
  git.set_function(
      "worktree_move",
      [app, &engine](sol::object from_obj, sol::object to_obj,
                     sol::protected_function cb) -> std::uint64_t {
        return guarded("otter.git.worktree_move", std::uint64_t{0},
                       [&]() -> std::uint64_t {
                         engine.require_permission(Permission::git_write,
                                                   "otter.git.worktree_move");
                         auto from = resolve_worktree_write_path(
                             app, "otter.git.worktree_move", from_obj);
                         if (!from)
                           return 0;
                         const std::string workspace =
                             app->workspace_root_string();
                         if (!workspace.empty()) {
                           const auto workspace_path = path_from_utf8(workspace);
                           if (workspace_path &&
                               platform::normalize_for_comparison(*from) ==
                                   platform::normalize_for_comparison(
                                       *workspace_path)) {
                             log_.warning("otter.git.worktree_move: cannot "
                                          "move the current worktree");
                             return 0;
                           }
                         }
                         auto to = resolve_worktree_write_path(
                             app, "otter.git.worktree_move", to_obj);
                         if (!to)
                           return 0;
                         return start_git_job(
                             engine, *app, std::move(cb),
                             [app, from = std::move(*from),
                              to = std::move(*to)](std::uint64_t id) {
                               return app->git_worktree_move(id, from, to);
                             });
                       });
      });
  record_api_entry(manifest, "git.worktree_move",
                   "from:string, to:string, cb:function", "integer");

  // otter.git.worktree_repair(path, cb): reconnect admin data after a manual
  // move. A bare repair does not fix a moved worktree, so the new path is
  // required (the command layer also refuses the unchanged default).
  git.set_function(
      "worktree_repair",
      [app, &engine](sol::object path_obj,
                     sol::protected_function cb) -> std::uint64_t {
        return guarded("otter.git.worktree_repair", std::uint64_t{0},
                       [&]() -> std::uint64_t {
                         engine.require_permission(Permission::git_write,
                                                   "otter.git.worktree_repair");
                         auto path = resolve_worktree_write_path(
                             app, "otter.git.worktree_repair", path_obj);
                         if (!path)
                           return 0;
                         return start_git_job(
                             engine, *app, std::move(cb),
                             [app, path = std::move(*path)](std::uint64_t id) {
                               return app->git_worktree_repair(id, path);
                             });
                       });
      });
  record_api_entry(manifest, "git.worktree_repair", "path:string, cb:function",
                   "integer");

  // otter.git.worktree_add(path, branch?, mode?, cb): a relative path
  // resolves against the parent directory of the bound repository root (the
  // kernel refuses a path inside the repository as nested); a leading '~' is
  // refused rather than expanded. `mode` is "new" (create `branch` at HEAD),
  // "existing" (check `branch` out) or "detached" (ignore `branch`); when it
  // is omitted an empty/nil branch detaches and a non-empty one creates. A
  // bound repository is required before the job exists.
  git.set_function(
      "worktree_add",
      [app, &engine](sol::object path_obj,
                     sol::variadic_args va) -> std::uint64_t {
        return guarded("otter.git.worktree_add", std::uint64_t{0},
                       [&]() -> std::uint64_t {
                         engine.require_permission(Permission::git_write,
                                                   "otter.git.worktree_add");
                         sol::protected_function cb;
                         std::string branch;
                         std::optional<std::string> mode_text;
                         // (path, cb) | (path, branch, cb) |
                         // (path, branch, mode, cb).
                         if (va.size() < 1 || va.size() > 3 ||
                             va[va.size() - 1].get_type() !=
                                 sol::type::function) {
                           log_.warning(
                               "otter.git.worktree_add: expected path, "
                               "branch?, mode?, cb");
                           return 0;
                         }
                         if (va.size() >= 2) {
                           const sol::object branch_obj = va[0];
                           if (branch_obj.get_type() == sol::type::string)
                             branch = branch_obj.as<std::string>();
                           else if (branch_obj.get_type() != sol::type::lua_nil) {
                             log_.warning("otter.git.worktree_add: branch "
                                          "must be a string");
                             return 0;
                           }
                         }
                         if (va.size() == 3) {
                           const sol::object mode_obj = va[1];
                           if (mode_obj.get_type() == sol::type::string)
                             mode_text = mode_obj.as<std::string>();
                           else if (mode_obj.get_type() != sol::type::lua_nil) {
                             log_.warning("otter.git.worktree_add: mode must "
                                          "be a string");
                             return 0;
                           }
                         }
                         git::Worktree_add_mode mode;
                         if (!mode_text) {
                           mode = branch.empty()
                                      ? git::Worktree_add_mode::detached
                                      : git::Worktree_add_mode::new_branch;
                         } else if (*mode_text == "new") {
                           mode = git::Worktree_add_mode::new_branch;
                         } else if (*mode_text == "existing") {
                           mode = git::Worktree_add_mode::existing_branch;
                         } else if (*mode_text == "detached") {
                           mode = git::Worktree_add_mode::detached;
                         } else {
                           log_.warning("otter.git.worktree_add: mode must be "
                                        "'new', 'existing' or 'detached'");
                           return 0;
                         }
                         auto path = resolve_worktree_write_path(
                             app, "otter.git.worktree_add", path_obj);
                         if (!path)
                           return 0;
                         cb = va[va.size() - 1].as<sol::protected_function>();
                         return start_git_job(
                             engine, *app, std::move(cb),
                             [app, path = std::move(*path),
                              branch = std::move(branch),
                              mode](std::uint64_t id) {
                               return app->git_worktree_add(id, path, branch,
                                                            mode);
                             });
                       });
      });
  record_api_entry(manifest, "git.worktree_add",
                   "path:string, branch:string?, mode:string?, cb:function",
                   "integer");

  // otter.git.worktree_prune(cb): drops admin records whose directories are
  // gone; a checked-out directory is never touched.
  git.set_function(
      "worktree_prune",
      [app, &engine](sol::protected_function cb) -> std::uint64_t {
        return guarded("otter.git.worktree_prune", std::uint64_t{0},
                       [&]() -> std::uint64_t {
                         engine.require_permission(Permission::git_write,
                                                   "otter.git.worktree_prune");
                         if (app == nullptr) {
                           log_.warning(
                               "otter.git.worktree_prune: no editor session");
                           return 0;
                         }
                         git::State_cache *cache = app->git_cache();
                         if (cache == nullptr || !cache->root()) {
                           log_.warning("otter.git.worktree_prune: no bound "
                                        "repository");
                           return 0;
                         }
                         return start_git_job(
                             engine, *app, std::move(cb),
                             [app](std::uint64_t id) {
                               return app->git_worktree_prune(id);
                             });
                       });
      });
  record_api_entry(manifest, "git.worktree_prune", "cb:function", "integer");

  // otter.git.tag_create(name, cb) and otter.git.tag_delete(name, cb):
  // `git tag -- <name>` and `git tag -d -- <name>` through the kernel's name
  // validation, so a bad name settles failed without spawning git and can
  // never become an option.
  git.set_function(
      "tag_create",
      [app, &engine](sol::object name_obj,
                     sol::protected_function cb) -> std::uint64_t {
        return typed_git_job<std::string>(
            engine, app, "otter.git.tag_create", name_obj, std::move(cb),
            &git_name_arg, [](app::App &a, std::uint64_t id,
                              const std::string &name) {
              return a.git_tag_create(id, name);
            });
      });
  record_api_entry(manifest, "git.tag_create", "name:string, cb:function",
                   "integer");

  git.set_function(
      "tag_delete",
      [app, &engine](sol::object name_obj,
                     sol::protected_function cb) -> std::uint64_t {
        return typed_git_job<std::string>(
            engine, app, "otter.git.tag_delete", name_obj, std::move(cb),
            &git_name_arg, [](app::App &a, std::uint64_t id,
                              const std::string &name) {
              return a.git_tag_delete(id, name);
            });
      });
  record_api_entry(manifest, "git.tag_delete", "name:string, cb:function",
                   "integer");

  // otter.git.remote_add(name, url, cb) and otter.git.remote_remove(name,
  // cb): the kernel validates both the name and the URL before any process
  // starts (a newline in a URL would split every later `remote -v` record).
  git.set_function(
      "remote_add",
      [app, &engine](sol::object name_obj, sol::object url_obj,
                     sol::protected_function cb) -> std::uint64_t {
        return guarded("otter.git.remote_add", std::uint64_t{0},
                       [&]() -> std::uint64_t {
                         engine.require_permission(Permission::git_network,
                                                   "otter.git.remote_add");
                         if (app == nullptr) {
                           log_.warning("otter.git.remote_add: no editor "
                                        "session");
                           return 0;
                         }
                         const auto name =
                             read_string("otter.git.remote_add", name_obj);
                         if (!name)
                           return 0;
                         const auto url =
                             read_string("otter.git.remote_add", url_obj);
                         if (!url)
                           return 0;
                         return start_git_job(
                             engine, *app, std::move(cb),
                             [app, name = *name, url = *url](std::uint64_t id) {
                               return app->git_remote_add(id, name, url);
                             });
                       });
      });
  record_api_entry(manifest, "git.remote_add",
                   "name:string, url:string, cb:function", "integer");

  git.set_function(
      "remote_remove",
      [app, &engine](sol::object name_obj,
                     sol::protected_function cb) -> std::uint64_t {
        return typed_git_job<std::string>(
            engine, app, "otter.git.remote_remove", name_obj, std::move(cb),
            &git_name_arg,
            [](app::App &a, std::uint64_t id, const std::string &name) {
              return a.git_remote_remove(id, name);
            },
            Permission::git_network);
      });
  record_api_entry(manifest, "git.remote_remove", "name:string, cb:function",
                   "integer");

  // otter.git.fetch(remote?, cb) and otter.git.push(remote?, cb): the network
  // transports, submitted on the kernel's network lane. `(cb)` uses git's
  // default remote; `(remote, cb)` names one. A remote must be a string or
  // nil (which means the default); the kernel rejects a leading '-' or a
  // control byte without spawning git, so a caller value can never become an
  // option.
  git.set_function(
      "fetch",
      [app, &engine](sol::variadic_args va) -> std::uint64_t {
        return guarded("otter.git.fetch", std::uint64_t{0},
                       [&]() -> std::uint64_t {
                         engine.require_permission(Permission::git_network,
                                                   "otter.git.fetch");
                         if (app == nullptr) {
                           log_.warning("otter.git.fetch: no editor session");
                           return 0;
                         }
                         if (va.size() < 1 || va.size() > 2 ||
                             va[va.size() - 1].get_type() !=
                                 sol::type::function) {
                           log_.warning(
                               "otter.git.fetch: expected remote?, cb");
                           return 0;
                         }
                         std::string remote;
                         if (va.size() == 2) {
                           if (va[0].get_type() == sol::type::string)
                             remote = va[0].as<std::string>();
                           else if (va[0].get_type() != sol::type::lua_nil) {
                             log_.warning("otter.git.fetch: remote must be a "
                                          "string or nil");
                             return 0;
                           }
                         }
                         sol::protected_function cb =
                             va[va.size() - 1].as<sol::protected_function>();
                         return start_git_job(
                             engine, *app, std::move(cb),
                             [app, remote = std::move(remote)](
                                 std::uint64_t id) {
                               return app->git_fetch(id, remote);
                             });
                       });
      });
  record_api_entry(manifest, "git.fetch", "remote:string?, cb:function",
                   "integer");

  // otter.git.pull(cb): `git pull --no-edit` on the network lane; the
  // no-edit guard keeps a merge from opening an editor. It takes no remote,
  // and the single trailing callback is required exactly as for fetch/push.
  git.set_function(
      "pull",
      [app, &engine](sol::variadic_args va) -> std::uint64_t {
        return guarded("otter.git.pull", std::uint64_t{0},
                       [&]() -> std::uint64_t {
                         engine.require_permission(Permission::git_network,
                                                   "otter.git.pull");
                         engine.require_permission(Permission::git_write,
                                                   "otter.git.pull");
                         if (app == nullptr) {
                           log_.warning("otter.git.pull: no editor session");
                           return 0;
                         }
                         if (va.size() != 1 ||
                             va[0].get_type() != sol::type::function) {
                           log_.warning("otter.git.pull: expected cb");
                           return 0;
                         }
                         sol::protected_function cb =
                             va[0].as<sol::protected_function>();
                         return start_git_job(
                             engine, *app, std::move(cb),
                             [app](std::uint64_t id) {
                               return app->git_pull(id);
                             });
                       });
      });
  record_api_entry(manifest, "git.pull", "cb:function", "integer");

  git.set_function(
      "push",
      [app, &engine](sol::variadic_args va) -> std::uint64_t {
        return guarded("otter.git.push", std::uint64_t{0},
                       [&]() -> std::uint64_t {
                         engine.require_permission(Permission::git_network,
                                                   "otter.git.push");
                         if (app == nullptr) {
                           log_.warning("otter.git.push: no editor session");
                           return 0;
                         }
                         if (va.size() < 1 || va.size() > 2 ||
                             va[va.size() - 1].get_type() !=
                                 sol::type::function) {
                           log_.warning("otter.git.push: expected remote?, cb");
                           return 0;
                         }
                         std::string remote;
                         if (va.size() == 2) {
                           if (va[0].get_type() == sol::type::string)
                             remote = va[0].as<std::string>();
                           else if (va[0].get_type() != sol::type::lua_nil) {
                             log_.warning("otter.git.push: remote must be a "
                                          "string or nil");
                             return 0;
                           }
                         }
                         sol::protected_function cb =
                             va[va.size() - 1].as<sol::protected_function>();
                         return start_git_job(
                             engine, *app, std::move(cb),
                             [app, remote = std::move(remote)](
                                 std::uint64_t id) {
                               return app->git_push(id, remote);
                             });
                       });
      });
  record_api_entry(manifest, "git.push", "remote:string?, cb:function",
                   "integer");

  // otter.git.branch_create(name, cb): `git checkout -b <name>`, i.e. create
  // and check out. The kernel validates the name before any process starts.
  git.set_function(
      "branch_create",
      [app, &engine](sol::object name_obj,
                     sol::protected_function cb) -> std::uint64_t {
        return typed_git_job<std::string>(
            engine, app, "otter.git.branch_create", name_obj, std::move(cb),
            &git_name_arg, [](app::App &a, std::uint64_t id,
                              const std::string &name) {
              return a.git_branch_create(id, name);
            });
      });
  record_api_entry(manifest, "git.branch_create", "name:string, cb:function",
                   "integer");

  // otter.git.branch_delete(name, force?, cb): `git branch -d -- <name>`, or
  // `-D` when force. `(name, cb)` is the compatibility spelling; force is an
  // explicit boolean or nil (false).
  git.set_function(
      "branch_delete",
      [app, &engine](sol::object name_obj,
                     sol::variadic_args va) -> std::uint64_t {
        return guarded("otter.git.branch_delete", std::uint64_t{0},
                       [&]() -> std::uint64_t {
                         engine.require_permission(Permission::git_write,
                                                   "otter.git.branch_delete");
                         if (app == nullptr) {
                           log_.warning(
                               "otter.git.branch_delete: no editor session");
                           return 0;
                         }
                         sol::protected_function cb;
                         bool force = false;
                         if (va.size() < 1 || va.size() > 2 ||
                             va[va.size() - 1].get_type() !=
                                 sol::type::function) {
                           log_.warning("otter.git.branch_delete: expected "
                                        "name, force?, cb");
                           return 0;
                         }
                         if (va.size() == 2) {
                           if (va[0].get_type() == sol::type::boolean) {
                             force = va[0].as<bool>();
                           } else if (va[0].get_type() != sol::type::lua_nil) {
                             log_.warning("otter.git.branch_delete: force "
                                          "must be a boolean or nil");
                             return 0;
                           }
                         }
                         const auto name =
                             read_string("otter.git.branch_delete", name_obj);
                         if (!name)
                           return 0;
                         cb = va[va.size() - 1].as<sol::protected_function>();
                         return start_git_job(
                             engine, *app, std::move(cb),
                             [app, name = *name, force](std::uint64_t id) {
                               return app->git_branch_delete(id, name, force);
                             });
                       });
      });
  record_api_entry(manifest, "git.branch_delete",
                   "name:string, force:boolean?, cb:function", "integer");

  // otter.git.branch_rename(from, to, cb): `git branch -m -- <from> <to>`.
  // Both names are validated by the kernel; the target should be the NEW
  // name.
  git.set_function(
      "branch_rename",
      [app, &engine](sol::object from_obj, sol::object to_obj,
                     sol::protected_function cb) -> std::uint64_t {
        return guarded("otter.git.branch_rename", std::uint64_t{0},
                       [&]() -> std::uint64_t {
                         engine.require_permission(Permission::git_write,
                                                   "otter.git.branch_rename");
                         if (app == nullptr) {
                           log_.warning(
                               "otter.git.branch_rename: no editor session");
                           return 0;
                         }
                         const auto from =
                             read_string("otter.git.branch_rename", from_obj);
                         if (!from)
                           return 0;
                         const auto to =
                             read_string("otter.git.branch_rename", to_obj);
                         if (!to)
                           return 0;
                         return start_git_job(
                             engine, *app, std::move(cb),
                             [app, from = *from, to = *to](std::uint64_t id) {
                               return app->git_branch_rename(id, from, to);
                             });
                       });
      });
  record_api_entry(manifest, "git.branch_rename",
                   "from:string, to:string, cb:function", "integer");

  // otter.git.would_overwrite(target, op, cb): the non-mutating G-L3 probe.
  // op is "checkout" or "merge"; the callback's code is 0 (clean), 1
  // (would_overwrite; out is a NUL-separated path list) or 2
  // (worktree_elsewhere; out is the worktree path). Anything else is a
  // failure carrying git's stderr.
  git.set_function(
      "would_overwrite",
      [app, &engine](sol::object target_obj, sol::object op_obj,
                     sol::protected_function cb) -> std::uint64_t {
        return guarded("otter.git.would_overwrite", std::uint64_t{0},
                       [&]() -> std::uint64_t {
                         engine.require_permission(
                             Permission::git_read,
                             "otter.git.would_overwrite");
                         if (app == nullptr) {
                           log_.warning("otter.git.would_overwrite: no editor "
                                        "session");
                           return 0;
                         }
                         const auto target =
                             read_string("otter.git.would_overwrite",
                                         target_obj);
                         if (!target)
                           return 0;
                         const auto op_text =
                             read_string("otter.git.would_overwrite", op_obj);
                         if (!op_text)
                           return 0;
                         git::Overwrite_op op = git::Overwrite_op::checkout;
                         if (*op_text == "checkout") {
                           op = git::Overwrite_op::checkout;
                         } else if (*op_text == "merge") {
                           op = git::Overwrite_op::merge;
                         } else {
                           log_.warning("otter.git.would_overwrite: op must be "
                                        "'checkout' or 'merge'");
                           return 0;
                         }
                         return start_git_job(
                             engine, *app, std::move(cb),
                             [app, target = *target, op](std::uint64_t id) {
                               return app->git_would_overwrite(id, target, op);
                             });
                       });
      });
  record_api_entry(manifest, "git.would_overwrite",
                   "target:string, op:string, cb:function", "integer");

  // otter.git.stash_push(message, cb): `git stash push -u -m <message>`.
  git.set_function(
      "stash_push",
      [app, &engine](sol::object message_obj,
                     sol::protected_function cb) -> std::uint64_t {
        return typed_git_job<std::string>(
            engine, app, "otter.git.stash_push", message_obj, std::move(cb),
            &stash_message_arg,
            [](app::App &a, std::uint64_t id, const std::string &message) {
              return a.git_stash_push(id, message);
            });
      });
  record_api_entry(manifest, "git.stash_push", "message:string, cb:function",
                   "integer");

  // otter.git.save_all_dirty(cb): save every dirty path-backed tab, one
  // write at a time. code 0 when the batch drained; code 1 with the failing
  // path in `err` when a save was refused or failed.
  git.set_function(
      "save_all_dirty",
      [app, &engine](sol::protected_function cb) -> std::uint64_t {
        return guarded("otter.git.save_all_dirty", std::uint64_t{0},
                       [&]() -> std::uint64_t {
                         engine.require_permission(Permission::git_write,
                                                   "otter.git.save_all_dirty");
                         if (app == nullptr) {
                           log_.warning(
                               "otter.git.save_all_dirty: no editor session");
                           return 0;
                         }
                         return start_git_job(engine, *app, std::move(cb),
                                              [app](std::uint64_t id) {
                                                return app->git_save_all_dirty(
                                                    id);
                                              });
                       });
      });
  record_api_entry(manifest, "git.save_all_dirty", "cb:function", "integer");

  // otter.git.edit_lock(on): latch every buffer read-only (or restore it).
  // Wrong type: one warning, false.
  git.set_function("edit_lock", [app, &engine](sol::object value) -> bool {
    return guarded("otter.git.edit_lock", false, [&]() -> bool {
      engine.require_permission(Permission::git_write, "otter.git.edit_lock");
      if (app == nullptr)
        return warn_false("otter.git.edit_lock", "no editor session");
      if (value.get_type() != sol::type::boolean)
        return warn_false("otter.git.edit_lock", "argument must be a boolean");
      return app->git_set_edit_lock(value.as<bool>());
    });
  });
  record_api_entry(manifest, "git.edit_lock", "on:boolean", "boolean");

  // otter.git.reset(oid, mode, cb): `git reset --soft|--hard <oid>` through
  // the kernel's typed validation (4..64 hex; any other shape is refused
  // with id 0 so a caller value can never become an option).
  git.set_function(
      "reset",
      [app, &engine](sol::object oid_obj, sol::object mode_obj,
                     sol::protected_function cb) -> std::uint64_t {
        return guarded("otter.git.reset", std::uint64_t{0},
                       [&]() -> std::uint64_t {
                         engine.require_permission(Permission::git_write,
                                                   "otter.git.reset");
                         if (app == nullptr) {
                           log_.warning("otter.git.reset: no editor session");
                           return 0;
                         }
                         const auto oid =
                             read_string("otter.git.reset", oid_obj);
                         if (!oid)
                           return 0;
                         const auto mode =
                             read_string("otter.git.reset", mode_obj);
                         if (!mode)
                           return 0;
                         bool hard = false;
                         if (*mode == "hard") {
                           hard = true;
                         } else if (*mode != "soft") {
                           log_.warning(
                               "otter.git.reset: mode must be 'soft' or 'hard'");
                           return 0;
                         }
                         return start_git_job(
                             engine, *app, std::move(cb),
                             [app, oid = *oid, hard](std::uint64_t id) {
                               return app->git_reset(id, oid, hard);
                             });
                       });
      });
  record_api_entry(manifest, "git.reset", "oid:string, mode:string, cb:function",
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
      [app, &engine](sol::object range_obj, sol::object path_obj,
                     sol::object a_obj, sol::object b_obj) -> bool {
        engine.require_permission(Permission::git_read, "otter.git.diff");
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
