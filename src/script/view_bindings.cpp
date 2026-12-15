#include "script/view_bindings.h"

#include "app/app.h"
#include "command/command.h"
#include "editor/wrap.h"
#include "keymap/keymap.h"
#include "script/binding_support.h"
#include "script/legacy_bindings.h"
#include "script/script.h"
#include "ui/editor_view.h"
#include "ui/focus_manager.h"
#include "platform/fonts.h"
#include "platform/path.h"
#include "ui/layout.h"
#include "ui/widget.h"

#include <sol/sol.hpp>

#include <algorithm>
#include <cmath>
#include <optional>
#include <set>
#include <filesystem>
#include <string>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace otter::script {

namespace {

// The optional `weight` of a layout node (leaf or nested split). Absent =
// 1.0; anything present must be a positive number.
bool read_weight(sol::table node, float &weight, std::string &error) {
  weight = 1.0f;
  const sol::object value = node["weight"];
  if (!value.valid())
    return true;
  if (value.get_type() != sol::type::number) {
    error = "weight must be a number";
    return false;
  }
  weight = value.as<float>();
  // Reject NaN/Inf too (math.huge, 1/0): a non-finite total makes the
  // split's share math produce NaN rects while the call reports success.
  if (!std::isfinite(weight) || !(weight > 0.0f)) {
    error = "weight must be a positive finite number";
    return false;
  }
  return true;
}

// A cyclic spec (`local t = {split="row"}; t.children = {t}`) would recurse
// until the stack overflows — a SIGSEGV, not a catchable exception — so a
// depth cap turns it back into the value contract.
constexpr std::size_t kMaxLayoutDepth = 64;

// Parse one node of the explicit layout form. A table with `split` is a
// nested split ({split, children, weight?}); anything else is a leaf
// ({panel, kind, weight?}). Validation is complete before the caller
// touches the live tree (an error leaves the current layout intact).
bool parse_layout_node(sol::table node, const ui::Focus_manager &focus,
                       std::size_t depth, std::unordered_set<std::string> &seen,
                       ui::Layout_node &out, std::string &error) {
  if (depth > kMaxLayoutDepth) {
    error = "layout nesting is too deep";
    return false;
  }
  const sol::object split_obj = node["split"];
  if (split_obj.valid()) {
    if (split_obj.get_type() != sol::type::string) {
      error = "split must be \"row\" or \"column\"";
      return false;
    }
    const std::string split = split_obj.as<std::string>();
    ui::Split_direction direction;
    if (split == "row")
      direction = ui::Split_direction::row;
    else if (split == "column")
      direction = ui::Split_direction::column;
    else {
      error = "split must be \"row\" or \"column\", not '" + split + "'";
      return false;
    }
    const sol::object children_obj = node["children"];
    if (children_obj.get_type() != sol::type::table) {
      error = "a split needs a children array";
      return false;
    }
    const sol::table children = children_obj.as<sol::table>();
    if (children.size() == 0) {
      error = "a split needs at least one child";
      return false;
    }
    std::vector<ui::Layout_node> parsed;
    parsed.reserve(children.size());
    for (std::size_t i = 1; i <= children.size(); ++i) {
      const sol::object child = children[i];
      if (child.get_type() != sol::type::table) {
        error = "children must be tables";
        return false;
      }
      ui::Layout_node child_node;
      if (!parse_layout_node(child.as<sol::table>(), focus, depth + 1, seen,
                             child_node, error))
        return false;
      parsed.push_back(std::move(child_node));
    }
    out = ui::Layout_node::split(direction, std::move(parsed));
  } else {
    // Only the root must be an explicit split; a child may be a leaf. The
    // missing-split rule lives here, not in layout.set, so it is checked once.
    if (depth == 0) {
      error = "set needs { split = \"row\"|\"column\", children = {...} }";
      return false;
    }
    const sol::object panel_obj = node["panel"];
    if (panel_obj.get_type() != sol::type::string) {
      error = "a leaf needs panel = \"id\"";
      return false;
    }
    const std::string id = panel_obj.as<std::string>();
    const ui::Panel *panel = focus.find(id);
    if (panel == nullptr) {
      error = "unknown panel '" + id + "'";
      return false;
    }
    // One leaf per id: a duplicate has no single rect, so layout.panels()
    // could not represent it.
    if (!seen.insert(id).second) {
      error = "duplicate panel '" + id + "'";
      return false;
    }
    const sol::object kind_obj = node["kind"];
    if (kind_obj.get_type() != sol::type::string) {
      error = "panel '" + id + "' needs kind";
      return false;
    }
    const std::string kind = kind_obj.as<std::string>();
    if (kind != ui::kind_name(panel->kind())) {
      error = "panel '" + id + "' is kind '" +
              std::string(ui::kind_name(panel->kind())) + "', not '" + kind +
              "'";
      return false;
    }
    out = ui::Layout_node::leaf(id, 1.0f);
  }
  float weight = 1.0f;
  if (!read_weight(node, weight, error))
    return false;
  out.set_weight(weight);
  return true;
}

// Is `id` a leaf of this tree? Used to decide whether the focused panel
// survives a layout replacement.
bool tree_contains_leaf(const ui::Layout_node &node, std::string_view id) {
  if (node.is_leaf())
    return node.panel_id() == id;
  for (const ui::Layout_node &child : node.children())
    if (tree_contains_leaf(child, id))
      return true;
  return false;
}

// First VISIBLE leaf in pre-order, or null: the focus target when the
// previously focused panel is no longer part of the new tree.
const ui::Layout_node *first_visible_leaf(const ui::Layout_node &node,
                                          const ui::Focus_manager &focus) {
  if (node.is_leaf()) {
    const ui::Panel *panel = focus.find(node.panel_id());
    return panel != nullptr && panel->visible() ? &node : nullptr;
  }
  for (const ui::Layout_node &child : node.children())
    if (const ui::Layout_node *found = first_visible_leaf(child, focus))
      return found;
  return nullptr;
}

// Resolve a Lua id argument to a live panel, or null after exactly one
// warning (no session, non-string id, unknown id). Every id-taking entry
// point shares this preamble so the warn messages cannot drift; callers turn
// the null into false / "" / an empty table.
ui::Panel *panel_for(app::App *app, std::string_view where, sol::object id) {
  if (app == nullptr) {
    log_.warning("{}: no editor session", where);
    return nullptr;
  }
  const auto name = read_string(where, id);
  if (!name)
    return nullptr;
  ui::Panel *target = app->focus_manager().find(*name);
  if (target == nullptr)
    log_.warning("{}: unknown panel '{}'", where, *name);
  return target;
}

// Shared body of the four show/hide entry points (otter.panel and
// otter.layout): null session, id typing, then the App call that also owns
// focus repair and the rect pass. A single copy keeps the desired flag from
// drifting between them.
bool set_visible(app::App *app, std::string_view where, sol::object id_obj,
                 bool desired) {
  if (app == nullptr)
    return warn_false(where, "no editor session");
  const auto id = read_string(where, id_obj);
  if (!id)
    return false;
  if (!app->set_panel_visible(*id, desired))
    return warn_false(where, "unknown panel '" + *id + "'");
  return true;
}

// Flatten a binding table into a panel key layer, atomically: the shared
// flatten applies rows in order and throws at the first bad one, so a
// rejected table must undo the rows AND the anonymous commands it already
// minted. Both a bad sequence and an unknown command take this path.
bool bind_panel_table(app::App &app, ScriptEngine &engine,
                      keymap::Keymap &layer, sol::table table) {
  const auto before = layer.list_bindings();
  std::vector<command::CommandId> ids_before;
  ids_before.reserve(app.commands().size());
  for (const command::Command *cmd : app.commands().all())
    ids_before.push_back(cmd->id);
  try {
    flatten_bindings(app, engine, table, layer);
    return true;
  } catch (const std::exception &e) {
    log_.warning("otter.panel.bind: {}", e.what());
    layer.clear();
    for (const auto &[seq, id] : before)
      (void)layer.bind(seq, id);
    std::vector<command::CommandId> minted;
    for (const command::Command *cmd : app.commands().all())
      if (std::find(ids_before.begin(), ids_before.end(), cmd->id) ==
          ids_before.end())
        minted.push_back(cmd->id);
    for (const command::CommandId id : minted)
      app.commands().unregister_command(id);
    return false;
  }
}

} // namespace

View_bindings::View_bindings(ScriptEngine &engine,
                             std::vector<ApiEntry> *manifest)
    : engine_(engine), manifest_(manifest) {}

void View_bindings::bind_all(sol::state &lua) {
  // Closures capture the engine/App by pointer — never `this` (the binder
  // dies when bind_all returns).
  ScriptEngine &engine = engine_;
  std::vector<ApiEntry> *manifest = manifest_;
  app::App *app = engine.app();

  sol::table otter = lua["otter"].get_or_create<sol::table>();

  // -- otter.panel ------------------------------------------------------
  sol::table panel = otter["panel"].get_or_create<sol::table>();

  panel.set_function("focus", [app, &engine](sol::object id_obj) {
    return guarded("otter.panel.focus", false, [&]() {
      engine.require_permission(Permission::ui_control, "otter.panel.focus");
      ui::Panel *target = panel_for(app, "otter.panel.focus", id_obj);
      if (target == nullptr)
        return false;
      // A hidden panel refuses focus (the App keeps focus where it was);
      // expected misuse, so warn once and return the value.
      if (!target->visible())
        return warn_false("otter.panel.focus", "panel '" +
                                                   std::string(target->id()) +
                                                   "' is hidden");
      return app->focus_manager().set_focus(target->id());
    });
  });
  record_api_entry(manifest, "panel.focus", "id:string", "boolean");

  panel.set_function("focused", [app]() -> std::string {
    return guarded("otter.panel.focused", std::string{}, [&]() -> std::string {
      if (app == nullptr)
        return {};
      const ui::Panel *focused = app->focus_manager().focus();
      return focused != nullptr ? std::string(focused->id()) : std::string{};
    });
  });
  record_api_entry(manifest, "panel.focused", "", "string");

  panel.set_function(
      "list", [view = sol::state_view(lua.lua_state()), app]() mutable {
        return guarded("otter.panel.list", view.create_table(), [&]() {
          sol::table out = view.create_table();
          if (app != nullptr)
            for (const ui::Panel *p : app->focus_manager().all_panels())
              out.add(std::string(p->id()));
          return out;
        });
      });
  record_api_entry(manifest, "panel.list", "", "string[]");

  panel.set_function("create", [app, &engine](sol::object id_obj,
                                              sol::object kind_obj) {
    return guarded("otter.panel.create", false, [&]() {
      engine.require_permission(Permission::ui_control,
                                "otter.panel.create");
      if (app == nullptr)
        return warn_false("otter.panel.create", "no editor session");
      const auto id = read_string("otter.panel.create", id_obj);
      if (!id)
        return false;
      const auto kind = read_string("otter.panel.create", kind_obj);
      if (!kind)
        return false;
      if (!app->create_panel(*id, *kind)) {
        // create_panel is quiet on purpose for the hot paths; give Lua one
        // line explaining the most common rejection reasons.
        warn_false("otter.panel.create",
                   "id taken, editor/output singleton, or unknown kind '" +
                       *kind + "'");
        return false;
      }
      return true;
    });
  });
  record_api_entry(manifest, "panel.create", "id:string, kind:string",
                   "boolean");

  panel.set_function("destroy", [app, &engine](sol::object id_obj) {
    return guarded("otter.panel.destroy", false, [&]() {
      engine.require_permission(Permission::ui_control,
                                "otter.panel.destroy");
      if (app == nullptr)
        return warn_false("otter.panel.destroy", "no editor session");
      const auto id = read_string("otter.panel.destroy", id_obj);
      if (!id)
        return false;
      if (!app->destroy_panel(*id)) {
        warn_false("otter.panel.destroy",
                   "unknown id or a built-in panel (editor/files/output)");
        return false;
      }
      return true;
    });
  });
  record_api_entry(manifest, "panel.destroy", "id:string", "boolean");

  panel.set_function(
      "unbind", [app, &engine](sol::object id_obj, sol::object seq_obj) {
        return guarded("otter.panel.unbind", false, [&]() {
          engine.require_permission(Permission::ui_control,
                                    "otter.panel.unbind");
          ui::Panel *target = panel_for(app, "otter.panel.unbind", id_obj);
          if (target == nullptr || target->key_layer() == nullptr)
            return false;
          auto seq = key::parse_seq(
              read_string("otter.panel.unbind", seq_obj).value_or(""),
              &engine.aliases());
          if (!seq)
            return warn_false("otter.panel.unbind", key::message(seq.error()));
          return static_cast<bool>(target->key_layer()->unbind(*seq));
        });
      });
  record_api_entry(manifest, "panel.unbind", "id:string, seq:string",
                   "boolean");

  panel.set_function("kind", [app](sol::object id_obj) -> std::string {
    return guarded("otter.panel.kind", std::string{}, [&]() -> std::string {
      const ui::Panel *target = panel_for(app, "otter.panel.kind", id_obj);
      return target != nullptr ? std::string(ui::kind_name(target->kind()))
                               : std::string{};
    });
  });
  record_api_entry(manifest, "panel.kind", "id:string", "string");

  panel.set_function("show", [app, &engine](sol::object id_obj) {
    return guarded("otter.panel.show", false, [&]() {
      engine.require_permission(Permission::ui_control, "otter.panel.show");
      return set_visible(app, "otter.panel.show", id_obj, true);
    });
  });
  record_api_entry(manifest, "panel.show", "id:string", "boolean");

  panel.set_function("hide", [app, &engine](sol::object id_obj) {
    return guarded("otter.panel.hide", false, [&]() {
      engine.require_permission(Permission::ui_control, "otter.panel.hide");
      return set_visible(app, "otter.panel.hide", id_obj, false);
    });
  });
  record_api_entry(manifest, "panel.hide", "id:string", "boolean");

  panel.set_function("visible", [app](sol::object id_obj) {
    return guarded("otter.panel.visible", false, [&]() {
      const ui::Panel *target = panel_for(app, "otter.panel.visible", id_obj);
      return target != nullptr && target->visible();
    });
  });
  record_api_entry(manifest, "panel.visible", "id:string", "boolean");

  panel.set_function(
      "bind", [app, &engine](sol::object id_obj, sol::object spec) {
        return guarded("otter.panel.bind", false, [&]() {
          engine.require_permission(Permission::ui_control,
                                    "otter.panel.bind");
          if (spec.get_type() != sol::type::table)
            return warn_false("otter.panel.bind", "bind needs a binding table");
          ui::Panel *target = panel_for(app, "otter.panel.bind", id_obj);
          if (target == nullptr)
            return false;
          keymap::Keymap *layer = target->key_layer();
          if (layer == nullptr)
            return warn_false("otter.panel.bind",
                              "panel '" + std::string(target->id()) +
                                  "' has no bindable key layer");
          return bind_panel_table(*app, engine, *layer, spec.as<sol::table>());
        });
      });
  record_api_entry(manifest, "panel.bind", "id:string, bindings:table",
                   "boolean");

  // -- otter.layout -----------------------------------------------------
  sol::table layout = otter["layout"].get_or_create<sol::table>();

  layout.set_function("set", [app, &engine](sol::object spec) {
    return guarded("otter.layout.set", false, [&]() {
      engine.require_permission(Permission::ui_control, "otter.layout.set");
      if (app == nullptr)
        return warn_false("otter.layout.set", "no editor session");
      if (spec.get_type() != sol::type::table)
        return warn_false("otter.layout.set", "set needs a layout table");
      // parse_layout_node owns every validation rule — including the root's
      // required `split` — so a bad shape reports one precise message.
      ui::Layout_node parsed;
      std::string error;
      std::unordered_set<std::string> seen;
      if (!parse_layout_node(spec.as<sol::table>(), app->focus_manager(), 0,
                             seen, parsed, error))
        return warn_false("otter.layout.set", error);
      // Every leaf validated: replacing the tree can no longer fail. Focus
      // survives only while its panel is still a VISIBLE leaf of the new
      // tree; otherwise it moves to the first visible leaf, so focus and
      // rects never disagree (a focused panel with a zero rect would).
      ui::Focus_manager &focus = app->focus_manager();
      const ui::Panel *current = focus.focus();
      const bool keep_focus =
          current == nullptr ||
          (current->visible() && tree_contains_leaf(parsed, current->id()));
      app->set_panel_layout(std::move(parsed));
      if (!keep_focus)
        if (const ui::Layout_node *leaf =
                first_visible_leaf(app->panel_layout(), focus))
          focus.set_focus(leaf->panel_id());
      return true;
    });
  });
  record_api_entry(manifest, "layout.set", "spec:table", "boolean");

  layout.set_function("toggle", [app, &engine](sol::object id_obj) {
    return guarded("otter.layout.toggle", false, [&]() {
      engine.require_permission(Permission::ui_control,
                                "otter.layout.toggle");
      const ui::Panel *target = panel_for(app, "otter.layout.toggle", id_obj);
      if (target == nullptr)
        return false;
      return set_visible(app, "otter.layout.toggle", id_obj,
                         !target->visible());
    });
  });
  record_api_entry(manifest, "layout.toggle", "id:string", "boolean");

  layout.set_function("show", [app, &engine](sol::object id_obj) {
    return guarded("otter.layout.show", false, [&]() {
      engine.require_permission(Permission::ui_control, "otter.layout.show");
      return set_visible(app, "otter.layout.show", id_obj, true);
    });
  });
  record_api_entry(manifest, "layout.show", "id:string", "boolean");

  layout.set_function("hide", [app, &engine](sol::object id_obj) {
    return guarded("otter.layout.hide", false, [&]() {
      engine.require_permission(Permission::ui_control, "otter.layout.hide");
      return set_visible(app, "otter.layout.hide", id_obj, false);
    });
  });
  record_api_entry(manifest, "layout.hide", "id:string", "boolean");

  layout.set_function("resize", [app, &engine](sol::object id_obj,
                                               sol::object ratio) {
    return guarded("otter.layout.resize", false, [&]() {
      engine.require_permission(Permission::ui_control,
                                "otter.layout.resize");
      if (app == nullptr)
        return warn_false("otter.layout.resize", "no editor session");
      const auto id = read_string("otter.layout.resize", id_obj);
      if (!id)
        return false;
      if (ratio.get_type() != sol::type::number)
        return warn_false("otter.layout.resize", "resize needs a number ratio");
      const float value = ratio.as<float>();
      // A non-finite ratio slips past the band check and is clamped to a
      // zero share downstream, so the call would report success falsely.
      if (!std::isfinite(value))
        return warn_false("otter.layout.resize", "resize needs a finite ratio");
      // Layout_node rejects an unknown leaf and a ratio outside the band;
      // both leave the tree untouched.
      if (!app->resize_panel(*id, value))
        return warn_false("otter.layout.resize",
                          "unknown panel '" + *id + "' or ratio out of range");
      return true;
    });
  });
  record_api_entry(manifest, "layout.resize", "id:string, ratio:number",
                   "boolean");

  layout.set_function(
      "panels", [view = sol::state_view(lua.lua_state()), app]() mutable {
        return guarded("otter.layout.panels", view.create_table(), [&]() {
          sol::table out = view.create_table();
          if (app != nullptr) {
            for (const ui::Panel_rect &entry : app->panel_rects()) {
              sol::table row = view.create_table();
              row["id"] = entry.id;
              row["x"] = entry.rect.x;
              row["y"] = entry.rect.y;
              row["w"] = entry.rect.w;
              row["h"] = entry.rect.h;
              out.add(row);
            }
          }
          return out;
        });
      });
  record_api_entry(
      manifest, "layout.panels", "",
      "{id: string, x: number, y: number, w: number, h: number}[]");

  // -- otter.editor wrap knobs -----------------------------------------
  // otter.editor already exists (Editor_bindings): add the soft-wrap pair.
  sol::table editor = otter["editor"].get_or_create<sol::table>();
  editor.set_function("set_wrap", [app, &engine](sol::object enabled) {
    return guarded("otter.editor.set_wrap", false, [&]() {
      engine.require_permission(Permission::editor_control,
                                "otter.editor.set_wrap");
      if (app == nullptr)
        return warn_false("otter.editor.set_wrap", "no editor session");
      if (enabled.get_type() != sol::type::boolean)
        return warn_false("otter.editor.set_wrap", "set_wrap needs a boolean");
      app->for_each_pane_view([&](ui::Editor_view &view) {
        view.set_wrap_enabled(enabled.as<bool>());
      });
      return true;
    });
  });
  record_api_entry(manifest, "editor.set_wrap", "enabled:boolean", "boolean");

  editor.set_function("wrap", [app]() -> bool {
    return guarded("otter.editor.wrap", false, [&]() {
      return app != nullptr && app->editor_panel().wrap_enabled();
    });
  });
  record_api_entry(manifest, "editor.wrap", "", "boolean");

  // -- otter.editor caret shape ----------------------------------------
  // A view setting: modal configs call this from their state hooks instead
  // of the view inspecting the state registry.
  editor.set_function("set_caret", [app, &engine](sol::object style) {
    return guarded("otter.editor.set_caret", false, [&]() {
      engine.require_permission(Permission::editor_control,
                                "otter.editor.set_caret");
      if (app == nullptr)
        return warn_false("otter.editor.set_caret", "no editor session");
      if (!style.is<std::string>())
        return warn_false(
            "otter.editor.set_caret",
            "set_caret needs \"bar\", \"block\" or \"underline\"");
      const std::string name = style.as<std::string>();
      ui::Editor_view::Caret_style parsed = ui::Editor_view::Caret_style::bar;
      if (name == "bar") {
        parsed = ui::Editor_view::Caret_style::bar;
      } else if (name == "block") {
        parsed = ui::Editor_view::Caret_style::block;
      } else if (name == "underline") {
        parsed = ui::Editor_view::Caret_style::underline;
      } else {
        return warn_false("otter.editor.set_caret",
                          "unknown caret style '" + name + "'");
      }
      app->for_each_pane_view(
          [&](ui::Editor_view &view) { view.set_caret_style(parsed); });
      return true;
    });
  });
  record_api_entry(manifest, "editor.set_caret", "style:string", "boolean");

  // -- otter.font ---------------------------------------------------------
  // System font selection: list() exposes the standard font directories'
  // font-file stems; set(name) opens the matched file at the factory's
  // default size (the family resolution prefers a "Regular" spelling). A
  // failed switch keeps the current font.
  sol::table font = otter["font"].get_or_create<sol::table>();
  font.set_function("list", [app](sol::this_state s) {
    sol::state_view view(s);
    sol::table out = view.create_table();
    if (app == nullptr)
      return out;
    std::set<std::string> stems;
    for (const std::string &f : platform::font_files())
      stems.insert(platform::path_to_utf8(
          platform::path_from_utf8(f).stem()));
    std::size_t i = 1;
    for (const std::string &stem : stems)
      out[i++] = stem;
    return out;
  });
  record_api_entry(manifest, "font.list", "", "table");

  font.set_function("set", [app, &engine](sol::object name) -> bool {
    return guarded("otter.font.set", false, [&]() {
      engine.require_permission(Permission::ui_control, "otter.font.set");
      if (app == nullptr)
        return warn_false("otter.font.set", "no editor session");
      if (!name.is<std::string>())
        return warn_false("otter.font.set", "family name needed");
      const std::string family = name.as<std::string>();
      const auto file =
          platform::font_file_for(family, platform::font_files());
      if (!file)
        return warn_false("otter.font.set",
                          "no font named '" + family + "'");
      return app->apply_font(*file);
    });
  });
  record_api_entry(manifest, "font.set", "family:string", "boolean");

  font.set_function("open_picker", [app, &engine]() -> bool {
    return guarded("otter.font.open_picker", false, [&]() {
      engine.require_permission(Permission::ui_control,
                                "otter.font.open_picker");
      if (app == nullptr)
        return warn_false("otter.font.open_picker", "no editor session");
      app->open_font_picker();
      return true;
    });
  });
  record_api_entry(manifest, "font.open_picker", "", "boolean");

  editor.set_function("caret_style", [app]() -> std::string {
    return guarded("otter.editor.caret_style", std::string{},
                   [&]() -> std::string {
                     if (app == nullptr)
                       return {};
                     switch (app->editor_panel().caret_style()) {
                     case ui::Editor_view::Caret_style::bar:
                       return "bar";
                     case ui::Editor_view::Caret_style::block:
                       return "block";
                     case ui::Editor_view::Caret_style::underline:
                       return "underline";
                     }
                     return "bar";
                   });
  });
  record_api_entry(manifest, "editor.caret_style", "", "string");

  // -- otter.editor whitespace display ---------------------------------
  // Defaults are blank (vim 'nolist' / whitespace-mode off): tabs expand to
  // their tab stops and draw as blanks. A table configures vim-'listchars'
  // style markers; each marker must occupy exactly one display cell so the
  // column model stays exact.
  editor.set_function("set_tab_width", [app, &engine](sol::object width) {
    return guarded("otter.editor.set_tab_width", false, [&]() {
      engine.require_permission(Permission::editor_control,
                                "otter.editor.set_tab_width");
      if (app == nullptr)
        return warn_false("otter.editor.set_tab_width", "no editor session");
      if (width.get_type() != sol::type::number)
        return warn_false("otter.editor.set_tab_width",
                          "set_tab_width needs a number");
      const double value = width.as<double>();
      const int columns = static_cast<int>(value);
      if (static_cast<double>(columns) != value || columns < 1 || columns > 32)
        return warn_false("otter.editor.set_tab_width",
                          "tab width must be an integer in 1..32");
      app->for_each_pane_view([&](ui::Editor_view &view) {
        view.set_tab_width(static_cast<std::uint32_t>(columns));
      });
      return true;
    });
  });
  record_api_entry(manifest, "editor.set_tab_width", "columns:integer",
                   "boolean");

  editor.set_function("tab_width", [app]() -> int {
    return guarded("otter.editor.tab_width", 0, [&]() -> int {
      if (app == nullptr)
        return 0;
      return static_cast<int>(app->editor_panel().tab_width());
    });
  });
  record_api_entry(manifest, "editor.tab_width", "", "integer");

  // A marker must be one complete UTF-8 code point of width 1: the renderer
  // reserves exactly one cell for it (a tab's run is marker + spaces to the
  // stop; trail/space/eol replace one cell).
  const auto read_marker = [](std::string_view where, sol::object value,
                              std::string *out) -> bool {
    if (value.get_type() == sol::type::lua_nil)
      return true;
    if (value.get_type() == sol::type::boolean && !value.as<bool>())
      return true; // false disables that category
    if (value.get_type() != sol::type::string) {
      log_.warning("{}: marker must be a string", where);
      return false;
    }
    const std::string text = value.as<std::string>();
    std::size_t pos = 0;
    const char32_t cp = editor::next_code_point(text, pos);
    if (text.empty() || pos != text.size() || editor::column_width(cp) != 1) {
      log_.warning("{}: marker must be one display column", where);
      return false;
    }
    *out = text;
    return true;
  };

  editor.set_function("set_whitespace", [app, read_marker,
                                         &engine](sol::object spec) {
    return guarded("otter.editor.set_whitespace", false, [&]() {
      engine.require_permission(Permission::editor_control,
                                "otter.editor.set_whitespace");
      if (app == nullptr)
        return warn_false("otter.editor.set_whitespace", "no editor session");
      ui::Editor_view::Whitespace whitespace;
      if (spec.get_type() == sol::type::boolean) {
        if (spec.as<bool>()) {
          // vim's 'list' look, updated glyphs: tab, trailing spaces and the
          // line end; ordinary spaces stay blank.
          whitespace.tab = "\xE2\x86\x92"; // →
          whitespace.trail = "\xC2\xB7";   // ·
          whitespace.eol = "$";
        }
      } else if (spec.get_type() == sol::type::table) {
        const sol::table table = spec.as<sol::table>();
        for (const auto &entry : table) {
          if (entry.first.get_type() != sol::type::string) {
            return warn_false("otter.editor.set_whitespace",
                              "keys must be strings");
          }
          const std::string key = entry.first.as<std::string>();
          std::string *slot = nullptr;
          if (key == "tab")
            slot = &whitespace.tab;
          else if (key == "trail")
            slot = &whitespace.trail;
          else if (key == "eol")
            slot = &whitespace.eol;
          else if (key == "space")
            slot = &whitespace.space;
          else
            return warn_false("otter.editor.set_whitespace",
                              "unknown key '" + key + "'");
          if (!read_marker("otter.editor.set_whitespace", entry.second, slot))
            return false;
        }
      } else {
        return warn_false("otter.editor.set_whitespace",
                          "set_whitespace needs a boolean or a table");
      }
      app->for_each_pane_view([&](ui::Editor_view &view) {
        view.set_whitespace(std::move(whitespace));
      });
      return true;
    });
  });
  record_api_entry(
      manifest, "editor.set_whitespace",
      "spec:boolean|{tab:string?,trail:string?,eol:string?,space:string?}",
      "boolean");

  editor.set_function("whitespace", [app, &lua]() -> sol::object {
    return guarded("otter.editor.whitespace", sol::make_object(lua, false),
                   [&]() -> sol::object {
                     if (app == nullptr)
                       return sol::make_object(lua, false);
                     const auto &ws = app->editor_panel().whitespace();
                     if (ws.off())
                       return sol::make_object(lua, false);
                     sol::table table = lua.create_table();
                     if (!ws.tab.empty())
                       table["tab"] = ws.tab;
                     if (!ws.trail.empty())
                       table["trail"] = ws.trail;
                     if (!ws.eol.empty())
                       table["eol"] = ws.eol;
                     if (!ws.space.empty())
                       table["space"] = ws.space;
                     return table;
                   });
  });
  record_api_entry(
      manifest, "editor.whitespace", "",
      "false|{tab:string?,trail:string?,eol:string?,space:string?}");
}

} // namespace otter::script
