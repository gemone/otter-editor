// The plugin manager's App wiring (phase 20, WP6): rows over
// Plugin_registry, the toggle/trust activation, and the reload path that
// keeps the manager open across a wholesale Lua rebuild.
#include "app/app.h"

#include "platform/config.h"
#include "platform/path.h"
#include "script/loader.h"
#include "script/plugin_admin.h"
#include "script/plugin_registry.h"
#include "script/script.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace otter::app {

namespace {

std::string_view root_section(const std::string &root) {
  if (root == "builtin-asset")
    return "Built-in assets";
  if (root == "builtin-plugin")
    return "Built-in plugins";
  if (root == "user")
    return "User plugins";
  if (root == "workspace")
    return "Workspace plugins";
  if (root == "config")
    return "User config";
  return root;
}

std::string canonical_workspace(std::string_view root) {
  if (root.empty())
    return {};
  return platform::path_to_utf8(
      platform::canon_or_same(platform::path_from_utf8(root)));
}

std::string trimmed(std::string_view text) {
  std::size_t begin = 0;
  while (begin < text.size() &&
         (text[begin] == ' ' || text[begin] == '\t'))
    ++begin;
  std::size_t end = text.size();
  while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t'))
    --end;
  return std::string(text.substr(begin, end - begin));
}

std::string row_detail(const otter::script::Plugin_row &row) {
  if (!row.error.empty())
    return row.error;
  std::string detail;
  if (!row.version.empty())
    detail += row.version + "  ";
  detail += row.enabled ? "enabled" : "disabled";
  if (row.loaded)
    detail += ", loaded";
  else if (row.lazy)
    detail += ", lazy";
  if (!row.permissions_source.empty() && row.permissions_source != "none")
    detail += "  [" + row.permissions_source + "]";
  if (row.overridden)
    detail += "  (overridden)";
  if (row.stale)
    detail += "  (stale workspace)";
  if (!row.permissions.empty()) {
    detail += "  ";
    for (std::size_t i = 0; i < row.permissions.size(); ++i) {
      if (i > 0)
        detail.push_back(',');
      detail += row.permissions[i];
    }
  }
  if (row.root == "workspace" && row.trusted)
    detail += " trusted";
  return detail;
}

} // namespace

void App::open_plugin_manager() {
  if (dashboard_active_)
    exit_dashboard_to_default();
  if (plugin_view_ == nullptr && !create_panel("plugins", "plugins")) {
    show_status_notice("plugin manager: cannot open the panel");
    return;
  }
  // A script may have created the singleton under another id via
  // otter.panel.create; drive the layout/focus by the view's real panel.
  std::string id = "plugins";
  if (const ui::Panel *panel =
          focus_manager_.find_by_kind(ui::Widget_kind::plugins))
    id = std::string(panel->id());
  set_panel_layout(ui::Layout_node::leaf(id, 1.0f));
  static_cast<void>(focus_manager_.set_focus(id));
  rebuild_plugin_rows();
}

void App::close_plugin_manager() {
  if (plugin_view_ == nullptr)
    return;
  reload_reopen_manager_ = false; // an explicit close wins over a pending reopen
  plugin_reselect_id_.clear();
  std::string id = "plugins";
  if (const ui::Panel *panel =
          focus_manager_.find_by_kind(ui::Widget_kind::plugins))
    id = std::string(panel->id());
  static_cast<void>(destroy_panel(id));
  set_panel_layout(make_default_panel_layout());
  static_cast<void>(focus_manager_.set_focus(primary_pane().id));
}

void App::rebuild_plugin_rows() {
  if (plugin_view_ == nullptr)
    return;
  std::vector<ui::Plugin_view::Row> rows;
  if (script_ == nullptr) {
    plugin_view_->set_rows(std::move(rows));
    return;
  }
  const std::vector<script::Plugin_row> catalog = script_->plugins().rows();

  // The workspace trust decision gets one synthetic row at the top. It
  // appears only when the loaded catalog proves the root holds candidates
  // and the registry says the root is not trusted.
  const std::string workspace =
      script_->loader() != nullptr ? script_->loader()->workspace_root()
                                   : std::string{};
  bool untrusted_workspace = false;
  for (const script::Plugin_row &row : catalog)
    if (row.root == "workspace" &&
        row.error.find("not trusted") != std::string::npos)
      untrusted_workspace = true;
  if (untrusted_workspace && !workspace.empty() &&
      !script_->plugins().workspace_trusted(workspace)) {
    ui::Plugin_view::Row trust;
    trust.label = "Workspace plugins are not trusted";
    trust.detail = "press Enter to trust " + workspace;
    trust.action = 1;
    rows.push_back(std::move(trust));
  }

  std::string section;
  for (const script::Plugin_row &row : catalog) {
    const std::string_view current = root_section(row.root);
    if (current != section) {
      section = std::string(current);
      ui::Plugin_view::Row header;
      header.label = section;
      rows.push_back(std::move(header));
    }
    ui::Plugin_view::Row item;
    item.label = row.name;
    item.id = row.id;
    item.detail = row_detail(row);
    item.action = 0;
    item.enabled = row.enabled;
    item.loaded = row.loaded;
    item.stale = row.stale;
    item.error = row.error;
    rows.push_back(std::move(item));
  }

  plugin_view_->set_rows(std::move(rows));
  plugin_view_->set_title("Plugins",
                          "enter toggle, i install, d remove, r reload, "
                          "j/k move, q close");
}

void App::plugin_activate_row(const ui::Plugin_view::Row &row) {
  if (script_ == nullptr)
    return;
  if (row.action == 1) {
    const std::string workspace = script_->loader() != nullptr
                                      ? script_->loader()->workspace_root()
                                      : std::string{};
    if (workspace.empty())
      return;
    if (!script_->plugins().trust_workspace(workspace)) {
      show_status_notice("plugin manager: could not record the trust decision");
      return;
    }
    show_status_notice("workspace plugins trusted; reloading");
    reload_plugins();
    return;
  }
  if (row.id.empty())
    return;
  if (!script_->plugins().set_enabled(row.id, !row.enabled))
    return; // builtin units and init.lua are not toggles
  show_status_notice("plugin '" + row.label + "' " +
                     (row.enabled ? "disabled" : "enabled"));
  rebuild_plugin_rows();
}

std::string App::plugin_selected_id() const {
  if (plugin_view_ == nullptr)
    return {};
  const ui::Plugin_view::Row *row = plugin_view_->selected_row();
  return row != nullptr ? row->id : std::string{};
}

void App::plugin_install_prompt() {
  if (script_ == nullptr)
    return;
  open_text_prompt("Install plugin from directory or .lua file", "",
                   [this](const std::string &source) {
                     plugin_install_path(source, /*overwrite=*/false);
                   });
}

void App::plugin_install_path(const std::string &source, bool overwrite) {
  if (script_ == nullptr)
    return;
  const std::string path = trimmed(source);
  if (path.empty()) {
    show_status_notice("plugin install: a local path is required");
    return;
  }
  const script::Install_result result =
      script::install_plugin(path, overwrite, platform::config_dir());
  if (result.ok) {
    if (!result.warning.empty())
      log_.warning("otter.plugin.install: " + result.warning);
    // Re-select the freshly installed row when the deferred reload reopens
    // the manager; the reload sweeps the panel and resets its selection.
    plugin_reselect_id_ = "user-plugin:" + result.name;
    show_status_notice("plugin '" + result.name +
                       "' installed; reloading" +
                       (result.warning.empty() ? "" : " (cleanup warning)"));
    reload_plugins();
    return;
  }
  // An existing destination is an answer, not a failure: offer the replace
  // confirmation instead of making the user retype the path.
  if (result.exists && !overwrite) {
    open_modal_popup(
        "Plugin already installed",
        "Plugin '" + result.name +
            "' is already installed. Replace the installed copy?",
        /*default_yes=*/false,
        [this, path] { plugin_install_path(path, /*overwrite=*/true); }, {},
        Severity::warn);
    return;
  }
  show_status_notice("plugin install: " + result.error);
}

void App::plugin_remove_selected() {
  if (script_ == nullptr)
    return;
  if (plugin_view_ == nullptr) {
    show_status_notice("plugin manager is not open");
    return;
  }
  const ui::Plugin_view::Row *row = plugin_view_->selected_row();
  if (row == nullptr)
    return;
  if (row->id.empty() || !row->id.starts_with("user-plugin:")) {
    show_status_notice(
        "plugin manager: only installed user plugins can be removed");
    return;
  }
  const std::string id = row->id;
  const std::string label = row->label;
  open_modal_popup(
      "Remove plugin",
      "Remove plugin '" + label +
          "'? The installed copy under the user plugin directory will be "
          "deleted.",
      /*default_yes=*/false,
      [this, id, label] {
        const script::Remove_result result =
            script::remove_plugin(id, platform::config_dir());
        if (result.failed) {
          const std::string what =
              result.changed ? "partially removed" : "could not remove";
          show_status_notice("plugin '" + label + "' " + what + ": " +
                             (result.error.empty() ? "failed" : result.error));
          if (result.changed)
            reload_plugins();
          return;
        }
        if (!result.removed) {
          show_status_notice("plugin remove: " +
                             (result.error.empty() ? "failed" : result.error));
          return;
        }
        show_status_notice("plugin '" + label + "' removed; reloading");
        reload_plugins();
      },
      {}, Severity::warn);
}

void App::reload_plugins() {
  if (script_ == nullptr)
    return;
  // Never reload synchronously: otter.command.execute can reach this from
  // inside a Lua frame (a plugin calling the plugin_reload command), and
  // closing the active lua_State under that frame is a use-after-free.
  // The tick consumes the request; finish_deferred_reload() reopens the
  // panel/dashboard the reload swept away.
  reload_reopen_manager_ = reload_reopen_manager_ || plugin_view_ != nullptr;
  reload_reopen_dashboard_ =
      reload_reopen_dashboard_ || dashboard_active_;
  // Keep the highlighted row across the rebuild (an explicit reselect from
  // the install flow wins).
  if (plugin_view_ != nullptr && plugin_reselect_id_.empty()) {
    if (const ui::Plugin_view::Row *row = plugin_view_->selected_row();
        row != nullptr && !row->id.empty())
      plugin_reselect_id_ = row->id;
  }
  script_->request_reload();
}

void App::finish_deferred_reload() {
  if (script_ == nullptr || script_->reload_pending())
    return;
  if (!reload_reopen_manager_ && !reload_reopen_dashboard_) {
    plugin_reselect_id_.clear();
    return;
  }
  const bool manager = reload_reopen_manager_;
  const bool dashboard = reload_reopen_dashboard_;
  reload_reopen_manager_ = false;
  reload_reopen_dashboard_ = false;
  const std::string reselect = std::move(plugin_reselect_id_);
  plugin_reselect_id_.clear();
  if (manager) {
    open_plugin_manager();
    if (!reselect.empty() && plugin_view_ != nullptr)
      static_cast<void>(plugin_view_->select_id(reselect));
  } else if (dashboard)
    enter_dashboard(false);
}

void App::maybe_prompt_workspace_trust() {
  if (script_ == nullptr || script_->loader() == nullptr)
    return;
  const std::optional<std::string> off =
      platform::env_var("OTTER_NO_WORKSPACE_PLUGINS");
  if (off && !off->empty())
    return;
  const std::string root = script_->loader()->workspace_root();
  const std::string canonical = canonical_workspace(root);
  if (canonical.empty())
    return;
  if (script_->plugins().workspace_trusted(root))
    return;
  if (!script_->loader()->workspace_has_candidates())
    return;
  // One card per canonical root per session: "Not now" is an answer too.
  if (!prompted_trust_roots_.insert(canonical).second)
    return;
  Popup_action trust("Trust and load", [this, root] {
    if (!trust_workspace_plugins(root))
      show_status_notice(
          "plugin manager: could not record the trust decision");
  });
  trust.key = "t";
  Popup_action later("Not now", [] {});
  later.key = "n";
  open_action_popup(
      "Workspace plugins",
      root +
          " contains Lua plugins that are not trusted. Trusting them lets "
          "that code run with the capabilities it declares.",
      {std::move(trust), std::move(later)}, Severity::warn);
}

bool App::trust_workspace_plugins(const std::string &root) {
  if (script_ == nullptr || script_->loader() == nullptr)
    return false;
  if (!script_->plugins().trust_workspace(root))
    return false;
  const std::string canonical = canonical_workspace(root);
  if (canonical != canonical_workspace(script_->loader()->workspace_root()))
    return true; // another root: the active session is unaffected
  // The trust file is written; request the host-driven reload. The request
  // is consumed by the next tick, so the popup callback never closes the
  // Lua state under a live call frame.
  reload_plugins();
  show_status_notice("workspace plugins trusted");
  return true;
}

void App::notify_workspace_changed() {
  if (script_ == nullptr || script_->loader() == nullptr)
    return;
  if (script_->loader()->workspace_root().empty())
    return;
  // No automatic toast here: callers (the git worktree switch, the menu
  // rebind, the browser) already drive the status lane, and a queued
  // notification would shadow their message. The trust card is the one
  // surface this hook owns.
  maybe_prompt_workspace_trust();
}

} // namespace otter::app
