// The plugin/config loader (rulings 1/14/16): the startup load sequence
// (built-in plugin -> user init.lua -> plugins/ scan), the pending
// table of not-yet-loaded lazy plugins, the trigger evaluation points
// (for/on/cmd; keys lands in batch B), and the per-file rollback that
// keeps a broken file from disturbing what earlier files loaded.
//
// Loading order (ruling 1): the built-in modal_vim.lua first, then the
// user's init.lua, then every discovered plugins/ file (eager ones load
// right away in priority order; lazy ones wait for their trigger).
// modal_vim and init.lua never probe — they execute directly, in the
// global environment, exactly as the old otter::lua layer ran them.

#pragma once

#include "key/key.h"
#include "script/legacy_bindings.h"
#include "script/permissions.h"
#include "script/plugin.h"
#include "script/result.h"

#include <sol/sol.hpp>

#include <filesystem>
#include <map>
#include <string>
#include <unordered_set>
#include <vector>

namespace otter::script {

class ScriptEngine;

// The attribute table otter.plugin.define accepted during one plugin's
// probe. All fields optional:
//   priority — small loads first (default 50)
//   for      — {".org", "org"}: dot-prefixed matches the document path's
//              extension, a bare name matches the major mode name
//   on       — {"on_save"}: the first emission of that hook
//   cmd      — {"org_todo_cycle"}: the first otter.command.execute miss
//   keys     — {"<leader>ot"}: the first key press a keymap layer
//              misses that opens the sequence (the dispatcher replays)
//   requires — {"org_core"}: forced-load chain when this plugin loads
// Triggers present = lazy (the body waits); none = eager.
struct Plugin_triggers {
  std::vector<std::string> for_;
  std::vector<std::string> on;
  std::vector<std::string> cmd;
  std::vector<std::string> keys;
};

// A plugin directory's optional manifest.json (asset-ownership B). Every
// field is optional except the name; the manifest file itself is optional
// — a bare <name>/init.lua keeps working.
struct Plugin_manifest {
  // Required, [A-Za-z0-9_-]+, and MUST equal the containing directory's
  // name (the directory is the identity; the manifest cannot rename it).
  std::string name;
  std::string version;
  std::string description;
  // Relative to the plugin directory; must stay inside it.
  std::string entry = "init.lua";

  // -- manifest v2 (phase 20), all optional ----------------------------
  // Only "lua" is accepted in this build; "mixed" is rejected with a
  // clear native-plugins-unsupported error.
  std::string type = "lua";
  // A present array (including an explicit empty one) outranks the
  // define/directive declarations; `permissions_present` keeps "declared
  // zero" distinct from "field absent".
  Permission_set permissions;
  bool permissions_present = false;
  std::vector<std::string> dependencies;
};

// One discovered plugin awaiting its trigger.
struct Pending_plugin {
  std::string name;
  std::string path;
  int priority = 50;
  Plugin_triggers triggers;
  // The `keys` trigger strings pre-parsed at probe time (the alias
  // registry as of the probe: a trigger naming an alias defined later
  // never matches). A string that fails to parse logs once at probe and
  // never matches.
  std::vector<key::KeySequence> key_sequences;
  std::vector<std::string> requires_;
  sol::environment env; // the file-scoped environment the body runs in

  // Phase 20: the catalog identity and the effective declaration. The
  // permissions come from the manifest, the define spec, or the file
  // directive (in that precedence order); the probe fills the define
  // case after the sentinel.
  Plugin_root root = Plugin_root::user_plugin;
  std::string owner_id;
  Permission_set permissions;
  std::string permissions_source = "none";
};

// One queued load request.
struct Load_request {
  std::string name;
};

class ScriptLoader {
  static const otter::log::Logger log_;

public:
  explicit ScriptLoader(ScriptEngine &engine);

  // The user config path (OTTER_CONFIG wins, else config_dir/init.lua).
  // The dashboard's "open user config" row opens it; empty when no usable
  // config dir exists.
  std::string user_config_path() const;

  ScriptLoader(const ScriptLoader &) = delete;
  ScriptLoader &operator=(const ScriptLoader &) = delete;

  // The startup load sequence (ruling 1): the built-in assets
  // (builtin/modal_vim.lua, builtin/shared.lua, then builtin/modes/*.lua),
  // then user init.lua — whose failure rolls back and re-asserts the
  // shipped default keymap — then the plugins/ scan (eager entries drain
  // in priority order; lazy entries wait). `builtin_dir` is the
  // executable directory whose builtin/ subtree holds the shipped assets
  // ("" resolves them relative to the working directory; missing-asset
  // quietness there is governed by warn_missing_asset — silent only when
  // BOTH roots are empty); it is remembered for reload(). Reads
  // OTTER_NO_PLUGIN / OTTER_NO_CONFIG (the test escapes) and
  // OTTER_CONFIG (an explicit init.lua path) itself.
  void load_all(const std::string &builtin_dir);

  // One file with per-file snapshot/rollback: a missing file is a quiet
  // success; a broken one rolls its changes back and returns the error
  // (detail = script error, rollback = a restore failure, if any). This
  // is App::load_config / load_plugin's contract.
  [[nodiscard]] script::Result<void> load_file(const std::string &path);

  // Phase 20: load a file that belongs to a catalog unit (a builtin asset
  // or init.lua). Parses the permission directive before running, records
  // the unit in the catalog, and runs it under its owner id. Builtin roots
  // are trusted all; user units default-deny.
  [[nodiscard]] script::Result<void>
  load_owned_file(const std::string &path, std::string owner_id,
                  Plugin_root root, std::string name);

  // -- trigger evaluation points (ruling 16) ----------------------------
  // A hook emission: enqueue pending plugins whose `on` list names this
  // event, then let the dispatcher emit. (The engine's emit_hook calls
  // note_on_trigger BEFORE the hooks run.)
  void note_on_trigger(std::string_view name);

  // A document opened: enqueue pending plugins whose `for` list matches
  // the path extension (dot-prefixed entries) or the major mode name
  // (bare entries).
  void note_for_triggers(const std::string &path,
                         const std::string &major_mode);

  // An otter.command.execute miss: enqueue pending plugins whose `cmd`
  // list names the command; true when one did (the caller drains and
  // retries the lookup once).
  bool note_cmd_trigger(const std::string &name);

  // A key press every keymap layer missed (App::dispatch_key, batch B):
  // enqueue pending plugins whose `keys` list opens with this key; true
  // when one did (the caller drains and re-dispatches the same key once
  // so the freshly loaded bindings answer it immediately).
  bool note_keys_trigger(const key::Key &key);

  // Drain the load queue: smallest priority first, ties by name; a
  // failing plugin is skipped (logged), the rest still load. Safe to
  // call re-entrantly (a nested call returns immediately; the outer
  // loop keeps going until the queue is empty). True when at least one
  // plugin loaded: a lazy `for` load can register the major a document
  // that is ALREADY open needs (the engine re-evaluates its stack then).
  bool drain();

  // The user escape hatch (ruling 16): load a pending plugin right
  // now. False when no such plugin is pending (or it fails).
  bool request_load(const std::string &name);

  // The define probe: the shared otter.plugin.define binding forwards
  // here. During a probe it records the attribute table and aborts the
  // file with the sentinel error (the probe's pcall eats it); during a
  // real load it is a no-op (a re-run's header must not re-record).
  void handle_define(const sol::table &spec);

  // -- reload support --------------------------------------------------
  // Drop the pending/queue/loaded tables and every stored environment
  // (they reference the old state). Called by reload() BEFORE the state
  // is rebuilt.
  void reset_for_reload();

  // The builtin directory the last load_all ran with (reload reuses
  // it).
  const std::string &builtin_dir() const { return builtin_dir_; }

  // The workspace root whose <root>/.otter/plugins is scanned when the
  // root is trusted (WP5). App::set_workspace keeps it current; an empty
  // root disables the workspace pass.
  void set_workspace_root(std::string root) {
    workspace_root_ = std::move(root);
  }
  [[nodiscard]] const std::string &workspace_root() const {
    return workspace_root_;
  }
  // True when <root>/.otter/plugins holds at least one Lua unit (the trust
  // prompt's "there is something to load" predicate). The trust decision
  // itself lives in Plugin_registry.
  [[nodiscard]] bool workspace_has_candidates() const;

  // For tests: registry sizes.
  std::size_t pending_count() const { return pending_.size(); }
  std::size_t queued_count() const { return queue_.size(); }
  bool is_loaded(const std::string &name) const {
    return loaded_.contains(name);
  }

private:
  // -- discovery ---------------------------------------------------------
  // The plugins/ directory (config_dir/plugins).
  std::filesystem::path plugins_dir() const;
  // <workspace_root>/.otter/plugins; empty when no workspace is set.
  std::filesystem::path workspace_plugins_dir() const;
  // The built-in phase (OTTER_NO_PLUGIN gates it all): modal_vim.lua,
  // then shared.lua (the helper module the modes import), then every
  // builtin/modes/*.lua (name-sorted), each under per-file rollback with
  // its failure logged (the C++ defaults stand).
  void load_builtin_assets();
  // The init.lua fallback (ruling 1): the shipped Lua twin of the C++
  // default keymap, loaded once right after a FAILED init.lua. Gated by
  // OTTER_NO_PLUGIN like every built-in asset; a missing file is quiet
  // only when BOTH roots are empty (the rollback already restored the
  // C++ defaults there — see warn_missing_asset).
  void load_default_keymap();
  // <builtin_dir>/builtin/<relative>, or builtin/<relative> relative to
  // the working directory when builtin_dir_ is empty. OTTER_RESOURCE_DIR
  // (asset-ownership B) replaces both when set: the installed
  // share/otter/builtin tree is the read location — the env-rooted path
  // comes back on hit AND miss (the missing-asset warning names the
  // install location); only without the env root does the exe-dir copy
  // serve.
  [[nodiscard]] std::filesystem::path
  builtin_asset(std::string_view relative) const;
  // One warning for an asset expected under an explicit root; silent only
  // when BOTH roots are empty (a barebones binary, where the C++ defaults
  // are the intended behavior) — the env resource root counts as explicit.
  void warn_missing_asset(const std::filesystem::path &asset) const;
  // Scan the plugin roots (asset-ownership B): the built-in root
  // (<resource_root>/plugins) probes first, the user's <config_dir>/plugins
  // second — same name twice, the user's probe replaces the built-in's
  // pending entry. The gates are per root: OTTER_NO_PLUGIN closes the
  // built-in pass alone, OTTER_NO_CONFIG the user pass alone; identical
  // roots (config_dir == the executable dir) scan once, under both
  // gates. Appends pending entries; eager ones also queue.
  void scan_plugins();

  // The install-time resource root (asset-ownership B): OTTER_RESOURCE_DIR
  // when set, else the executable directory (builtin_dir_). The built-in
  // plugins and the shipped queries live at the root's level.
  [[nodiscard]] std::filesystem::path resource_root() const;
  // <resource_root>/plugins: the shipped (built-in) plugins' scan root.
  [[nodiscard]] std::filesystem::path builtin_plugins_dir() const;

  // -- loading -----------------------------------------------------------
  // Probe one plugin file in its fresh environment: records define
  // attributes (sentinel abort) or runs the whole file (no define).
  // `manifest` is the plugin's parsed manifest (null for a bare plugin);
  // its v2 declarations seed permissions and dependencies. Returns false
  // (logged) when the file errors outside the sentinel.
  bool probe(const std::string &name, const std::string &path,
             Plugin_root root, const Plugin_manifest *manifest);
  // Load one pending plugin for real: force-loads its requires chain
  // first, then the full file run under per-file rollback. Marks the
  // plugin attempted either way (a failure is terminal this session).
  bool load_pending(const std::string &name);

  // Run one Lua file: global env when `env` is null (modal_vim,
  // init.lua), the file-scoped environment otherwise. Rolls the
  // snapshot back on failure and reports the script error. `owner` tags
  // the execution for the permission check (phase 20; the scope itself
  // lands with the owner stack in WP3).
  [[nodiscard]] script::Result<void>
  run_source(const std::string &path, const std::string &bytes,
             const sol::environment *env, std::string_view owner);
  [[nodiscard]] script::Result<void> run_file(const std::string &path,
                                              const sol::environment *env);

  // The engine whose registries every file mutates.
  ScriptEngine &engine_;
  // The define probe's recording slot + the mode flag.
  bool probing_ = false;
  sol::table probe_define_;
  bool probe_define_seen_ = false;
  // Sentinel error text the probe's pcall recognizes.
  static constexpr std::string_view kDefineSentinel =
      "otter:plugin.define probe sentinel";

  std::map<std::string, Pending_plugin> pending_;
  std::vector<Load_request> queue_;
  std::unordered_set<std::string> loaded_;
  // Names currently loading (the requires-chain cycle guard).
  std::unordered_set<std::string> loading_;
  bool draining_ = false;
  // The builtin directory remembered from the last load_all (reload
  // reuses it).
  std::string builtin_dir_;
  // The active workspace root (UTF-8); empty disables the workspace pass.
  std::string workspace_root_;
};

} // namespace otter::script
