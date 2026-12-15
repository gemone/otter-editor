// The plugin catalog's sol-free value types (phase 20). The loader writes
// records, the manager and `otter.plugin.*` read rows; neither side needs a
// Lua state, so this header stays independent of sol.
#pragma once

#include "script/permissions.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace otter::script {

// Where a Lua unit came from. The root decides trust and whether the
// manager may toggle it.
enum class Plugin_root : std::uint8_t {
  builtin_asset,
  builtin_plugin,
  user_plugin,
  workspace_plugin,
  user_config,
};

std::string_view plugin_root_name(Plugin_root root);
// The owner-id prefix: "builtin", "builtin-plugin", "user-plugin",
// "workspace-plugin", "user-config".
std::string_view plugin_root_id_prefix(Plugin_root root);
// Builtin assets and builtin-root plugins ship with the build and are
// implicitly trusted; everything else is default-deny.
bool plugin_root_trusted(Plugin_root root);
// Only discovered plugins can be disabled; builtin assets and init.lua are
// not catalog toggles.
bool plugin_root_toggleable(Plugin_root root);
// Display and catalog sort order (builtin assets, builtin plugins, user,
// workspace, user config).
int plugin_root_order(Plugin_root root);

// "user-plugin:foo".
std::string plugin_record_id(Plugin_root root, std::string_view name);

struct Plugin_record {
  std::string id;       // owner id, e.g. "user-plugin:foo"
  std::string name;     // plugin name or asset stem ("modes/org")
  Plugin_root root = Plugin_root::user_plugin;
  std::string version;
  std::string description;
  std::string path;
  std::string workspace_root; // workspace plugins only
  Permission_set permissions;
  // "builtin" | "manifest" | "define" | "directive" | "none"
  std::string permissions_source;
  bool enabled = true;
  bool loaded = false;
  bool lazy = false;
  bool overridden = false;
  // Set when the workspace switches without a reload: the record still
  // describes another workspace's plugin until the next scan.
  bool stale = false;
  std::string error;
};

// The shape App and Lua consume. Everything is a value; no sol handles.
struct Plugin_row {
  std::string id;
  std::string name;
  std::string version;
  std::string description;
  std::string path;
  std::string root; // plugin_root_name()
  std::string workspace_root;
  std::string permissions_source;
  std::string error;
  std::vector<std::string> permissions;
  bool enabled = true;
  bool loaded = false;
  bool lazy = false;
  bool trusted = false;
  bool overridden = false;
  bool stale = false;
};

Plugin_row plugin_row_from(const Plugin_record &record, bool stale = false);

} // namespace otter::script
