// The in-memory plugin catalog (phase 20). The loader upserts one record per
// Lua unit it discovers or loads; App and `otter.plugin.*` read rows; the
// permission check asks `permits(owner, permission)`.
//
// Persistence (plugins.json and workspace trust) lives under the config
// directory; the registry owns no Lua state and reads the files only when a
// state directory was configured (the loader sets it from config_dir()).
#pragma once

#include "script/plugin.h"

#include "log/log.h"

#include <cstddef>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace otter::script {

class Plugin_registry {
  static const otter::log::Logger log_;

public:
  void clear();

  // Insert or replace a record. `enabled` is derived from the disabled set,
  // so a re-scan cannot accidentally re-enable a disabled plugin.
  void upsert(Plugin_record record);

  [[nodiscard]] const Plugin_record *find(std::string_view id) const;
  [[nodiscard]] Plugin_record *find(std::string_view id);

  // Sorted by root order, then name, then id.
  [[nodiscard]] std::vector<Plugin_row> rows() const;

  // True for the host (empty owner), builtin owners, and any declared
  // permission (implications applied). Unknown owners are denied.
  [[nodiscard]] bool permits(std::string_view owner,
                             Permission permission) const;

  // Only user/workspace plugins are toggleable. Returns false for an
  // unknown or non-toggleable id; a successful call updates the in-memory
  // state and persists plugins.json when a state dir is configured.
  bool set_enabled(std::string_view id, bool enabled);
  [[nodiscard]] bool is_disabled(std::string_view id) const {
    return disabled_.contains(id);
  }

  void mark_loaded(std::string_view id, bool lazy);
  void mark_error(std::string_view id, std::string error);

  // -- persistence (WP5) -------------------------------------------------
  // The config directory holding plugins.json and workspaces/<hash>.trust.
  // Empty disables persistence (the in-memory catalog still works).
  void set_state_dir(std::string dir);
  [[nodiscard]] const std::string &state_dir() const { return state_dir_; }

  // Reload plugins.json into the disabled set. Missing/corrupt files leave
  // an empty set (corruption logs at debug); OTTER_NO_PLUGIN_STATE leaves
  // the in-memory set untouched. Returns true when a file was parsed.
  bool load_state();
  // Write plugins.json atomically. False when persistence is off or the
  // write failed.
  bool save_state() const;

  // Workspace trust (WP5): an untrusted workspace's .otter/plugins is never
  // probed. OTTER_TRUST_WORKSPACE (session-only, no file) may force trust;
  // trust_workspace() records it in the per-root trust file.
  [[nodiscard]] bool workspace_trusted(std::string_view workspace_root) const;
  bool trust_workspace(std::string_view workspace_root);

  // A workspace switch without a reload: mark records from other roots
  // stale so the manager can say so.
  void mark_workspace_stale(std::string_view current_root);

  [[nodiscard]] std::size_t size() const { return records_.size(); }

private:
  [[nodiscard]] bool state_enabled() const;
  [[nodiscard]] std::string state_path() const;
  [[nodiscard]] std::string
  trust_path(std::string_view canonical_root) const;

  std::map<std::string, Plugin_record, std::less<>> records_;
  std::set<std::string, std::less<>> disabled_;
  // Canonical workspace roots trusted during this process (session-only
  // trust under OTTER_NO_PLUGIN_STATE, and a cache for trust files).
  std::set<std::string, std::less<>> trusted_workspaces_;
  std::string state_dir_;
};

} // namespace otter::script
