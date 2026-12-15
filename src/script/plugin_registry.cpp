#include "script/plugin_registry.h"

#include "file/file.h"
#include "history/paths.h"
#include "platform/config.h"
#include "platform/path.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <optional>
#include <utility>

namespace otter::script {

const otter::log::Logger Plugin_registry::log_ = {};

namespace {

// Env switches read like the loader's: a non-empty value counts as set.
bool env_flag(const char *name) {
  const std::optional<std::string> value = platform::env_var(name);
  return value && !value->empty();
}

std::string canonical_root(std::string_view root) {
  if (root.empty())
    return {};
  return platform::path_to_utf8(
      platform::canon_or_same(platform::path_from_utf8(root)));
}

} // namespace

void Plugin_registry::clear() {
  // Records are discovery output; the disabled set is USER state and must
  // survive a re-scan/reload (the next upsert re-derives `enabled`).
  records_.clear();
}

void Plugin_registry::upsert(Plugin_record record) {
  // Builtin assets/plugins and init.lua are not toggles: a hand-edited
  // plugins.json entry naming them must not flip their row or skip them.
  record.enabled = !(plugin_root_toggleable(record.root) &&
                     disabled_.contains(record.id));
  records_.insert_or_assign(record.id, std::move(record));
}

const Plugin_record *Plugin_registry::find(std::string_view id) const {
  const auto it = records_.find(id);
  return it == records_.end() ? nullptr : &it->second;
}

Plugin_record *Plugin_registry::find(std::string_view id) {
  const auto it = records_.find(id);
  return it == records_.end() ? nullptr : &it->second;
}

std::vector<Plugin_row> Plugin_registry::rows() const {
  std::vector<const Plugin_record *> ordered;
  ordered.reserve(records_.size());
  for (const auto &[id, record] : records_) {
    (void)id;
    ordered.push_back(&record);
  }
  std::sort(ordered.begin(), ordered.end(),
            [](const Plugin_record *a, const Plugin_record *b) {
              const int ra = plugin_root_order(a->root);
              const int rb = plugin_root_order(b->root);
              if (ra != rb)
                return ra < rb;
              if (a->name != b->name)
                return a->name < b->name;
              return a->id < b->id;
            });
  std::vector<Plugin_row> out;
  out.reserve(ordered.size());
  for (const Plugin_record *record : ordered) {
    Plugin_row row = plugin_row_from(*record);
    // A workspace plugin row carries its root's live trust state; the
    // implicit-trust flag alone would read false even for a trusted root.
    if (record->root == Plugin_root::workspace_plugin &&
        workspace_trusted(record->workspace_root))
      row.trusted = true;
    out.push_back(std::move(row));
  }
  return out;
}

bool Plugin_registry::permits(std::string_view owner,
                              Permission permission) const {
  if (owner.empty())
    return true; // host / C++ / test-driven Lua
  if (owner.starts_with("builtin:") ||
      owner.starts_with("builtin-plugin:"))
    return true; // shipped code carries implicit trust
  const Plugin_record *record = find(owner);
  if (record == nullptr)
    return false; // an unknown owner never gets a capability
  if (plugin_root_trusted(record->root))
    return true;
  return record->permissions.has(permission);
}

bool Plugin_registry::set_enabled(std::string_view id, bool enabled) {
  const auto it = records_.find(id);
  if (it == records_.end() || !plugin_root_toggleable(it->second.root))
    return false;
  it->second.enabled = enabled;
  if (enabled)
    disabled_.erase(std::string(id));
  else
    disabled_.insert(std::string(id));
  if (!save_state() && state_enabled())
    log_.warning("plugin state: could not write plugins.json");
  return true;
}

void Plugin_registry::set_state_dir(std::string dir) {
  state_dir_ = std::move(dir);
}

bool Plugin_registry::state_enabled() const {
  return !state_dir_.empty() && !env_flag("OTTER_NO_PLUGIN_STATE");
}

std::string Plugin_registry::state_path() const {
  if (state_dir_.empty())
    return {};
  return platform::path_to_utf8(platform::path_from_utf8(state_dir_) /
                                "plugins.json");
}

std::string Plugin_registry::trust_path(std::string_view canonical_root) const {
  if (state_dir_.empty() || canonical_root.empty())
    return {};
  return history::hashed_key_path(platform::path_from_utf8(state_dir_),
                                  "workspaces", canonical_root, ".trust.json");
}

bool Plugin_registry::load_state() {
  if (!state_enabled())
    return false;
  // The file is the source of truth on every scan; unknown ids are kept
  // verbatim so a plugin removed and reinstalled stays disabled.
  disabled_.clear();
  const std::string path = state_path();
  if (path.empty())
    return false;
  const auto bytes = file::read_all(path);
  if (!bytes) {
    log_.debug("plugin state: no plugins.json at {}", path);
    return false;
  }
  try {
    const nlohmann::json root = nlohmann::json::parse(*bytes);
    if (!root.is_object() || root.value("version", 0) != 1)
      return false;
    const auto disabled = root.find("disabled");
    if (disabled == root.end())
      return true;
    if (!disabled->is_array())
      return false;
    for (const nlohmann::json &item : *disabled)
      if (item.is_string())
        disabled_.insert(item.get<std::string>());
    return true;
  } catch (const std::exception &e) {
    log_.debug("plugin state: ignoring unreadable plugins.json: {}",
               e.what());
    return false;
  }
}

bool Plugin_registry::save_state() const {
  if (!state_enabled())
    return false;
  const std::string path = state_path();
  if (path.empty())
    return false;
  nlohmann::json root;
  root["version"] = 1;
  nlohmann::json disabled = nlohmann::json::array();
  for (const std::string &id : disabled_)
    disabled.push_back(id);
  root["disabled"] = std::move(disabled);
  const auto written = file::write_state_file(path, root.dump(2));
  return static_cast<bool>(written);
}

bool Plugin_registry::workspace_trusted(
    std::string_view workspace_root) const {
  const std::string canonical = canonical_root(workspace_root);
  if (canonical.empty())
    return false;
  if (trusted_workspaces_.contains(canonical))
    return true;
  // Session-only trust: OTTER_TRUST_WORKSPACE=1 trusts whatever workspace
  // is active; a path value trusts exactly that root. Never written.
  if (const std::optional<std::string> forced =
          platform::env_var("OTTER_TRUST_WORKSPACE");
      forced && !forced->empty()) {
    if (*forced == "1" || canonical_root(*forced) == canonical)
      return true;
  }
  if (!state_enabled())
    return false;
  const std::string path = trust_path(canonical);
  if (path.empty())
    return false;
  const auto bytes = file::read_all(path);
  if (!bytes)
    return false;
  try {
    const nlohmann::json root = nlohmann::json::parse(*bytes);
    if (!root.is_object() || root.value("version", 0) != 1)
      return false;
    const std::string stored = root.value("workspace_root", std::string{});
    if (stored.empty())
      return false;
    return canonical_root(stored) == canonical;
  } catch (const std::exception &e) {
    log_.debug("plugin state: ignoring unreadable trust file: {}", e.what());
    return false;
  }
}

bool Plugin_registry::trust_workspace(std::string_view workspace_root) {
  const std::string canonical = canonical_root(workspace_root);
  if (canonical.empty())
    return false;
  if (!state_enabled()) {
    trusted_workspaces_.insert(canonical); // in-memory trust only
    return true;
  }
  const std::string path = trust_path(canonical);
  if (path.empty())
    return false;
  nlohmann::json root;
  root["version"] = 1;
  root["workspace_root"] = canonical;
  root["trusted_at_unix"] = static_cast<std::int64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
  const bool written =
      static_cast<bool>(file::write_state_file(path, root.dump(2)));
  // Only a recorded decision counts: a failed write must not leave a
  // session-wide trust the user (and the manager) believe was refused.
  if (written)
    trusted_workspaces_.insert(canonical);
  return written;
}

void Plugin_registry::mark_workspace_stale(std::string_view current_root) {
  const std::string current = canonical_root(current_root);
  for (auto &[id, record] : records_) {
    (void)id;
    if (record.root != Plugin_root::workspace_plugin)
      continue;
    record.stale = canonical_root(record.workspace_root) != current;
  }
}

void Plugin_registry::mark_loaded(std::string_view id, bool lazy) {
  const auto it = records_.find(id);
  if (it == records_.end())
    return;
  it->second.loaded = true;
  it->second.lazy = lazy;
  it->second.error.clear();
}

void Plugin_registry::mark_error(std::string_view id, std::string error) {
  const auto it = records_.find(id);
  if (it == records_.end())
    return;
  it->second.loaded = false;
  it->second.error = std::move(error);
}

} // namespace otter::script
