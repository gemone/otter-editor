#include "script/workspace_bindings.h"

#include "app/app.h"
#include "file/fuzzy.h"
#include "file/operations.h"
#include "script/binding_support.h"
#include "platform/path.h"
#include "script/script.h"
#include "ui/file_tree_view.h"
#include "ui/output_view.h"

#include <sol/sol.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace otter::script {

namespace {

// The panel every otter.filetree entry point drives; null + one warning when
// the session has no view layer.
ui::File_tree_view *file_tree_panel_for(app::App *app, std::string_view where) {
  if (app == nullptr) {
    log_.warning("{}: no editor session", where);
    return nullptr;
  }
  ui::File_tree_view *panel = app->file_tree_panel();
  if (panel == nullptr)
    log_.warning("{}: no file tree panel", where);
  return panel;
}

// Shared preamble of every path-driven panel entry point: resolve the panel,
// then the path against the tree root. One helper keeps the lookup order and
// its messages from drifting across reveal/open/expand/collapse.
std::optional<std::pair<ui::File_tree_view *, std::filesystem::path>>
resolve_panel_path(app::App *app, std::string_view where,
                   sol::object path_obj) {
  ui::File_tree_view *panel = file_tree_panel_for(app, where);
  if (panel == nullptr)
    return std::nullopt;
  const auto path = resolve_path(app, where, path_obj);
  if (!path)
    return std::nullopt;
  return std::make_pair(panel, *path);
}

// The log view every otter.output entry point drives; null + one warning when
// the session has no view layer. output_panel() returns a reference, so only
// the missing session can fail the lookup.
ui::Output_view *output_panel_for(app::App *app, std::string_view where) {
  if (app == nullptr) {
    log_.warning("{}: no editor session", where);
    return nullptr;
  }
  return &app->output_panel();
}

// Does the published fuzzy index belong to the current tree root? set_root
// does not rebuild, so a stale index's relative paths would point into the
// wrong tree. One predicate keeps search (empty) and ready (false) agreeing
// when the readiness rule changes.
bool index_matches_root(app::App &app) {
  const auto root = app.file_tree().root();
  file::Fuzzy_finder &finder = app.fuzzy_finder();
  return !root.empty() && finder.root() == root && finder.has_index();
}

// Parse one set_icons VALUE: a glyph string or {glyph = string, style =
// string?}. Malformed rows reject the whole table (the caller validates every
// row before the panel applies any).
bool read_icon_value(std::string_view key, sol::object value,
                     ui::File_tree_view::Icon_override &out,
                     std::string &error) {
  out.key = std::string(key);
  if (value.get_type() == sol::type::string) {
    out.icon.glyph = value.as<std::string>();
    out.style_given = false;
  } else if (value.get_type() == sol::type::table) {
    const sol::table spec = value.as<sol::table>();
    const sol::object glyph = spec["glyph"];
    if (!glyph.valid() || glyph.get_type() != sol::type::string) {
      error = "icon '" + out.key + "' needs a glyph string";
      return false;
    }
    out.icon.glyph = glyph.as<std::string>();
    const sol::object style = spec["style"];
    if (style.valid()) {
      if (style.get_type() != sol::type::string) {
        error = "icon '" + out.key + "' style must be a string";
        return false;
      }
      out.icon.style = style.as<std::string>();
      out.style_given = true;
    }
  } else {
    error = "icon '" + out.key + "' must be a glyph string or table";
    return false;
  }
  if (out.icon.glyph.empty()) {
    error = "icon '" + out.key + "' needs a non-empty glyph";
    return false;
  }
  return true;
}

} // namespace

Workspace_bindings::Workspace_bindings(ScriptEngine &engine,
                                       std::vector<ApiEntry> *manifest)
    : engine_(engine), manifest_(manifest) {}

void Workspace_bindings::bind_all(sol::state &lua) {
  // Closures capture the engine/App by pointer — never `this`.
  ScriptEngine &engine = engine_;
  std::vector<ApiEntry> *manifest = manifest_;
  app::App *app = engine.app();

  sol::table otter = lua["otter"].get_or_create<sol::table>();

  // -- otter.workspace ---------------------------------------------------
  // The explicit "current directory" every file operation starts from.
  // set_root validates and re-roots the file tree view; it is the same body
  // the C-x C-p chooser commits through, so both paths agree.
  sol::table workspace = otter["workspace"].get_or_create<sol::table>();

  workspace.set_function("root", [app]() -> std::string {
    return guarded("otter.workspace.root", std::string{}, [&]() -> std::string {
      if (app == nullptr)
        return {};
      return path_to_utf8(app->workspace_root()).value_or("");
    });
  });
  record_api_entry(manifest, "workspace.root", "", "string");

  workspace.set_function("set_root", [app, &engine](sol::object path_obj) {
    return guarded("otter.workspace.set_root", false, [&]() {
      engine.require_permission(Permission::workspace_control,
                                "otter.workspace.set_root");
      // Resolve relative paths against the process cwd (the same coordinates
      // a launcher/shell uses), not the current workspace.
      const auto path =
          resolve_path(app, "otter.workspace.set_root", path_obj, true);
      if (!path)
        return false;
      if (!app->set_workspace(*path))
        return warn_false("otter.workspace.set_root",
                          "not a readable directory");
      return true;
    });
  });
  record_api_entry(manifest, "workspace.set_root", "dir:string", "boolean");

  workspace.set_function("switch", [app, &engine]() {
    return guarded("otter.workspace.switch", false, [&]() {
      engine.require_permission(Permission::workspace_control,
                                "otter.workspace.switch");
      if (app == nullptr)
        return warn_false("otter.workspace.switch", "no editor session");
      app->workspace_switch();
      return true;
    });
  });
  record_api_entry(manifest, "workspace.switch", "", "boolean");

  // -- otter.filetree ---------------------------------------------------
  sol::table filetree = otter["filetree"].get_or_create<sol::table>();

  filetree.set_function("set_root", [app, &engine](sol::object path_obj) {
    return guarded("otter.filetree.set_root", false, [&]() {
      engine.require_permission(Permission::workspace_control,
                                "otter.filetree.set_root");
      // Validate before touching the live tree: App::set_file_tree_root
      // replaces the root with an empty tree on a bad path, which would
      // destroy the current root for a call that reports failure.
      const auto path =
          resolve_path(app, "otter.filetree.set_root", path_obj, true);
      if (!path)
        return false;
      std::error_code ec;
      if (!std::filesystem::is_directory(*path, ec) || ec)
        return warn_false("otter.filetree.set_root",
                          "not a readable directory");
      app->set_file_tree_root(*path);
      // set_root reads the top level immediately; the refresh keeps the
      // expanded/selection state coherent with the new root.
      app->file_tree().refresh();
      return true;
    });
  });
  record_api_entry(manifest, "filetree.set_root", "path:string", "boolean");

  filetree.set_function("refresh", [app, &engine]() {
    return guarded("otter.filetree.refresh", false, [&]() {
      engine.require_permission(Permission::ui_control,
                                "otter.filetree.refresh");
      if (app == nullptr)
        return warn_false("otter.filetree.refresh", "no editor session");
      app->file_tree().refresh();
      return true;
    });
  });
  record_api_entry(manifest, "filetree.refresh", "", "boolean");

  filetree.set_function("selected", [app]() -> std::string {
    return guarded(
        "otter.filetree.selected", std::string{}, [&]() -> std::string {
          if (app == nullptr)
            return {};
          return path_to_utf8(app->file_tree().selected()).value_or("");
        });
  });
  record_api_entry(manifest, "filetree.selected", "", "string");

  filetree.set_function("reveal", [app, &engine](sol::object path_obj) {
    return guarded("otter.filetree.reveal", false, [&]() {
      engine.require_permission(Permission::ui_control,
                                "otter.filetree.reveal");
      const auto resolved =
          resolve_panel_path(app, "otter.filetree.reveal", path_obj);
      if (!resolved)
        return false;
      return resolved->first->reveal(resolved->second);
    });
  });
  record_api_entry(manifest, "filetree.reveal", "path:string", "boolean");

  filetree.set_function("open", [app, &engine](sol::object path_obj) {
    return guarded("otter.filetree.open", false, [&]() {
      engine.require_permission(Permission::editor_control,
                                "otter.filetree.open");
      const auto resolved =
          resolve_panel_path(app, "otter.filetree.open", path_obj);
      if (!resolved)
        return false;
      // A directory toggles inside the panel; a file goes through the
      // session's unsaved/IO guard (open_path focuses the editor on success).
      std::error_code ec;
      if (std::filesystem::is_directory(resolved->second, ec) && !ec)
        return resolved->first->toggle_path(resolved->second);
      return app->open_path(resolved->second);
    });
  });
  record_api_entry(manifest, "filetree.open", "path:string", "boolean");

  filetree.set_function("expand", [app, &engine](sol::object path_obj) {
    return guarded("otter.filetree.expand", false, [&]() {
      engine.require_permission(Permission::ui_control,
                                "otter.filetree.expand");
      const auto resolved =
          resolve_panel_path(app, "otter.filetree.expand", path_obj);
      if (!resolved)
        return false;
      return resolved->first->expand_path(resolved->second);
    });
  });
  record_api_entry(manifest, "filetree.expand", "path:string", "boolean");

  filetree.set_function("collapse", [app, &engine](sol::object path_obj) {
    return guarded("otter.filetree.collapse", false, [&]() {
      engine.require_permission(Permission::ui_control,
                                "otter.filetree.collapse");
      const auto resolved =
          resolve_panel_path(app, "otter.filetree.collapse", path_obj);
      if (!resolved)
        return false;
      return resolved->first->collapse_path(resolved->second);
    });
  });
  record_api_entry(manifest, "filetree.collapse", "path:string", "boolean");

  filetree.set_function("set_icons", [app, &engine](sol::object table_obj) {
    return guarded("otter.filetree.set_icons", false, [&]() {
      engine.require_permission(Permission::ui_control,
                                "otter.filetree.set_icons");
      ui::File_tree_view *panel =
          file_tree_panel_for(app, "otter.filetree.set_icons");
      if (panel == nullptr)
        return false;
      if (table_obj.get_type() != sol::type::table)
        return warn_false("otter.filetree.set_icons",
                          "set_icons needs a table");
      // Validate EVERY row first; the panel then applies the whole batch
      // atomically, so one bad row leaves the previous map intact.
      std::vector<ui::File_tree_view::Icon_override> rows;
      std::string error;
      for (const auto &entry : table_obj.as<sol::table>()) {
        const sol::object key = entry.first;
        if (key.get_type() != sol::type::string) {
          return warn_false("otter.filetree.set_icons",
                            "icon keys must be strings");
        }
        ui::File_tree_view::Icon_override row;
        if (!read_icon_value(key.as<std::string>(), entry.second, row, error))
          return warn_false("otter.filetree.set_icons", error);
        rows.push_back(std::move(row));
      }
      if (!panel->set_icons(rows, &error))
        return warn_false("otter.filetree.set_icons", error);
      return true;
    });
  });
  record_api_entry(
      manifest, "filetree.set_icons",
      "icons:table<string, string|{glyph: string, style: string?}>", "boolean");

  // Registers one context-menu action: name -> fn(info), with the optional
  // opts.for narrowing the rows it serves ("any"/"file"/"dir" or an
  // extension token ".lua"/"lua"). Validation is whole-call-first (the
  // message.post actions precedent): a rejected call leaves the registry
  // untouched; a duplicate name replaces its row in place.
  filetree.set_function("action", [&engine](sol::object name_obj,
                                            sol::object fn_obj,
                                            sol::optional<sol::table> opts) {
    return guarded("otter.filetree.action", false, [&]() {
      const auto name = read_string("otter.filetree.action", name_obj);
      if (!name || name->empty())
        return warn_false("otter.filetree.action",
                          "action name must be a non-empty string");
      if (fn_obj.get_type() != sol::type::function)
        return warn_false("otter.filetree.action",
                          "action '" + *name + "' needs a function");
      sol::protected_function fn = fn_obj;
      std::string for_kind = "any";
      std::string ext;
      if (opts) {
        const sol::object for_value = opts->get<sol::object>("for");
        if (for_value.valid() && for_value.get_type() != sol::type::lua_nil) {
          const auto token = read_string("otter.filetree.action", for_value);
          if (!token || token->empty())
            return warn_false("otter.filetree.action",
                              "action '" + *name +
                                  "' for must be a non-empty string");
          if (token == "any" || token == "file" || token == "dir") {
            for_kind = *token;
          } else {
            // A case-variant of a reserved kind word ("Dir", "FILE") is
            // almost certainly a typo, not an extension token: refuse it.
            // Kind words are case-sensitive by design and the ext tier is
            // for real extension tokens — the D4 deviation's cheap
            // validation.
            std::string folded = *token;
            std::transform(folded.begin(), folded.end(), folded.begin(),
                           [](unsigned char c) { return std::tolower(c); });
            if (folded == "any" || folded == "file" || folded == "dir") {
              return warn_false(
                  "otter.filetree.action",
                  "action '" + *name +
                      "' for kind words are case-sensitive: use any/file/dir");
            }
            // Extension token: ".lua" or "lua" both land in the
            // extension tier (the set_icons classification, minus the
            // icon map). A separator makes the match target ambiguous —
            // the set_icons key contract; the dot is optional.
            std::string normalized = *token;
            if (!normalized.empty() && normalized.front() == '.')
              normalized.erase(normalized.begin());
            if (normalized.empty() ||
                normalized.find('/') != std::string::npos ||
                normalized.find('\\') != std::string::npos)
              return warn_false("otter.filetree.action",
                                "action '" + *name +
                                    "' for must be any/file/dir or an "
                                    "extension token");
            for_kind = "file";
            ext = normalized;
          }
        }
      }
      engine.menus().add(*name, for_kind, std::move(ext), std::move(fn),
                         std::string(engine.current_owner()));
      return true;
    });
  });
  record_api_entry(manifest, "filetree.action",
                   "name:string, fn:function, opts?:{for: string?}", "boolean");

  // -- otter.file -------------------------------------------------------
  sol::table file = otter["file"].get_or_create<sol::table>();

  file.set_function("new", [app, &engine](sol::object path_obj) {
    return guarded("otter.file.new", false, [&]() {
      engine.require_permission(Permission::filesystem_write,
                                "otter.file.new");
      const auto path = resolve_path(app, "otter.file.new", path_obj);
      if (!path)
        return false;
      return app->apply_file_new(*path, /*directory=*/false);
    });
  });
  record_api_entry(manifest, "file.new", "path:string", "boolean");

  file.set_function("rename", [app, &engine](sol::object old_obj,
                                             sol::object new_obj) {
    return guarded("otter.file.rename", false, [&]() {
      engine.require_permission(Permission::filesystem_write,
                                "otter.file.rename");
      const auto old_path = resolve_path(app, "otter.file.rename", old_obj);
      if (!old_path)
        return false;
      const auto new_path = resolve_path(app, "otter.file.rename", new_obj);
      if (!new_path)
        return false;
      return app->apply_file_rename(*old_path, *new_path);
    });
  });
  record_api_entry(manifest, "file.rename", "old:string, new:string",
                   "boolean");

  file.set_function("delete", [app, &engine](sol::object path_obj) {
    return guarded("otter.file.delete", false, [&]() {
      engine.require_permission(Permission::filesystem_write,
                                "otter.file.delete");
      const auto path = resolve_path(app, "otter.file.delete", path_obj);
      if (!path)
        return false;
      return app->apply_file_delete(*path);
    });
  });
  record_api_entry(manifest, "file.delete", "path:string", "boolean");

  file.set_function(
      "copy", [app, &engine](sol::object source_obj,
                             sol::object destination_obj) {
        return guarded("otter.file.copy", false, [&]() {
          engine.require_permission(Permission::filesystem_write,
                                    "otter.file.copy");
          const auto source = resolve_path(app, "otter.file.copy", source_obj);
          if (!source)
            return false;
          const auto destination =
              resolve_path(app, "otter.file.copy", destination_obj);
          if (!destination)
            return false;
          return app->apply_file_copy(*source, *destination);
        });
      });
  record_api_entry(manifest, "file.copy", "src:string, dst:string", "boolean");

  file.set_function(
      "move", [app, &engine](sol::object source_obj,
                             sol::object destination_obj) {
        return guarded("otter.file.move", false, [&]() {
          engine.require_permission(Permission::filesystem_write,
                                    "otter.file.move");
          const auto source = resolve_path(app, "otter.file.move", source_obj);
          if (!source)
            return false;
          const auto destination =
              resolve_path(app, "otter.file.move", destination_obj);
          if (!destination)
            return false;
          return app->apply_file_move(*source, *destination);
        });
      });
  record_api_entry(manifest, "file.move", "src:string, dst:string", "boolean");

  file.set_function("current_path", [app, &engine]() -> std::string {
    return guarded(
        "otter.file.current_path", std::string{}, [&]() -> std::string {
          engine.require_permission(Permission::filesystem_read,
                                    "otter.file.current_path");
          if (app == nullptr)
            return {};
          const std::string narrow = app->session_path();
          if (narrow.empty())
            return {};
          // The session path is the internal UTF-8 seam; normalize like the
          // tab row does (absolute + lexical) through the same encoding.
          std::error_code ec;
          std::filesystem::path path = platform::path_from_utf8(narrow);
          if (path.is_relative()) {
            const auto absolute = std::filesystem::absolute(path, ec);
            if (!ec)
              path = absolute;
          }
          return path_to_utf8(path.lexically_normal()).value_or(narrow);
        });
  });
  record_api_entry(manifest, "file.current_path", "", "string");

  // Read-only existence probe (files and directories both count): no side
  // effect, and a relative path resolves against the file tree root like the
  // write siblings. Misuse (empty or non-string) answers false after one
  // warning.
  file.set_function("exists", [app, &engine](sol::object path_obj) {
    return guarded("otter.file.exists", false, [&]() -> bool {
      engine.require_permission(Permission::filesystem_read,
                                "otter.file.exists");
      const auto path = resolve_path(app, "otter.file.exists", path_obj);
      if (!path)
        return false;
      std::error_code ec;
      const bool present = std::filesystem::exists(*path, ec);
      return present && !ec;
    });
  });
  record_api_entry(manifest, "file.exists", "path:string", "boolean");

  // -- otter.clipboard -----------------------------------------------------
  // String exchange with the system clipboard: writing only. The file-tree
  // context menu's copy-path action is the reader side in Lua terms —
  // otter.clipboard.get stayed out (no consumer; the paste path is C++
  // side and reads through the editor's register, not the clipboard).
  sol::table clipboard = otter["clipboard"].get_or_create<sol::table>();
  clipboard.set_function("set", [app, &engine](sol::object text_obj) {
    return guarded("otter.clipboard.set", false, [&]() {
      engine.require_permission(Permission::clipboard_write,
                                "otter.clipboard.set");
      const auto text = read_string("otter.clipboard.set", text_obj);
      if (!text)
        return false;
      if (app == nullptr)
        return warn_false("otter.clipboard.set", "no editor session");
      if (auto copied = otter::sdl::set_clipboard_text(*text); !copied) {
        log_.warning("otter.clipboard.set: {}",
                     otter::sdl::message(copied.error()));
        return false;
      }
      return true;
    });
  });
  record_api_entry(manifest, "clipboard.set", "text:string", "boolean");

  // -- otter.output -----------------------------------------------------
  sol::table output = otter["output"].get_or_create<sol::table>();

  output.set_function("append", [app, &engine](sol::object line_obj) {
    return guarded("otter.output.append", false, [&]() {
      engine.require_permission(Permission::ui_control,
                                "otter.output.append");
      // append_output is the public write path (it shows the panel on the
      // first line); the lookup only enforces the session guard.
      if (output_panel_for(app, "otter.output.append") == nullptr)
        return false;
      const auto line = read_string("otter.output.append", line_obj);
      if (!line)
        return false;
      app->append_output(*line);
      return true;
    });
  });
  record_api_entry(manifest, "output.append", "line:string", "boolean");

  output.set_function("clear", [app, &engine]() {
    return guarded("otter.output.clear", false, [&]() {
      engine.require_permission(Permission::ui_control,
                                "otter.output.clear");
      ui::Output_view *panel = output_panel_for(app, "otter.output.clear");
      if (panel == nullptr)
        return false;
      panel->clear();
      return true;
    });
  });
  record_api_entry(manifest, "output.clear", "", "boolean");

  output.set_function("scroll_to_top", [app, &engine]() {
    return guarded("otter.output.scroll_to_top", false, [&]() {
      engine.require_permission(Permission::ui_control,
                                "otter.output.scroll_to_top");
      ui::Output_view *panel =
          output_panel_for(app, "otter.output.scroll_to_top");
      if (panel == nullptr)
        return false;
      panel->scroll_to_top();
      return true;
    });
  });
  record_api_entry(manifest, "output.scroll_to_top", "", "boolean");

  output.set_function("scroll_to_bottom", [app, &engine]() {
    return guarded("otter.output.scroll_to_bottom", false, [&]() {
      engine.require_permission(Permission::ui_control,
                                "otter.output.scroll_to_bottom");
      ui::Output_view *panel =
          output_panel_for(app, "otter.output.scroll_to_bottom");
      if (panel == nullptr)
        return false;
      panel->scroll_to_bottom();
      return true;
    });
  });
  record_api_entry(manifest, "output.scroll_to_bottom", "", "boolean");

  // -- otter.fuzzy ------------------------------------------------------
  sol::table fuzzy = otter["fuzzy"].get_or_create<sol::table>();

  fuzzy.set_function("search", [view = sol::state_view(lua.lua_state()),
                                app, &engine](sol::object query_obj,
                                              sol::object max_obj) mutable {
    return guarded("otter.fuzzy.search", view.create_table(), [&]() mutable {
      engine.require_permission(Permission::ui_control,
                                "otter.fuzzy.search");
      sol::table out = view.create_table();
      if (app == nullptr)
        return out;
      const auto query = read_string("otter.fuzzy.search", query_obj);
      if (!query)
        return out;
      std::size_t max_results = 50;
      if (max_obj.valid()) {
        if (max_obj.get_type() != sol::type::number) {
          log_.warning("otter.fuzzy.search: max_results must be a "
                       "number");
          return out;
        }
        const double raw = max_obj.as<double>();
        if (!std::isfinite(raw) || raw < 0.0) {
          log_.warning("otter.fuzzy.search: max_results must be "
                       "non-negative");
          return out;
        }
        max_results = static_cast<std::size_t>(std::min(raw, 1000.0));
      }
      // Never block: a stale index (set_root does not rebuild it) or an
      // unready one is an empty answer.
      if (!index_matches_root(*app))
        return out;
      file::Fuzzy_finder &finder = app->fuzzy_finder();
      for (const file::Fuzzy_match &hit :
           finder.search(*query, max_results,
                         /*want_positions=*/false)) {
        sol::table row = view.create_table();
        row["path"] = hit.path;
        row["score"] = hit.score;
        out.add(row);
      }
      return out;
    });
  });
  record_api_entry(manifest, "fuzzy.search",
                   "query:string, max_results:integer?",
                   "{path: string, score: integer}[]");

  fuzzy.set_function("ready", [app]() {
    return guarded("otter.fuzzy.ready", false, [&]() {
      if (app == nullptr)
        return false;
      return index_matches_root(*app) && !app->fuzzy_finder().building();
    });
  });
  record_api_entry(manifest, "fuzzy.ready", "", "boolean");

  fuzzy.set_function("rebuild", [app, &engine]() {
    return guarded("otter.fuzzy.rebuild", false, [&]() {
      engine.require_permission(Permission::ui_control,
                                "otter.fuzzy.rebuild");
      if (app == nullptr)
        return warn_false("otter.fuzzy.rebuild", "no editor session");
      const auto root = app->file_tree().root();
      if (root.empty())
        return warn_false("otter.fuzzy.rebuild", "no file tree root");
      app->fuzzy_finder().rebuild_index(root);
      return true;
    });
  });
  record_api_entry(manifest, "fuzzy.rebuild", "", "boolean");
}

} // namespace otter::script
