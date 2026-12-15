#include "script/editor_bindings.h"

#include "app/app.h"
#include "editor/editor.h"
#include "script/binding_support.h"
#include "script/doc_usertype.h"
#include "ui/editor_view.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

namespace otter::script {

Editor_bindings::Editor_bindings(ScriptEngine &engine,
                                 std::vector<ApiEntry> *manifest)
    : engine_(engine), manifest_(manifest) {}

void Editor_bindings::bind_all(sol::state &lua) {
  // Closures capture copies bound to the engine object and the manifest
  // vector — never `this` (the binder dies when bind_all returns).
  ScriptEngine &engine = engine_;
  std::vector<ApiEntry> *manifest = manifest_;

  sol::table otter = lua["otter"].get_or_create<sol::table>();
  sol::table editor = otter["editor"].get_or_create<sol::table>();

  // The focused document as a doc object, or nil without one.
  editor.set_function("focused_doc",
                      [&engine](sol::this_state ts) -> sol::object {
                        document::Document *doc = engine.focused_doc();
                        if (doc == nullptr)
                          return sol::make_object(ts, sol::lua_nil);
                        return sol::make_object(ts, Doc_handle{&engine, doc});
                      });
  record_api_entry(manifest, "editor.focused_doc", "", "doc");

  editor.set_function("path", [&engine]() {
    Doc_handle self = focused_handle(engine);
    return doc_path(self);
  });
  record_api_entry(manifest, "editor.path", "", "string");

  editor.set_function("line_count", [&engine]() {
    Doc_handle self = focused_handle(engine);
    return doc_line_count(self);
  });
  record_api_entry(manifest, "editor.line_count", "", "integer");

  // The caret and selection reach the Editor through the App (the
  // engine itself never owns one). Registry-only fixtures have no App:
  // these bindings then throw the same "needs an editor session" error
  // the legacy surface uses, never a null dereference.
  editor.set_function("caret", [&engine]() -> long long {
    app::App *app = engine.app();
    document::Document *doc = engine.focused_doc();
    if (app == nullptr || doc == nullptr)
      throw std::invalid_argument("otter.editor.caret needs an editor session");
    return static_cast<long long>(app->editor().cursor().byte());
  });
  record_api_entry(manifest, "editor.caret", "", "integer");

  // { start = ..., finish = ... } for the first live selection, nil when
  // nothing is selected (the same shape slot consumers expect).
  editor.set_function("selection",
                      [&engine](sol::this_state ts) -> sol::object {
                        app::App *app = engine.app();
                        document::Document *doc = engine.focused_doc();
                        if (app == nullptr || doc == nullptr)
                          throw std::invalid_argument(
                              "otter.editor.selection needs an editor session");
                        if (!app->editor().has_selection())
                          return sol::make_object(ts, sol::lua_nil);
                        const auto selections = app->editor().selections();
                        if (selections.empty())
                          return sol::make_object(ts, sol::lua_nil);
                        const editor::Selection &first = selections.front();
                        const std::size_t a = first.caret.byte();
                        const std::size_t b = first.anchor.byte();
                        sol::table out = sol::state_view(ts).create_table();
                        out["start"] = static_cast<long long>(std::min(a, b));
                        out["finish"] = static_cast<long long>(std::max(a, b));
                        return out;
                      });
  record_api_entry(manifest, "editor.selection", "",
                   "{start: integer, finish: integer}?");

  // otter.editor.selections(): every live selection with text, primary
  // first. Ascending by start byte when the set was built by select_ranges
  // (its primary is the leftmost row); other creation paths (multi-cursor
  // clicks, clones) keep their creation order. Rows carry {start, finish}
  // byte offsets plus the start's 0-based line and byte column inside that
  // line. Zero-width carets are skipped — cursor_count() is the caret
  // census, this is the selected text census; the table is empty when
  // nothing is selected.
  editor.set_function(
      "selections", [&engine](sol::this_state ts) -> sol::table {
        app::App *app = engine.app();
        document::Document *doc = engine.focused_doc();
        if (app == nullptr || doc == nullptr)
          throw std::invalid_argument(
              "otter.editor.selections needs an editor session");
        sol::table out = sol::state_view(ts).create_table();
        int index = 0;
        for (const editor::Selection &sel : app->editor().selections()) {
          const auto [first, second] = sel.range(*doc);
          if (second <= first)
            continue;
          const auto [line, byte_col] = doc->offset_to_line_col(first);
          sol::table row = sol::state_view(ts).create_table();
          row["start"] = static_cast<long long>(first);
          row["finish"] = static_cast<long long>(second);
          row["line"] = static_cast<long long>(line);
          row["col"] = static_cast<long long>(byte_col);
          out[++index] = row;
        }
        return out;
      });
  record_api_entry(
      manifest, "editor.selections", "",
      "{{start: integer, finish: integer, line: integer, col: integer}}");

  // The caret census (a bare caret counts, an empty selection does not
  // change it): mirrors Editor_state.cursor_count.
  editor.set_function("cursor_count", [&engine]() -> long long {
    app::App *app = engine.app();
    document::Document *doc = engine.focused_doc();
    if (app == nullptr || doc == nullptr)
      throw std::invalid_argument(
          "otter.editor.cursor_count needs an editor session");
    return static_cast<long long>(app->editor().cursor_count());
  });
  record_api_entry(manifest, "editor.cursor_count", "", "integer");

  // otter.editor.select_ranges({{start=..., finish=...}, ...}): replace the
  // live selection set with 0-based byte ranges. The Editor method's rules
  // apply untouched: out-of-range rows are skipped, ends snap to UTF-8
  // boundaries, overlapping rows are refused (the leftmost wins), and the
  // result is false when no row survived. Byte-based programmatic block
  // creation — the same geometry alt+shift+drag builds.
  editor.set_function("select_ranges", [&engine](sol::object rows) -> bool {
    engine.require_permission(Permission::editor_control,
                              "otter.editor.select_ranges");
    app::App *app = engine.app();
    document::Document *doc = engine.focused_doc();
    if (app == nullptr || doc == nullptr)
      throw std::invalid_argument(
          "otter.editor.select_ranges needs an editor session");
    if (rows.get_type() != sol::type::table)
      return warn_false("otter.editor.select_ranges", "ranges must be a table");
    std::vector<std::pair<std::size_t, std::size_t>> ranges;
    const sol::table rows_table = rows.as<sol::table>();
    // Index walk (not pairs()): a sequence's order is deterministic this
    // way, and non-array garbage in the table is simply ignored.
    for (std::size_t i = 1;; ++i) {
      const sol::object value = rows_table[i];
      if (!value.valid() || value.get_type() != sol::type::table)
        break;
      const sol::object first = value.as<sol::table>()["start"];
      const sol::object second = value.as<sol::table>()["finish"];
      if (first.get_type() != sol::type::number ||
          second.get_type() != sol::type::number)
        return warn_false("otter.editor.select_ranges",
                          "each range must be {start=, finish=} integers");
      const long long start = first.as<long long>();
      const long long finish = second.as<long long>();
      if (start < 0 || finish < 0)
        return warn_false("otter.editor.select_ranges",
                          "offsets are 0-based, negatives refused");
      ranges.emplace_back(static_cast<std::size_t>(start),
                          static_cast<std::size_t>(finish));
    }
    return app->editor().select_ranges(ranges);
  });
  record_api_entry(manifest, "editor.select_ranges", "ranges:table", "boolean");

  // Read-only view metrics for scripted page motions (vim <C-d>/<C-u> need
  // to know how far the window moved and where the caret sat in it).
  editor.set_function("view_rows", [&engine]() -> long long {
    app::App *app = engine.app();
    if (app == nullptr)
      throw std::invalid_argument(
          "otter.editor.view_rows needs an editor session");
    return static_cast<long long>(app->editor_panel().visible_rows());
  });
  record_api_entry(manifest, "editor.view_rows", "", "integer");

  // The active editing state's name (normal/insert/...); nil when no
  // state is active. Lets key handlers and status lines read the mode.
  editor.set_function("mode", [&engine](sol::this_state ts) -> sol::object {
    app::App *app = engine.app();
    if (app == nullptr)
      throw std::invalid_argument("otter.editor.mode needs an editor session");
    const keymap::state::State *active = app->states().active();
    if (active == nullptr)
      return sol::make_object(ts, sol::lua_nil);
    return sol::make_object(ts, active->name);
  });
  record_api_entry(manifest, "editor.mode", "", "string|nil");

  // otter.editor.configure{padding={top,bottom,left,right}} — blank space
  // around the text (pixels, 0..400); omitted fields keep their value.
  editor.set_function(
      "configure", [&engine](sol::optional<sol::table> options) -> bool {
        engine.require_permission(Permission::editor_control,
                                  "otter.editor.configure");
        app::App *app = engine.app();
        if (app == nullptr)
          return warn_false("otter.editor.configure", "no editor session");
        if (!options)
          return true;
        sol::object padding_value = options->get<sol::object>("padding");
        if (!padding_value.valid() ||
            padding_value.get_type() == sol::type::lua_nil)
          return true;
        if (padding_value.get_type() != sol::type::table)
          return warn_false("otter.editor.configure",
                            "padding must be a table");
        sol::table padding = padding_value.as<sol::table>();
        ui::Editor_padding next = app->editor_panel().padding();
        const auto read = [&](const char *name, float &out) -> bool {
          sol::object value = padding[name];
          if (!value.valid() || value.get_type() == sol::type::lua_nil)
            return true;
          if (value.get_type() != sol::type::number)
            return warn_false("otter.editor.configure",
                              std::string("padding.") + name +
                                  " must be a number 0..400");
          const double number = value.as<double>();
          if (!(number >= 0.0 && number <= 400.0))
            return warn_false("otter.editor.configure",
                              std::string("padding.") + name +
                                  " must be a number 0..400");
          out = static_cast<float>(number);
          return true;
        };
        if (!read("top", next.top) || !read("bottom", next.bottom) ||
            !read("left", next.left) || !read("right", next.right))
          return false;
        app->for_each_pane_view(
            [&](ui::Editor_view &view) { view.set_padding(next); });
        return true;
      });
  record_api_entry(manifest, "editor.configure", "options?:table", "boolean");

  // otter.option: editor-wide settings knobs (grows as real options appear).
  // Pass a value to set, none to read the current one.
  sol::table option = otter["option"].get_or_create<sol::table>();
  option.set_function(
      "clipboard_sync", [&engine](std::optional<bool> enable) -> bool {
        app::App *app = engine.app();
        if (app == nullptr)
          throw std::invalid_argument("otter.option needs an editor session");
        if (enable)
          app->set_clipboard_sync(*enable);
        return app->clipboard_sync();
      });
  record_api_entry(manifest, "option.clipboard_sync", "enable?:bool", "bool");
  option.set_function(
      "clipboard_max_bytes",
      [&engine](std::optional<std::size_t> bytes) -> long long {
        app::App *app = engine.app();
        if (app == nullptr)
          throw std::invalid_argument("otter.option needs an editor session");
        if (bytes)
          app->set_clipboard_max_bytes(*bytes);
        return static_cast<long long>(app->clipboard_max_bytes());
      });
  record_api_entry(manifest, "option.clipboard_max_bytes", "bytes?:integer",
                   "integer");
  option.set_function(
      "history_cache_bytes",
      [&engine](std::optional<std::size_t> bytes) -> long long {
        app::App *app = engine.app();
        if (app == nullptr)
          throw std::invalid_argument("otter.option needs an editor session");
        if (bytes)
          app->set_history_cache_bytes(*bytes);
        return static_cast<long long>(app->history_cache_bytes());
      });
  record_api_entry(manifest, "option.history_cache_bytes", "bytes?:integer",
                   "integer");
}

} // namespace otter::script
