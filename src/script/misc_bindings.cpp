#include "script/misc_bindings.h"

#include "log/log.h"
#include "platform/config.h"
#include "platform/path.h"
#include "script/doc_usertype.h"
#include "script/loader.h"

#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace otter::script {

namespace {

bool valid_plugin_name(std::string_view name) {
  if (name.empty())
    return false;
  for (const char ch : name) {
    const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                    (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
    if (!ok)
      return false;
  }
  return true;
}

} // namespace

const otter::log::Logger Misc_bindings::log_ = {};

Misc_bindings::Misc_bindings(ScriptEngine &engine,
                             std::vector<ApiEntry> *manifest)
    : engine_(engine), manifest_(manifest) {}

void Misc_bindings::bind_all(sol::state &lua) {
  // Closures capture copies bound to the engine object and the manifest
  // vector — never `this` (the binder dies when bind_all returns).
  ScriptEngine &engine = engine_;
  std::vector<ApiEntry> *manifest = manifest_;

  sol::table otter = lua["otter"].get_or_create<sol::table>();

  // otter.log: the message passes through as-is; the prefix comes from
  // the compile-time source_location default at these wrappers.
  sol::table log_table = otter["log"].get_or_create<sol::table>();
  log_table.set_function(
      "info", [](const std::string &message) { log_.info(message); });
  record_api_entry(manifest, "log.info", "message:string", "");
  log_table.set_function(
      "warning", [](const std::string &message) { log_.warning(message); });
  record_api_entry(manifest, "log.warning", "message:string", "");
  log_table.set_function(
      "error", [](const std::string &message) { log_.error(message); });
  record_api_entry(manifest, "log.error", "message:string", "");
  log_table.set_function(
      "debug", [](const std::string &message) { log_.debug(message); });
  record_api_entry(manifest, "log.debug", "message:string", "");

  // otter.time.now_ms: steady-clock milliseconds.
  sol::table time_table = otter["time"].get_or_create<sol::table>();
  time_table.set_function("now_ms", []() -> long long {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  });
  record_api_entry(manifest, "time.now_ms", "", "integer");

  // otter.config: forwarders onto the engine's ConfigStore.
  sol::table config = otter["config"].get_or_create<sol::table>();
  config.set_function("set",
                      [&engine](const std::string &key, sol::object value) {
                        engine.config().set(key, std::move(value));
                      });
  record_api_entry(manifest, "config.set", "key:string, value", "");
  config.set_function("get",
                      [&engine](const std::string &key, sol::object fallback) {
                        return engine.config().get(key, fallback);
                      });
  record_api_entry(manifest, "config.get", "key:string, default?", "any");
  config.set_function("has", [&engine](const std::string &key) {
    return engine.config().has(key);
  });
  record_api_entry(manifest, "config.has", "key:string", "boolean");
  config.set_function("clear", [&engine]() { engine.config().clear(); });
  record_api_entry(manifest, "config.clear", "", "");

  // otter.slot: the ask-point registration (ruling 13). register
  // REPLACES the (name, mode) point; {mode="org"} targets one mode's
  // layer, no opts = the global registration. The slot names Otter asks
  // today: indent.compute, format.before_save, statusline.render,
  // hover.content, tabbar.render, filetree.render (search.highlight /
  // fold.compute arrive with those features).
  const auto opts_mode = [](sol::variadic_args va) {
    std::string mode;
    for (const sol::object item : va) {
      if (item.is<sol::table>()) {
        mode = item.as<sol::table>().get_or("mode", std::string{});
        break;
      }
    }
    return mode;
  };
  sol::table slot_table = otter["slot"].get_or_create<sol::table>();
  slot_table.set_function(
      "register",
      [&engine, opts_mode](const std::string &name, sol::protected_function fn,
                           sol::variadic_args va) {
        engine.slots().register_slot({name, opts_mode(std::move(va))},
                                     std::move(fn),
                                     std::string(engine.current_owner()));
      });
  record_api_entry(manifest, "slot.register",
                   "name:string, fn:function, {mode?}=", "");
  slot_table.set_function(
      "unregister",
      [&engine, opts_mode](const std::string &name, sol::variadic_args va) {
        engine.slots().unregister_slot({name, opts_mode(std::move(va))});
      });
  record_api_entry(manifest, "slot.unregister", "name:string, {mode?}=", "");
  // The B3 spelling stays as a compatibility alias for one version cycle:
  // the SAME table under both names, so otter.slots.register and
  // otter.slot.register reach one registry. Docs write otter.slot only.
  otter["slots"] = slot_table;

  // otter.plugins / otter.plugin: the plugin catalog (phase 20). `all` /
  // `list` serialize every discovered unit; enable/disable only accept
  // user/workspace plugin ids (builtin assets and init.lua are not
  // toggles). The loader honors the disabled set on the next load_all and
  // set_enabled persists it through Plugin_registry.
  const auto row_to_table = [](sol::state_view view,
                               const Plugin_row &row) -> sol::table {
    sol::table item = view.create_table();
    item["id"] = row.id;
    item["name"] = row.name;
    item["version"] = row.version;
    item["description"] = row.description;
    item["path"] = row.path;
    item["root"] = row.root;
    item["workspace_root"] = row.workspace_root;
    item["permissions_source"] = row.permissions_source;
    item["error"] = row.error;
    sol::table permissions = view.create_table();
    for (std::size_t i = 0; i < row.permissions.size(); ++i)
      permissions[i + 1] = row.permissions[i];
    item["permissions"] = permissions;
    item["enabled"] = row.enabled;
    item["loaded"] = row.loaded;
    item["lazy"] = row.lazy;
    item["trusted"] = row.trusted;
    item["overridden"] = row.overridden;
    item["stale"] = row.stale;
    return item;
  };
  const auto rows_to_table = [&engine, row_to_table](sol::this_state ts) {
    sol::state_view view(ts);
    sol::table out = view.create_table();
    int index = 1;
    for (const Plugin_row &row : engine.plugins().rows())
      out[index++] = row_to_table(view, row);
    return out;
  };
  // Catalog mutations are host/builtin/init.lua only. A user or workspace
  // plugin must not disable itself (or another plugin) or request a reload
  // from inside its own load.
  const auto manage_allowed = [&engine]() {
    const std::string_view owner = engine.current_owner();
    return owner.empty() || owner.starts_with("builtin:") ||
           owner.starts_with("builtin-plugin:") ||
           owner.starts_with("user-config:");
  };
  sol::table plugins = otter["plugins"].get_or_create<sol::table>();
  plugins.set_function("all", rows_to_table);
  record_api_entry(manifest, "plugins.all", "", "table");
  plugins.set_function("pending_count", [&engine]() -> std::size_t {
    return engine.loader() == nullptr ? 0 : engine.loader()->pending_count();
  });
  record_api_entry(manifest, "plugins.pending_count", "", "integer");
  plugins.set_function(
      "enable", [&engine, manage_allowed](const std::string &id) {
        if (!manage_allowed()) {
          log_.warning("otter.plugins.enable denied for owner '" +
                       std::string(engine.current_owner()) + "'");
          return false;
        }
        return engine.plugins().set_enabled(id, true);
      });
  record_api_entry(manifest, "plugins.enable", "id:string", "boolean");
  plugins.set_function(
      "disable", [&engine, manage_allowed](const std::string &id) {
        if (!manage_allowed()) {
          log_.warning("otter.plugins.disable denied for owner '" +
                       std::string(engine.current_owner()) + "'");
          return false;
        }
        return engine.plugins().set_enabled(id, false);
      });
  record_api_entry(manifest, "plugins.disable", "id:string", "boolean");

  // otter.plugin management surface (WP6). list/info are read-only; the
  // mutating calls share the manage_allowed gate above.
  sol::table plugin = otter["plugin"].get_or_create<sol::table>();
  plugin.set_function("list", rows_to_table);
  record_api_entry(manifest, "plugin.list", "", "table");
  plugin.set_function(
      "info",
      [&engine, row_to_table](sol::this_state ts,
                              const std::string &id_or_name) -> sol::object {
        sol::state_view view(ts);
        const std::vector<Plugin_row> rows = engine.plugins().rows();
        const Plugin_row *by_id = nullptr;
        const Plugin_row *by_name = nullptr;
        const Plugin_row *active_name = nullptr;
        for (const Plugin_row &row : rows) {
          if (row.id == id_or_name)
            by_id = &row;
          if (row.name == id_or_name) {
            if (by_name == nullptr)
              by_name = &row;
            // Name lookup prefers the active copy over a shadowed one.
            if (active_name == nullptr ||
                (!row.overridden && active_name->overridden))
              active_name = &row;
          }
        }
        if (by_id != nullptr)
          return sol::make_object(view, row_to_table(view, *by_id));
        if (active_name != nullptr)
          return sol::make_object(view, row_to_table(view, *active_name));
        if (by_name != nullptr)
          return sol::make_object(view, row_to_table(view, *by_name));
        return sol::make_object(view, sol::lua_nil);
      });
  record_api_entry(manifest, "plugin.info", "id_or_name:string", "table?");
  plugin.set_function(
      "set_enabled",
      [&engine, manage_allowed](const std::string &id, bool enabled) {
        if (!manage_allowed()) {
          log_.warning("otter.plugin.set_enabled denied for owner '" +
                       std::string(engine.current_owner()) + "'");
          return false;
        }
        return engine.plugins().set_enabled(id, enabled);
      });
  record_api_entry(manifest, "plugin.set_enabled", "id:string, enabled:boolean",
                   "boolean");
  plugin.set_function("reload", [&engine, manage_allowed]() {
    if (!manage_allowed()) {
      log_.warning("otter.plugin.reload denied for owner '" +
                   std::string(engine.current_owner()) + "'");
      return false;
    }
    engine.request_reload();
    return true;
  });
  record_api_entry(manifest, "plugin.reload", "", "boolean");
  plugin.set_function(
      "workspace_trusted", [&engine](sol::optional<std::string> root) {
        ScriptLoader *loader = engine.loader();
        if (loader == nullptr)
          return false;
        const std::string resolved =
            root ? *root : loader->workspace_root();
        if (resolved.empty())
          return false;
        return engine.plugins().workspace_trusted(resolved);
      });
  record_api_entry(manifest, "plugin.workspace_trusted", "root:string?",
                   "boolean");
  plugin.set_function(
      "trust_workspace",
      [&engine, manage_allowed](sol::optional<std::string> root) {
        if (!manage_allowed()) {
          log_.warning("otter.plugin.trust_workspace denied for owner '" +
                       std::string(engine.current_owner()) + "'");
          return false;
        }
        ScriptLoader *loader = engine.loader();
        const std::string resolved =
            root ? *root
                 : (loader != nullptr ? loader->workspace_root()
                                      : std::string{});
        if (resolved.empty())
          return false;
        const bool trusted = engine.plugins().trust_workspace(resolved);
        // The workspace pass only re-runs on load_all; reloading now makes
        // a trusted workspace's plugins visible after the next tick. A
        // failed write leaves the in-memory trust in place, so reload only
        // when the decision actually took. Compare canonical forms: a
        // caller may spell the active root with a trailing slash or link.
        const auto canonical = [](std::string_view path) {
          return platform::path_to_utf8(platform::canon_or_same(
              platform::path_from_utf8(path)));
        };
        if (trusted && loader != nullptr &&
            canonical(resolved) ==
                canonical(loader->workspace_root()))
          engine.request_reload();
        return trusted;
      });
  record_api_entry(manifest, "plugin.trust_workspace", "root:string?",
                   "boolean");
  plugin.set_function(
      "install",
      [&engine, manage_allowed](const std::string &source,
                                sol::optional<bool> overwrite) {
        if (!manage_allowed()) {
          log_.warning("otter.plugin.install denied for owner '" +
                       std::string(engine.current_owner()) + "'");
          return false;
        }
        std::error_code ec;
        const std::filesystem::path src = platform::path_from_utf8(source);
        const bool src_is_dir = std::filesystem::is_directory(src, ec);
        if (ec) {
          log_.warning("otter.plugin.install: cannot inspect '" + source +
                       "': " + ec.message());
          return false;
        }
        const bool src_is_file = !src_is_dir && std::filesystem::is_regular_file(src, ec);
        if (ec) {
          log_.warning("otter.plugin.install: cannot inspect '" + source +
                       "': " + ec.message());
          return false;
        }
        if (!src_is_dir && !src_is_file) {
          log_.warning("otter.plugin.install: '" + source +
                       "' is not a directory or a .lua file");
          return false;
        }
        if (src_is_file &&
            platform::path_to_utf8(src.extension()) != ".lua") {
          log_.warning("otter.plugin.install: '" + source +
                       "' is not a .lua file");
          return false;
        }
        const std::string name =
            platform::path_to_utf8(src_is_dir ? src.filename() : src.stem());
        if (!valid_plugin_name(name)) {
          log_.warning("otter.plugin.install: invalid plugin name '" + name +
                       "'");
          return false;
        }
        const std::filesystem::path config_root = platform::config_dir();
        if (config_root.empty()) {
          log_.warning("otter.plugin.install: config directory is unavailable");
          return false;
        }
        const std::filesystem::path plugins_root = config_root / "plugins";
        if (auto made = platform::ensure_dir(plugins_root); !made) {
          log_.warning("otter.plugin.install: " + platform::message(made.error()));
          return false;
        }
        const std::filesystem::path dest =
            plugins_root /
            platform::path_from_utf8(src_is_dir ? name : name + ".lua");
        // A source that contains the destination (e.g. the whole config
        // dir) would recurse into its own copy; reject it. source == dest
        // is allowed and handled by the staged swap below.
        {
          std::error_code canon_ec;
          const std::filesystem::path canon_src =
              std::filesystem::weakly_canonical(src, canon_ec);
          const std::filesystem::path canon_dest =
              std::filesystem::weakly_canonical(dest, canon_ec);
          if (!canon_ec && canon_src != canon_dest) {
            const std::filesystem::path rel =
                std::filesystem::relative(canon_dest, canon_src, canon_ec);
            if (!canon_ec && !rel.empty() &&
                *rel.begin() != std::filesystem::path("..")) {
              log_.warning("otter.plugin.install: source contains the "
                           "destination; refusing the recursive copy");
              return false;
            }
          }
        }
        const bool dest_exists = std::filesystem::exists(dest, ec);
        if (ec) {
          log_.warning("otter.plugin.install: cannot inspect destination '" +
                       platform::path_to_utf8(dest) + "': " + ec.message());
          return false;
        }
        if (dest_exists && !overwrite.value_or(false)) {
          log_.warning("otter.plugin.install: '" + name +
                       "' is already installed");
          return false;
        }
        // Stage into a unique sibling temp and swap: a failed copy never
        // touches the installed copy, and overwrite moves the old copy to
        // a backup first so a failed final rename can restore it.
        std::filesystem::path staging = dest;
        staging += ".installing-" +
                   std::to_string(
                       std::chrono::steady_clock::now().time_since_epoch()
                           .count());
        std::error_code rm_ec;
        std::filesystem::remove_all(staging, rm_ec);
        if (rm_ec) {
          log_.warning("otter.plugin.install: cannot clear stale staging '" +
                       platform::path_to_utf8(staging) + "': " +
                       rm_ec.message());
          return false;
        }
        if (src_is_dir) {
          std::filesystem::copy(src, staging,
                                std::filesystem::copy_options::recursive, ec);
        } else {
          const bool copied = std::filesystem::copy_file(src, staging, ec);
          if (!ec && !copied)
            ec = std::make_error_code(std::errc::io_error);
        }
        if (ec) {
          std::error_code cleanup_ec;
          std::filesystem::remove_all(staging, cleanup_ec);
          log_.warning("otter.plugin.install: cannot copy '" + source +
                       "': " + ec.message());
          return false;
        }
        std::filesystem::path backup = dest;
        backup += ".old";
        bool dest_moved = false;
        if (dest_exists) {
          std::filesystem::remove_all(backup, rm_ec);
          if (rm_ec) {
            std::error_code cleanup_ec;
            std::filesystem::remove_all(staging, cleanup_ec);
            log_.warning("otter.plugin.install: cannot clear stale backup '" +
                         platform::path_to_utf8(backup) + "': " +
                         rm_ec.message());
            return false;
          }
          std::filesystem::rename(dest, backup, rm_ec);
          if (rm_ec) {
            std::error_code cleanup_ec;
            std::filesystem::remove_all(staging, cleanup_ec);
            log_.warning("otter.plugin.install: cannot replace '" +
                         platform::path_to_utf8(dest) + "': " +
                         rm_ec.message());
            return false;
          }
          dest_moved = true;
        }
        std::filesystem::rename(staging, dest, ec);
        if (ec) {
          std::error_code cleanup_ec;
          std::filesystem::remove_all(staging, cleanup_ec);
          if (dest_moved) {
            std::error_code restore_ec;
            std::filesystem::rename(backup, dest, restore_ec);
            if (restore_ec)
              log_.warning("otter.plugin.install: could not restore the "
                           "previous copy; it remains at '" +
                           platform::path_to_utf8(backup) + "'");
          }
          log_.warning("otter.plugin.install: cannot finish '" + name +
                       "': " + ec.message());
          return false;
        }
        if (dest_moved) {
          std::error_code cleanup_ec;
          std::filesystem::remove_all(backup, cleanup_ec);
        }
        engine.request_reload();
        return true;
      });
  record_api_entry(manifest, "plugin.install",
                   "source:string, overwrite?:boolean", "boolean");
  plugin.set_function(
      "remove", [&engine, manage_allowed](const std::string &id) {
        if (!manage_allowed()) {
          log_.warning("otter.plugin.remove denied for owner '" +
                       std::string(engine.current_owner()) + "'");
          return false;
        }
        constexpr std::string_view prefix = "user-plugin:";
        if (!std::string_view(id).starts_with(prefix)) {
          log_.warning("otter.plugin.remove: '" + id +
                       "' is not a user plugin id");
          return false;
        }
        const std::string_view name_view =
            std::string_view(id).substr(prefix.size());
        if (!valid_plugin_name(name_view)) {
          log_.warning("otter.plugin.remove: invalid plugin name '" +
                       std::string(name_view) + "'");
          return false;
        }
        const std::filesystem::path config_root = platform::config_dir();
        if (config_root.empty()) {
          log_.warning("otter.plugin.remove: config directory is unavailable");
          return false;
        }
        const std::filesystem::path plugins_root = config_root / "plugins";
        const std::filesystem::path dir_path =
            plugins_root / platform::path_from_utf8(name_view);
        const std::filesystem::path file_path =
            plugins_root /
            platform::path_from_utf8(std::string(name_view) + ".lua");
        std::error_code ec;
        bool removed = false;
        bool failed = false;
        const auto missing = [](const std::error_code &error) {
          return error == std::errc::no_such_file_or_directory ||
                 error == std::errc::not_a_directory;
        };
        if (std::filesystem::is_directory(dir_path, ec) && !ec) {
          std::error_code rm_ec;
          std::filesystem::remove_all(dir_path, rm_ec);
          if (rm_ec) {
            log_.warning("otter.plugin.remove: cannot remove '" +
                         platform::path_to_utf8(dir_path) + "': " +
                         rm_ec.message());
            failed = true;
          } else {
            removed = true;
          }
        } else if (ec && !missing(ec)) {
          log_.warning("otter.plugin.remove: cannot inspect '" +
                       platform::path_to_utf8(dir_path) + "': " +
                       ec.message());
          failed = true;
        }
        ec.clear();
        if (std::filesystem::is_regular_file(file_path, ec) && !ec) {
          std::error_code rm_ec;
          std::filesystem::remove(file_path, rm_ec);
          if (rm_ec) {
            log_.warning("otter.plugin.remove: cannot remove '" +
                         platform::path_to_utf8(file_path) + "': " +
                         rm_ec.message());
            failed = true;
          } else {
            removed = true;
          }
        } else if (ec && !missing(ec)) {
          log_.warning("otter.plugin.remove: cannot inspect '" +
                       platform::path_to_utf8(file_path) + "': " +
                       ec.message());
          failed = true;
        }
        if (!removed)
          return false;
        // A partial removal still changed the on-disk set: reload so the
        // running catalog cannot keep pointing at deleted files.
        engine.request_reload();
        return !failed;
      });
  record_api_entry(manifest, "plugin.remove", "id:string", "boolean");

  // otter._internal: the manifest reader and the doc-object getter the
  // tests (and batch B) resolve doc objects through.
  sol::table internal = otter["_internal"].get_or_create<sol::table>();
  internal.set_function("api_manifest", [manifest](sol::this_state ts) {
    sol::state_view lua(ts);
    sol::table out = lua.create_table();
    int index = 1;
    for (const ApiEntry &entry : *manifest) {
      sol::table row = lua.create_table();
      row["name"] = entry.name;
      row["params"] = entry.params;
      row["returns"] = entry.returns;
      out[index++] = row;
    }
    return out;
  });
  record_api_entry(manifest, "_internal.api_manifest", "", "table");
  internal.set_function("focused_doc",
                        [&engine](sol::this_state ts) -> sol::object {
                          document::Document *doc = engine.focused_doc();
                          if (doc == nullptr)
                            return sol::make_object(ts, sol::lua_nil);
                          return sol::make_object(ts, Doc_handle{&engine, doc});
                        });
  record_api_entry(manifest, "_internal.focused_doc", "", "doc");
  // The active plugin owner (phase 20): "" for host code, otherwise the
  // catalog id of the file/callback that is running. Introspection for
  // tests and bug reports; the permission check is the enforcement.
  internal.set_function("owner", [&engine]() {
    return std::string(engine.current_owner());
  });
  record_api_entry(manifest, "_internal.owner", "", "string");
  // WP6: the management surface's current-owner alias (the same value as
  // owner(); named for the plugin manager's diagnostics).
  internal.set_function("current_plugin", [&engine]() {
    return std::string(engine.current_owner());
  });
  record_api_entry(manifest, "_internal.current_plugin", "", "string");
}

} // namespace otter::script
