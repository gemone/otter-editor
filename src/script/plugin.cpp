#include "script/plugin.h"

namespace otter::script {

std::string_view plugin_root_name(Plugin_root root) {
  switch (root) {
  case Plugin_root::builtin_asset:
    return "builtin-asset";
  case Plugin_root::builtin_plugin:
    return "builtin-plugin";
  case Plugin_root::user_plugin:
    return "user";
  case Plugin_root::workspace_plugin:
    return "workspace";
  case Plugin_root::user_config:
    return "config";
  }
  return "";
}

std::string_view plugin_root_id_prefix(Plugin_root root) {
  switch (root) {
  case Plugin_root::builtin_asset:
    return "builtin";
  case Plugin_root::builtin_plugin:
    return "builtin-plugin";
  case Plugin_root::user_plugin:
    return "user-plugin";
  case Plugin_root::workspace_plugin:
    return "workspace-plugin";
  case Plugin_root::user_config:
    return "user-config";
  }
  return "";
}

bool plugin_root_trusted(Plugin_root root) {
  return root == Plugin_root::builtin_asset ||
         root == Plugin_root::builtin_plugin;
}

bool plugin_root_toggleable(Plugin_root root) {
  return root == Plugin_root::user_plugin ||
         root == Plugin_root::workspace_plugin;
}

int plugin_root_order(Plugin_root root) {
  switch (root) {
  case Plugin_root::builtin_asset:
    return 0;
  case Plugin_root::builtin_plugin:
    return 1;
  case Plugin_root::user_plugin:
    return 2;
  case Plugin_root::workspace_plugin:
    return 3;
  case Plugin_root::user_config:
    return 4;
  }
  return 5;
}

std::string plugin_record_id(Plugin_root root, std::string_view name) {
  std::string out(plugin_root_id_prefix(root));
  out.push_back(':');
  out.append(name);
  return out;
}

Plugin_row plugin_row_from(const Plugin_record &record, bool stale) {
  Plugin_row row;
  row.id = record.id;
  row.name = record.name;
  row.version = record.version;
  row.description = record.description;
  row.path = record.path;
  row.root = std::string(plugin_root_name(record.root));
  row.workspace_root = record.workspace_root;
  row.permissions_source = record.permissions_source;
  row.error = record.error;
  row.permissions = record.permissions.names();
  row.enabled = record.enabled;
  row.loaded = record.loaded;
  row.lazy = record.lazy;
  row.trusted = plugin_root_trusted(record.root);
  row.overridden = record.overridden;
  row.stale = stale || record.stale;
  return row;
}

} // namespace otter::script
