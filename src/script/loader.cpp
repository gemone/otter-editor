#include "script/loader.h"

#include "file/file.h"
#include "log/log.h"
#include "platform/path.h"
#include "platform/config.h"
#include "script/rollback.h"
#include "script/script.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace otter::script {

const otter::log::Logger ScriptLoader::log_ = {};

namespace {

// The plugins/ entries sort by name so discovery (and the probe order)
// is stable regardless of directory order. `manifest_error` carries a
// failed manifest read (asset-ownership B): such an entry is never
// probed — the scan warns and skips it, leaving siblings untouched.
struct Discovered {
  std::string name;
  std::string path;
  std::string manifest_error;
};

// The plugin manifest (asset-ownership B): parse <dir>/manifest.json
// into a Plugin_manifest. No manifest FILE is a bare plugin: nullopt
// with `*err` untouched. A present-but-invalid manifest: nullopt with
// `*err` filled (the caller warns once and skips the plugin BEFORE any
// probe). Schema (manifest v1):
//   name        string  required, [A-Za-z0-9_-]+, the containing
//                       directory's name
//   version     string? optional; a non-string is an error
//   description string? optional; a non-string is an error
//   entry       string? optional, default "init.lua"; must be relative
//                       and resolve inside the plugin directory
// Unknown keys are ignored; nothing throws (the parse runs non-throwing).
std::optional<Plugin_manifest> read_manifest(const std::filesystem::path &dir,
                                             std::string *err) {
  err->clear();
  const std::filesystem::path file = dir / "manifest.json";
  std::error_code ec;
  if (!std::filesystem::exists(file, ec)) {
    // Absent = bare plugin (drop-in UX); an unreadable parent is an
    // error worth reporting.
    if (ec)
      *err = "manifest.json unreadable: " + ec.message();
    return std::nullopt;
  }
  std::ifstream in(file, std::ios::binary);
  if (!in) {
    *err = "manifest.json cannot be opened";
    return std::nullopt;
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  const nlohmann::json root = nlohmann::json::parse(buffer.str(), nullptr,
                                                    /*allow_exceptions=*/false);
  if (root.is_discarded()) {
    *err = "manifest.json is not valid JSON";
    return std::nullopt;
  }
  if (!root.is_object()) {
    *err = "manifest.json must be a JSON object";
    return std::nullopt;
  }

  // -- name: required, restricted charset, directory identity ----------
  const auto name_it = root.find("name");
  if (name_it == root.end() || !name_it->is_string()) {
    *err = "manifest.json: \"name\" must be a string";
    return std::nullopt;
  }
  const std::string name = name_it->get<std::string>();
  const auto name_ok = [](const std::string &candidate) {
    if (candidate.empty())
      return false;
    // Explicit ASCII ranges: std::isalnum is locale-sensitive after
    // main's setlocale(LC_ALL, "") — a non-C locale would widen the
    // charset (and the wrong-char warning) past the manifest contract.
    for (const char c : candidate)
      if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
            (c >= 'a' && c <= 'z') || c == '-' || c == '_'))
        return false;
    return true;
  };
  if (!name_ok(name)) {
    *err = "manifest.json: \"name\" must match [A-Za-z0-9_-]+";
    return std::nullopt;
  }
  if (name != platform::path_to_utf8(dir.filename())) {
    *err = "manifest.json: \"name\" '" + name +
           "' does not match the directory name '" +
           platform::path_to_utf8(dir.filename()) + "'";
    return std::nullopt;
  }

  // -- optional string fields -------------------------------------------
  Plugin_manifest out;
  const auto read_string_field = [&](const char *key,
                                     std::string &field) -> bool {
    const auto it = root.find(key);
    if (it == root.end())
      return true; // absent: the field stays at its default
    if (!it->is_string()) {
      *err = std::string("manifest.json: \"") + key + "\" must be a string";
      return false;
    }
    field = it->get<std::string>();
    return true;
  };
  if (!read_string_field("version", out.version))
    return std::nullopt;
  if (!read_string_field("description", out.description))
    return std::nullopt;
  if (!read_string_field("entry", out.entry))
    return std::nullopt;

  // -- entry: relative, stays inside the plugin directory ---------------
  const std::filesystem::path entry_path(out.entry);
  // The normalized form's root bits are the portable "absolute-ish"
  // test: is_absolute() misses the drive-relative Windows form
  // ("C:init.lua" — a root_name without a root directory), and a rooted
  // path ("\x" on Windows) resolves against the current drive's root.
  // Both count as leaving the plugin directory.
  const std::filesystem::path normalized = entry_path.lexically_normal();
  if (entry_path.empty() || normalized.has_root_name() ||
      normalized.has_root_directory()) {
    *err = "manifest.json: \"entry\" must be a relative path";
    return std::nullopt;
  }
  // Any ".." surviving normalization escapes the directory ("a/../.."
  // normalizes to "..", so a single component scan covers nested escapes).
  for (const auto &part : normalized) {
    if (part == "..") {
      *err = "manifest.json: \"entry\" must stay inside the plugin directory";
      return std::nullopt;
    }
  }
  return out;
}

std::vector<Discovered> discover(const std::filesystem::path &dir) {
  std::vector<Discovered> found;
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec))
    return found;
  for (const std::filesystem::directory_entry &entry :
       std::filesystem::directory_iterator(dir, ec)) {
    const std::filesystem::path p = entry.path();
    if (entry.is_directory()) {
      // The manifest is optional (drop-in UX): a bare <name>/init.lua
      // keeps working exactly as before. A present manifest defines the
      // entry file; its name field must equal the directory name, so the
      // directory stays the identity either way.
      std::string err;
      const std::optional<Plugin_manifest> manifest = read_manifest(p, &err);
      const std::string entry_file = manifest ? manifest->entry : "init.lua";
      const std::filesystem::path entry_file_path = p / entry_file;
      if (!std::filesystem::exists(entry_file_path, ec)) {
        // A manifest that names a missing file broke its contract (warn);
        // an invalid manifest with no loadable entry is still the dir's
        // own story worth one warning (the inert dir would otherwise
        // vanish silently); a bare directory without init.lua is simply
        // not a plugin (quiet, the pre-B behavior).
        if (manifest)
          found.push_back({platform::path_to_utf8(p.filename()),
                           platform::path_to_utf8(entry_file_path),
                           "manifest entry '" + entry_file + "' is missing"});
        else if (!err.empty())
          found.push_back({platform::path_to_utf8(p.filename()), {}, err});
        continue;
      }
      found.push_back({platform::path_to_utf8(p.filename()),
                       platform::path_to_utf8(entry_file_path), err});
      continue;
    }
    if (p.extension() == ".lua")
      found.push_back(
          {platform::path_to_utf8(p.stem()), platform::path_to_utf8(p)});
  }
  std::sort(
      found.begin(), found.end(),
      [](const Discovered &a, const Discovered &b) { return a.name < b.name; });
  return found;
}

bool file_exists(const std::filesystem::path &path) {
  std::error_code ec;
  return !path.empty() && std::filesystem::exists(path, ec);
}

} // namespace

ScriptLoader::ScriptLoader(ScriptEngine &engine) : engine_(engine) {}

void ScriptLoader::load_all(const std::string &builtin_dir) {
  // Canonicalized like the other roots (canon_or_same): the shared-root
  // compare in scan_plugins is lexical, and an aliased exe path would
  // otherwise double-probe the shared plugins (and log a false
  // "overrides the built-in" line). The barebones "" stays "".
  builtin_dir_ = builtin_dir.empty()
                     ? std::string{}
                     : platform::path_to_utf8(
                           platform::canon_or_same(builtin_dir));
  // A load_all is the whole sequence (also after a reload): tables
  // rebuild from scratch.
  pending_.clear();
  queue_.clear();
  loaded_.clear();

  // 1. the built-in assets ship under <base>/builtin/: the modal plugin
  // loads FIRST so the user's config overrides anything it defines; then
  // shared.lua (the helper module the modes import) and finally every
  // builtin/modes/*.lua. OTTER_NO_PLUGIN is the test escape; a barebones
  // binary (empty root) stays quiet about the missing files, while an
  // explicit root that lacks them is a packaging error worth one line
  // each.
  if (!platform::env_var("OTTER_NO_PLUGIN")) {
    const std::filesystem::path modal = builtin_asset("modal_vim.lua");
    if (file_exists(modal)) {
      auto loaded = load_file(platform::path_to_utf8(modal));
      if (!loaded)
        log_.warning("builtin plugin failed, defaults retained: " +
                     script::message(loaded.error()));
    } else {
      warn_missing_asset(modal);
    }
    // The panel/state key layers: the non-base shortcuts live here so a
    // user config rebinds or unbinds them (otter.panel.unbind /
    // otter.state.unbind) without touching the binary.
    const std::filesystem::path default_keys =
        builtin_asset("default_keys.lua");
    if (file_exists(default_keys)) {
      auto loaded = load_file(platform::path_to_utf8(default_keys));
      if (!loaded)
        log_.warning("builtin key layers failed, defaults retained: " +
                     script::message(loaded.error()));
    } else {
      warn_missing_asset(default_keys);
    }
    // The M-x font panel: the default command over the font picker surface
    // (otter.font.open_picker) plus the picker's key rows.
    const std::filesystem::path font_panel = builtin_asset("font_panel.lua");
    if (file_exists(font_panel)) {
      auto loaded = load_file(platform::path_to_utf8(font_panel));
      if (!loaded)
        log_.warning("builtin font panel failed: " +
                     script::message(loaded.error()));
    } else {
      warn_missing_asset(font_panel);
    }
    // The file-tree context menu's default actions (open/reveal/copy path):
    // same escape as every built-in asset (OTTER_NO_PLUGIN suppresses), and
    // a user config re-registering the same names overrides them (the
    // duplicate-name replace contract). The menu file is all-or-nothing:
    // a load failure leaves NO default rows (nothing retained).
    const std::filesystem::path menu = builtin_asset("filetree_menu.lua");
    if (file_exists(menu)) {
      auto loaded = load_file(platform::path_to_utf8(menu));
      if (!loaded)
        log_.warning("builtin filetree menu failed to load: " +
                     script::message(loaded.error()));
    } else {
      warn_missing_asset(menu);
    }
    // The modes call into this helper module through their own import;
    // preloading it keeps a mode from depending on directory order.
    const std::filesystem::path shared = builtin_asset("shared.lua");
    if (file_exists(shared)) {
      auto loaded = load_file(platform::path_to_utf8(shared));
      if (!loaded)
        log_.warning("builtin helpers failed, modes may degrade: " +
                     script::message(loaded.error()));
    } else {
      warn_missing_asset(shared);
    }
    load_builtin_assets();
  }

  // 2. the user's init.lua mutates the same keymaps the defaults loaded
  // into. A failure rolls back (inside load_file) and lands on the
  // shipped Lua twin of the C++ default keymap (ruling 1's fallback —
  // batch A skipped it, C3 fills it in). OTTER_NO_CONFIG skips the
  // whole user phase — the test escape; OTTER_CONFIG names an explicit
  // init.lua path.
  if (!platform::env_var("OTTER_NO_CONFIG")) {
    const std::string cfg = user_config_path();
    if (!cfg.empty()) {
      auto loaded = load_file(cfg);
      if (!loaded) {
        log_.warning("config failed, defaults retained: " +
                     script::message(loaded.error()));
        load_default_keymap();
      }
    }
  }

  // 3. the plugins/ scan (asset-ownership B): the built-in root rides
  //    OTTER_NO_PLUGIN alone and the user root OTTER_NO_CONFIG alone —
  //    each escape suppresses only its own pass, so scan_plugins reads
  //    the gates itself. One drain afterwards: eager entries load in
  //    priority order through the same queue as the triggers, always
  //    after init.lua.
  scan_plugins();
  drain();
}

// The built-in mode assets: <base>/builtin/modes/*.lua, name-sorted so the
// registration order is stable regardless of directory order. Each runs
// under per-file rollback with its failure logged (one broken mode file
// must not keep the others from loading).
void ScriptLoader::load_builtin_assets() {
  const std::filesystem::path modes_dir = builtin_asset("modes");
  std::error_code ec;
  if (!std::filesystem::is_directory(modes_dir, ec))
    warn_missing_asset(modes_dir);
  for (const Discovered &found : discover(modes_dir)) {
    auto loaded = load_file(found.path);
    if (!loaded)
      log_.warning(
          "builtin mode '" + found.name +
          "' failed, defaults retained: " + script::message(loaded.error()));
  }
}

// The shipped fallback keymap: loaded once right after a failed
// init.lua so the base layer re-asserts the C++ defaults through the
// Lua path (ruling 1). OTTER_NO_PLUGIN gates it like every built-in
// asset; a missing file is quiet only for a barebones root — the
// rollback already restored the C++ defaults there.
void ScriptLoader::load_default_keymap() {
  if (platform::env_var("OTTER_NO_PLUGIN"))
    return;
  const std::filesystem::path path = builtin_asset("default_keymap.lua");
  if (!file_exists(path)) {
    warn_missing_asset(path);
    return;
  }
  auto loaded = load_file(platform::path_to_utf8(path));
  if (!loaded)
    log_.warning("fallback keymap failed, C++ defaults retained: " +
                 script::message(loaded.error()));
}

// The built-in asset lookup (asset-ownership B): <resource>/builtin/<rel>
// when OTTER_RESOURCE_DIR is set — with an installed share/otter layout
// the exe-dir copy of builtin/ is dead weight, so the env root is the
// read location: a hit serves from it, and a MISS keeps returning the
// env-rooted path so warn_missing_asset names the install location. Only
// without an env root does the exe-dir copy serve (the dev tree stays
// relocatable; the barebones contract: builtin_dir_ empty and no env root
// means builtin/... relative to the working directory).
std::filesystem::path
ScriptLoader::builtin_asset(std::string_view relative) const {
  const std::filesystem::path rel =
      std::filesystem::path("builtin") /
      platform::path_from_utf8(relative);
  if (const std::filesystem::path from_env = platform::resource_dir();
      !from_env.empty())
    return from_env / rel;
  return builtin_dir_.empty() ? rel : platform::path_from_utf8(builtin_dir_) / rel;
}

void ScriptLoader::warn_missing_asset(
    const std::filesystem::path &asset) const {
  // Empty roots everywhere = a barebones binary: the C++ defaults ARE the
  // intended behavior, so nobody needs a warning. An explicit root (the
  // env resource root or the exe dir) missing an asset expected under
  // builtin/ is a packaging error.
  if (builtin_dir_.empty() && platform::resource_dir().empty())
    return;
  log_.warning("builtin asset missing: {}", platform::path_to_utf8(asset));
}

std::string ScriptLoader::user_config_path() const {
  if (auto custom = platform::env_var("OTTER_CONFIG"))
    return *custom;
  const std::filesystem::path dir = platform::config_dir();
  return dir.empty() ? std::string{}
                     : platform::path_to_utf8(dir / "init.lua");
}

std::filesystem::path ScriptLoader::plugins_dir() const {
  const std::filesystem::path dir = platform::config_dir();
  return dir.empty() ? std::filesystem::path{} : dir / "plugins";
}

script::Result<void> ScriptLoader::load_file(const std::string &path) {
  if (!file_exists(platform::path_from_utf8(path)))
    return {}; // no file: nothing to do, defaults stand
  // Per-file rollback (ruling 1): a broken file leaves exactly what
  // earlier files loaded intact.
  Snapshot snapshot = take_snapshot(engine_);
  const script::Result<void> ran = run_file(path, nullptr);
  if (ran)
    return {};
  const std::string rollback = restore_snapshot(engine_, snapshot);
  return std::unexpected(script::Error{ran.error().detail, rollback});
}

script::Result<void> ScriptLoader::run_file(const std::string &path,
                                            const sol::environment *env) {
  sol::state &lua = engine_.lua_state()->sol();
  // Read through the file layer: its paths are UTF-8 on every platform,
  // while lua's loadfile would decode the name through the ANSI code page
  // on Windows. The chunk name keeps error messages naming the file.
  const auto bytes = file::read_all(path);
  if (!bytes)
    return std::unexpected(script::Error{
        "cannot read " + path + ": " + file::message(bytes.error()), {}});
  const std::string chunk = "@" + path;
  const sol::protected_function_result result =
      env == nullptr
          ? lua.safe_script(*bytes, sol::script_pass_on_error, chunk)
          : lua.safe_script(*bytes, *env, sol::script_pass_on_error, chunk);
  if (result.valid())
    return {};
  const sol::error err = result;
  return std::unexpected(script::Error{err.what(), {}});
}

void ScriptLoader::note_on_trigger(std::string_view name) {
  for (const auto &[plugin_name, plugin] : pending_) {
    (void)plugin_name;
    if (loaded_.contains(plugin_name))
      continue;
    const std::vector<std::string> &wanted = plugin.triggers.on;
    if (std::find(wanted.begin(), wanted.end(), name) != wanted.end())
      queue_.push_back({plugin_name});
  }
}

void ScriptLoader::note_for_triggers(const std::string &path,
                                     const std::string &major_mode) {
  if (pending_.empty())
    return;
  // The path extension normalizes the same way the mode manager does:
  // lowercase, leading dot included.
  std::string ext =
      platform::path_to_utf8(platform::path_from_utf8(path).extension());
  std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  if (!ext.empty() && ext.front() != '.')
    ext.insert(ext.begin(), '.');
  for (const auto &[plugin_name, plugin] : pending_) {
    if (loaded_.contains(plugin_name))
      continue;
    const bool hit =
        std::find(plugin.triggers.for_.begin(), plugin.triggers.for_.end(),
                  ext) != plugin.triggers.for_.end() ||
        (!major_mode.empty() &&
         std::find(plugin.triggers.for_.begin(), plugin.triggers.for_.end(),
                   major_mode) != plugin.triggers.for_.end());
    if (hit)
      queue_.push_back({plugin_name});
  }
}

bool ScriptLoader::note_cmd_trigger(const std::string &name) {
  bool queued = false;
  for (const auto &[plugin_name, plugin] : pending_) {
    if (loaded_.contains(plugin_name))
      continue;
    if (std::find(plugin.triggers.cmd.begin(), plugin.triggers.cmd.end(),
                  name) != plugin.triggers.cmd.end()) {
      queue_.push_back({plugin_name});
      queued = true;
    }
  }
  return queued;
}

bool ScriptLoader::note_keys_trigger(const key::Key &key) {
  bool queued = false;
  for (const auto &[plugin_name, plugin] : pending_) {
    if (loaded_.contains(plugin_name))
      continue;
    for (const key::KeySequence &seq : plugin.key_sequences) {
      if (seq.empty() || seq.front() != key)
        continue;
      queue_.push_back({plugin_name});
      queued = true;
      break;
    }
  }
  return queued;
}

bool ScriptLoader::drain() {
  if (draining_)
    return false; // a nested call re-enters from a plugin body; the
                  // outer loop keeps going until the queue is empty
  draining_ = true;
  bool loaded_any = false;
  while (!queue_.empty()) {
    // The next request is the smallest (priority, name) pair: ruling
    // 16's eager order and same-event trigger order. Stale names (no
    // pending entry) sort last and skip below.
    auto priority_of = [&](const Load_request &request) {
      const auto it = pending_.find(request.name);
      return it == pending_.end() ? 50 : it->second.priority;
    };
    auto best = queue_.begin();
    for (auto it = queue_.begin() + 1; it != queue_.end(); ++it) {
      const int pa = priority_of(*it);
      const int pb = priority_of(*best);
      if (pa != pb ? pa < pb : it->name < best->name)
        best = it;
    }
    const Load_request request = *best;
    queue_.erase(best);
    if (loaded_.contains(request.name) || !pending_.contains(request.name))
      continue;
    if (load_pending(request.name))
      loaded_any = true;
  }
  draining_ = false;
  return loaded_any;
}

bool ScriptLoader::request_load(const std::string &name) {
  if (!pending_.contains(name))
    return false;
  if (loaded_.contains(name))
    return true;
  return load_pending(name);
}

void ScriptLoader::handle_define(const sol::table &spec) {
  if (!probing_)
    return; // a real run's re-executed header records nothing
  probe_define_ = spec;
  probe_define_seen_ = true;
  // The sentinel aborts the file before its body runs; the probe's
  // pcall eats exactly this error.
  throw std::runtime_error(std::string(kDefineSentinel));
}

void ScriptLoader::reset_for_reload() {
  pending_.clear();
  queue_.clear();
  loaded_.clear();
  loading_.clear();
  probe_define_ = sol::lua_nil;
  probe_define_seen_ = false;
  probing_ = false;
}

bool ScriptLoader::probe(const std::string &name, const std::string &path) {
  // A fresh file-scoped environment (ruling 14): reads fall through to
  // the global table (otter, package, require stay shared), writes stay
  // local to this file. The probe is a DETECTION pass: its side
  // effects roll back whatever happens, the full run re-applies them.
  sol::state &lua = engine_.lua_state()->sol();
  sol::environment env(lua, sol::create, lua.globals());
  pending_.insert_or_assign(name,
                            Pending_plugin{name, path, 50, {}, {}, {}, env});
  Snapshot snapshot = take_snapshot(engine_);

  probing_ = true;
  probe_define_seen_ = false;
  const script::Result<void> ran = run_file(path, &env);
  probing_ = false;
  restore_snapshot(engine_, snapshot, /*announce_actions=*/false);

  Pending_plugin &plugin = pending_.at(name);
  if (ran) {
    // No define: the full run goes through the queue like any eager
    // entry.
    queue_.push_back({name});
    return true;
  }
  if (!probe_define_seen_ ||
      ran.error().detail.find(kDefineSentinel) == std::string::npos) {
    // An error outside the sentinel is a load failure (logged, the
    // plugin is skipped); the environment dies with the entry.
    pending_.erase(name);
    log_.warning("plugin '" + name + "' failed to load: " + ran.error().detail);
    return false;
  }
  // The define attributes came in — decide lazy vs eager from them.
  sol::table spec = probe_define_;
  plugin.priority = spec.get_or("priority", 50);
  const auto read_names = [&](const char *key, std::vector<std::string> &out) {
    if (sol::object list = spec[key]; list.is<sol::table>()) {
      for (const auto &entry : list.as<sol::table>()) {
        if (entry.second.is<std::string>())
          out.push_back(entry.second.as<std::string>());
      }
    }
  };
  read_names("for", plugin.triggers.for_);
  read_names("on", plugin.triggers.on);
  read_names("cmd", plugin.triggers.cmd);
  read_names("keys", plugin.triggers.keys);
  read_names("requires", plugin.requires_);

  // Batch B: the `keys` trigger strings pre-parse here, so a keystroke
  // never parses (the alias registry as of the probe: a trigger naming
  // an alias defined later never matches). A bad string logs once and
  // never matches — expand_key_name is the binding-table spelling (the
  // "<leader>ot" mixed group form included).
  for (const std::string &spec : plugin.triggers.keys) {
    try {
      plugin.key_sequences.push_back(expand_key_name(spec, engine_.aliases()));
    } catch (const std::invalid_argument &e) {
      log_.warning("plugin '" + name + "': bad keys trigger '" + spec +
                   "': " + e.what());
    }
  }

  const bool lazy =
      !plugin.triggers.for_.empty() || !plugin.triggers.on.empty() ||
      !plugin.triggers.cmd.empty() || !plugin.triggers.keys.empty();
  if (lazy)
    return true; // waits in the pending table for its trigger
  // Eager (a define without triggers): the queue loads it in priority
  // order right after the scan.
  queue_.push_back({name});
  return true;
}

bool ScriptLoader::load_pending(const std::string &name) {
  // Requires first (ruling 16: a lazy dependency force-loads with its
  // dependency). The loading_ set is the cycle guard: a `requires`
  // loop is rejected whole.
  if (!loading_.insert(name).second) {
    log_.error("plugin load cycle at '" + name + "'; the chain is rejected");
    loading_.erase(name);
    return false;
  }
  Pending_plugin &plugin = pending_.at(name);
  bool ok = true;
  for (const std::string &dep : plugin.requires_) {
    if (loaded_.contains(dep))
      continue;
    if (!pending_.contains(dep) || !load_pending(dep)) {
      log_.warning("plugin '" + name + "' skipped: its dependency '" + dep +
                   "' did not load");
      ok = false;
      break;
    }
  }

  // The full run under per-file rollback; attempted either way (a
  // failure is terminal this session, or every later trigger would
  // retry a broken file forever).
  if (ok) {
    Snapshot snapshot = take_snapshot(engine_);
    const script::Result<void> ran = run_file(plugin.path, &plugin.env);
    if (!ran) {
      const std::string rollback = restore_snapshot(engine_, snapshot);
      log_.warning(
          "plugin '" + name + "' failed to load: " +
          script::message(script::Error{ran.error().detail, rollback}));
      ok = false;
    }
  }
  loading_.erase(name);
  loaded_.insert(name);
  if (ok)
    pending_.erase(name); // a pending entry is a not-yet-loaded plugin
  return ok;
}

void ScriptLoader::scan_plugins() {
  // Two-root scan (asset-ownership B): the shipped plugins probe FIRST,
  // the user's SECOND — a name found in both roots means the user's
  // probe replaces the built-in's pending entry (insert_or_assign), the
  // user copy is the one that loads. The gates are per root: the
  // built-in root rides OTTER_NO_PLUGIN alone, the user root
  // OTTER_NO_CONFIG alone — either escape suppresses only its own pass,
  // so NO_CONFIG still loads the built-in plugins (the built-in assets
  // kept loading under NO_CONFIG all along).
  const std::filesystem::path builtin_root = builtin_plugins_dir();
  const std::filesystem::path user_root = plugins_dir();
  const bool builtin_on = !platform::env_var("OTTER_NO_PLUGIN");
  const bool user_on = !platform::env_var("OTTER_NO_CONFIG");
  struct Root {
    std::filesystem::path dir;
    bool builtin;
  };
  // Distinct roots: each pass by its own gate. A shared root (the
  // dev/test shape config_dir == the executable dir) is ONE body of
  // content — scanned once, as the user pass, and only under BOTH gates
  // (it is built-in content too, so either escape suppresses it).
  const bool shared = builtin_root == user_root;
  const Root roots[] = {
      {!shared && builtin_on ? builtin_root : std::filesystem::path{}, true},
      {(!shared || builtin_on) && user_on ? user_root : std::filesystem::path{},
       false},
  };
  for (const Root &root : roots) {
    for (const Discovered &found : discover(root.dir)) {
      // An invalid manifest skips ONLY that plugin, before any probe —
      // the scan's warning is the plan's "one warning, sibling isolation".
      if (!found.manifest_error.empty()) {
        log_.warning("plugin '" + found.name +
                     "' skipped: " + found.manifest_error);
        continue;
      }
      if (loaded_.contains(found.name))
        continue;
      if (!root.builtin && pending_.contains(found.name)) {
        // The user copy replaces the built-in's pending entry through
        // probe's insert_or_assign; the info line explains the swap. The
        // built-in probe's queued eager request dies with the entry it
        // described — a user copy that is itself lazy must not be
        // eager-loaded at the drain.
        std::erase_if(queue_, [&](const Load_request &request) {
          return request.name == found.name;
        });
        log_.info("user plugin '" + found.name + "' overrides the built-in");
      }
      (void)probe(found.name, found.path);
    }
  }
}

std::filesystem::path ScriptLoader::resource_root() const {
  // The env root wins; the empty fallback is builtin_dir_ (the
  // executable directory), which itself may be empty (the barebones
  // contract: "" resolves relative to the working directory).
  const std::filesystem::path from_env = platform::resource_dir();
  return from_env.empty() ? platform::path_from_utf8(builtin_dir_) : from_env;
}

std::filesystem::path ScriptLoader::builtin_plugins_dir() const {
  return resource_root() / "plugins";
}

} // namespace otter::script
