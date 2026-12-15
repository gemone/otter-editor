#include "script/tab_bindings.h"

#include "app/app.h"
#include "script/binding_support.h"
#include "script/script.h"

#include <sol/sol.hpp>

#include <cmath>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace otter::script {

namespace {

// otter.tab.open's path argument: the shared resolver joins a relative
// path against the file-tree root — the base otter.filetree.open resolves
// against too, so both open entry points agree — and the wrapper converts
// to the UTF-8 spelling load_file takes.
std::optional<std::string>
resolve_open_path(app::App *app, std::string_view where, sol::object value) {
  const auto path = resolve_path(app, where, value);
  if (!path)
    return std::nullopt;
  return path_to_utf8(*path);
}

// Parse one tab-index argument: a non-negative INTEGER. Misuse is one
// warning + nullopt (the caller returns false) — the workspace value
// contract, never a Lua error. Bounds are NOT checked here: out-of-range
// is the App's own contract (switch_tab/close_tab answer false), so only
// the numeric safety lives on the binding side — NaN, an infinity and
// fractional values would cast out-of-range (UB), the same reject-list
// the workspace fuzzy.search precedent uses, and the range check must
// happen BEFORE the cast, against the double that cannot represent
// std::size_t's max exactly (2^64-1 rounds to 2^64).
std::optional<std::size_t> read_index(std::string_view where,
                                      sol::object value) {
  if (value.get_type() != sol::type::number) {
    log_.warning("{}: index must be a number", where);
    return std::nullopt;
  }
  const double raw = value.as<double>();
  if (!std::isfinite(raw) || raw < 0.0 || raw != std::trunc(raw)) {
    log_.warning("{}: index must be a non-negative integer", where);
    return std::nullopt;
  }
  if (raw >= static_cast<double>(std::numeric_limits<std::size_t>::max())) {
    log_.warning("{}: index is out of range", where);
    return std::nullopt;
  }
  return static_cast<std::size_t>(raw);
}

// One row of otter.tab.list / otter.tab.active: the App-built
// Tabbar_material converted into the Lua table — one producer, so the
// info rows and the tabbar.render ask's tab_info cannot drift. Indices
// are 0-based (see the header), cursor_line/cursor_col are 1-based.
sol::table tab_info_row(sol::state_view view, app::App &app,
                        std::size_t index) {
  const script::Tabbar_material m = app.tabbar_material(index);
  sol::table row = view.create_table();
  row["index"] = m.index;
  row["path"] = m.path;
  row["name"] = m.name;
  row["modified"] = m.modified;
  row["language"] = m.language;
  row["cursor_line"] = m.cursor_line;
  row["cursor_col"] = m.cursor_col;
  row["is_active"] = m.is_active;
  row["is_untitled"] = m.is_untitled;
  return row;
}

} // namespace

Tab_bindings::Tab_bindings(ScriptEngine &engine,
                           std::vector<ApiEntry> *manifest)
    : engine_(engine), manifest_(manifest) {}

void Tab_bindings::bind_all(sol::state &lua) {
  // Closures capture the engine/App by pointer — never `this`.
  ScriptEngine &engine = engine_;
  std::vector<ApiEntry> *manifest = manifest_;
  app::App *app = engine.app();

  sol::table otter = lua["otter"].get_or_create<sol::table>();

  // -- otter.tab ---------------------------------------------------------
  sol::table tab = otter["tab"].get_or_create<sol::table>();
  sol::state_view view(lua.lua_state());

  tab.set_function("count", [app]() -> std::size_t {
    return guarded("otter.tab.count", std::size_t{0},
                   [&] { return app == nullptr ? 0 : app->tab_count(); });
  });
  record_api_entry(manifest, "tab.count", "", "integer");

  tab.set_function("active_index", [app]() -> std::size_t {
    return guarded("otter.tab.active_index", std::size_t{0}, [&] {
      return app == nullptr ? 0 : app->active_tab_index();
    });
  });
  record_api_entry(manifest, "tab.active_index", "", "integer");

  tab.set_function("active", [app, view]() mutable -> sol::object {
    return guarded("otter.tab.active", sol::object(view.create_table()),
                   [&]() mutable -> sol::object {
                     if (app == nullptr)
                       return sol::object(view.create_table());
                     return sol::object(
                         tab_info_row(view, *app, app->active_tab_index()));
                   });
  });
  record_api_entry(manifest, "tab.active", "", "otter.tab.info");

  tab.set_function("list", [app, view]() mutable -> sol::object {
    return guarded("otter.tab.list", sol::object(view.create_table()),
                   [&]() mutable -> sol::object {
                     sol::table out = view.create_table();
                     if (app == nullptr)
                       return sol::object(out);
                     for (std::size_t i = 0; i < app->tab_count(); ++i)
                       out.add(tab_info_row(view, *app, i));
                     return sol::object(out);
                   });
  });
  record_api_entry(manifest, "tab.list", "", "otter.tab.info[]");

  // -- the act surface: the C++ command layer's seams, one bool each ------
  // switch_next/switch_prev compute the wrap themselves so the binding can
  // report the single-tab case (switch_tab(0) on one tab refuses as
  // already-active) as the binding's false.

  tab.set_function("switch_to", [app, &engine](sol::object index_obj) {
    return session_guarded("otter.tab.switch_to", app, false, [&]() {
      engine.require_permission(Permission::editor_control,
                                "otter.tab.switch_to");
      const auto index = read_index("otter.tab.switch_to", index_obj);
      if (!index)
        return false;
      return app->switch_tab(*index);
    });
  });
  record_api_entry(manifest, "tab.switch_to", "index:integer", "boolean");

  tab.set_function("switch_next", [app, &engine]() {
    return session_guarded("otter.tab.switch_next", app, false, [&]() {
      engine.require_permission(Permission::editor_control,
                                "otter.tab.switch_next");
      return app->switch_tab((app->active_tab_index() + 1) % app->tab_count());
    });
  });
  record_api_entry(manifest, "tab.switch_next", "", "boolean");

  tab.set_function("switch_prev", [app, &engine]() {
    return session_guarded("otter.tab.switch_prev", app, false, [&]() {
      engine.require_permission(Permission::editor_control,
                                "otter.tab.switch_prev");
      return app->switch_tab((app->active_tab_index() + app->tab_count() - 1) %
                             app->tab_count());
    });
  });
  record_api_entry(manifest, "tab.switch_prev", "", "boolean");

  tab.set_function("open", [app, &engine](sol::object path_obj) {
    return guarded("otter.tab.open", false, [&]() {
      engine.require_permission(Permission::editor_control,
                                "otter.tab.open");
      // Open-or-switch, the load_file contract: an already-open file
      // switches to its tab, a new one opens a new tab (replacing a clean
      // untitled placeholder).
      const auto path = resolve_open_path(app, "otter.tab.open", path_obj);
      if (!path)
        return false;
      return app->load_file(*path);
    });
  });
  record_api_entry(manifest, "tab.open", "path:string", "boolean");

  tab.set_function("new_untitled", [app, &engine]() {
    return session_guarded("otter.tab.new_untitled", app, false, [&]() {
      engine.require_permission(Permission::editor_control,
                                "otter.tab.new_untitled");
      // tab_new's bool IS the refusal report (the streaming-edit guard);
      // the old body returned true even when the append refused.
      return app->tab_new();
    });
  });
  record_api_entry(manifest, "tab.new_untitled", "", "boolean");

  tab.set_function("close", [app, &engine](sol::object index_obj) {
    return session_guarded("otter.tab.close", app, false, [&]() {
      engine.require_permission(Permission::editor_control,
                                "otter.tab.close");
      // close() / close(nil) target the ACTIVE tab — the tab_close
      // command's seam; a non-nil non-number argument is misuse (one
      // warning). Out-of-range stays the App's false.
      if (!index_obj.valid() || index_obj.get_type() == sol::type::lua_nil)
        return app->close_tab(app->active_tab_index());
      const auto index = read_index("otter.tab.close", index_obj);
      if (!index)
        return false;
      return app->close_tab(*index);
    });
  });
  record_api_entry(manifest, "tab.close", "index:integer?", "boolean");

  tab.set_function("close_all", [app, &engine]() {
    return session_guarded("otter.tab.close_all", app, false, [&]() {
      engine.require_permission(Permission::editor_control,
                                "otter.tab.close_all");
      // Bounded by the tab list at entry: each round closes the active
      // tab and the loop stops at the FIRST refusal (a dirty tab opens
      // one card, reports false, ends the loop). The last close swaps in
      // a fresh untitled tab, so the list never empties and the loop can
      // never spin on a count that never reaches zero.
      const std::size_t initial = app->tab_count();
      for (std::size_t i = 0; i < initial; ++i)
        if (!app->close_tab(app->active_tab_index()))
          return false;
      return true;
    });
  });
  record_api_entry(manifest, "tab.close_all", "", "boolean");

  tab.set_function("reopen", [app, &engine]() {
    return session_guarded("otter.tab.reopen", app, false, [&]() {
      engine.require_permission(Permission::editor_control,
                                "otter.tab.reopen");
      return app->tab_reopen();
    });
  });
  record_api_entry(manifest, "tab.reopen", "", "boolean");

  // -- otter.session -----------------------------------------------------
  // The per-workspace session file: an explicit save, a mid-session
  // restore, the path seam and the erase. The restore runs the same
  // restore_session body as startup, so a Lua-driven restore suppresses
  // the per-tab opened hooks exactly like the startup one.
  sol::table session = otter["session"].get_or_create<sol::table>();

  session.set_function("save", [app, &engine]() {
    return session_guarded("otter.session.save", app, false, [&]() {
      engine.require_permission(Permission::session_write,
                                "otter.session.save");
      return app->save_session();
    });
  });
  record_api_entry(manifest, "session.save", "", "boolean");

  session.set_function("restore", [app, &engine]() {
    return session_guarded("otter.session.restore", app, false, [&]() {
      engine.require_permission(Permission::session_write,
                                "otter.session.restore");
      // True only when at least one row produced a tab: restore_session
      // early-returns 0 on the gate, a missing/corrupt file and the
      // nothing-restored pass — "true when it ran" would be false on
      // every one of those paths.
      return app->restore_session() > 0;
    });
  });
  record_api_entry(manifest, "session.restore", "", "boolean");

  session.set_function("clear", [app, &engine]() {
    return session_guarded("otter.session.clear", app, false, [&]() {
      engine.require_permission(Permission::session_write,
                                "otter.session.clear");
      return app->clear_session();
    });
  });
  record_api_entry(manifest, "session.clear", "", "boolean");

  session.set_function("path", [app]() -> std::string {
    return guarded("otter.session.path", std::string{}, [&] {
      return app == nullptr ? std::string{} : app->session_file_path();
    });
  });
  record_api_entry(manifest, "session.path", "", "string");
}

} // namespace otter::script
