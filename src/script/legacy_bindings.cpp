#include "script/legacy_bindings.h"

#include "app/app.h"
#include "command/command.h"
#include "key/alias.h"
#include "key/key.h"
#include "keymap/keymap.h"
#include "keymap/state.h"
#include "log/log.h"
#include "platform/uri.h"
#include "script/doc_usertype.h"
#include "script/loader.h"
#include "script/mode_manager.h"
#include "script/script.h"

#include <sol/sol.hpp>

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace otter::script {

const otter::log::Logger Legacy_bindings::log_ = {};

namespace {

// The free helpers log with their own static logger (the class one
// stays on the binder).
const otter::log::Logger log_ = {};

// ------------------------------------------------------------------
// Shared parse/expansion helpers — the one implementation the rest of
// src/script references (the old lua.cpp Binder's helpers, migrated).
// ------------------------------------------------------------------

// Parse adapters for the sol2 boundary: a bad key spec is a Lua error,
// so the throw is confined here (sol2 catches it and reports the script
// error; C++ callers only ever see load's expected).
key::Key must_parse_key(std::string_view s) {
  auto parsed = key::parse_single_key(s);
  if (!parsed)
    throw std::invalid_argument(key::message(parsed.error()));
  return *parsed;
}

key::KeySequence
must_parse_seq(std::string_view s,
               const key::alias::Name_registry *aliases = nullptr) {
  auto parsed = key::parse_seq(s, aliases);
  if (!parsed)
    throw std::invalid_argument(key::message(parsed.error()));
  return std::move(*parsed);
}
} // namespace

// One key-name from a binding-table key (or a plugin `keys` trigger):
// "ctrl-x" is one chord (the dash only means modifiers), aliases expand
// whole, and bare multi-key names split — ["g g"] and [gg] and the
// nested g={g=...} tables preprocess to the same sequence. An <...>
// group glued to a bare run ("<leader>ot") is the plugin keys-trigger
// spelling: the group is one key, the run splits per character.
key::KeySequence expand_key_name(const std::string &name,
                                 const key::alias::Name_registry &aliases) {
  if (name == "leader")
    return {key::leader_key()};
  if (const auto expansion = aliases.resolve(name))
    return *expansion;
  if (name.find(' ') != std::string::npos)
    return must_parse_seq(name, &aliases);
  // An <...> group glued to a bare run ("<leader>ot"): the group is one
  // key, the run splits per character — the plugin `keys` trigger
  // spelling (ruling 16's example).
  if (name.front() == '<' && name.back() != '>') {
    const std::size_t gt = name.find('>');
    if (gt != std::string::npos) {
      key::KeySequence seq;
      seq.push_back(must_parse_key(name.substr(0, gt + 1)));
      for (const char c : name.substr(gt + 1))
        seq.push_back(must_parse_key(std::string(1, c)));
      return seq;
    }
  }
  // bare consecutive keys ("gg", "dj"): every char is one key — a dash
  // would mean a modifier and <...> a special mouse/f-key name, both
  // handled below
  if (name.size() > 1 && name.find('-') == std::string::npos &&
      name.front() != '<') {
    key::KeySequence seq;
    seq.reserve(name.size());
    for (char c : name)
      seq.push_back(must_parse_key(std::string(1, c)));
    return seq;
  }
  return {must_parse_key(name)};
}

namespace {

// The settings a State spec carries; binding-table flattening must skip
// exactly these (a single list — the lockstep duplicate died here).
constexpr std::string_view k_state_settings[] = {
    "display_name", "text_input", "on_text_input", "on_enter", "on_exit"};

bool is_state_setting(std::string_view name) {
  return std::find(std::begin(k_state_settings), std::end(k_state_settings),
                   name) != std::end(k_state_settings);
}

keymap::state::Text_input_policy parse_policy(const std::string &s) {
  if (s == "insert")
    return keymap::state::Text_input_policy::insert;
  if (s == "redirect")
    return keymap::state::Text_input_policy::redirect;
  if (s == "swallow")
    return keymap::state::Text_input_policy::swallow;
  throw std::invalid_argument("text_input must be insert/swallow/redirect");
}

// A Lua callable wrapped so its errors become values. One checked-call
// core serves every hook shape — command handlers, text-input hooks
// (which take the text) — so the error policy cannot drift between them.
command::Result<void> guarded_call(const sol::protected_function &fn,
                                   std::string_view name) {
  const sol::protected_function_result r = fn();
  if (!r.valid()) {
    const sol::error e = r;
    return std::unexpected(command::Error{command::Error_code::handler_failed,
                                          std::string(name), e.what()});
  }
  return {};
}

template <typename... Args>
command::Result<void> guarded_call(const sol::protected_function &fn,
                                   std::string_view name, Args &&...args) {
  const sol::protected_function_result r = fn(std::forward<Args>(args)...);
  if (!r.valid()) {
    const sol::error e = r;
    return std::unexpected(command::Error{command::Error_code::handler_failed,
                                          std::string(name), e.what()});
  }
  return {};
}

command::Handler guarded(std::string name, sol::protected_function void_fn,
                         Owner_stack *owners) {
  // Capture the registering owner NOW (the file/handler that called
  // register is active); re-push it when the command runs.
  std::string owner = owners == nullptr ? std::string{}
                                        : std::string(owners->current());
  return [name = std::move(name), void_fn = std::move(void_fn), owners,
          owner = std::move(owner)]() -> command::Result<void> {
    Plugin_scope scope(owners, owner);
    return guarded_call(void_fn, name);
  };
}

std::function<command::Result<void>(std::string_view)>
guarded_text(std::string name, sol::protected_function text_fn,
             Owner_stack *owners) {
  std::string owner = owners == nullptr ? std::string{}
                                        : std::string(owners->current());
  return [name = std::move(name), text_fn = std::move(text_fn), owners,
          owner = std::move(owner)](
             std::string_view text) -> command::Result<void> {
    Plugin_scope scope(owners, owner);
    return guarded_call(text_fn, name, std::string(text));
  };
}

// Resolve one binding-table VALUE: a command name, a bare function
// (anonymous command) or {fn=..., description=...}.
command::CommandId resolve_command(app::App &app, ScriptEngine &engine,
                                   sol::object value,
                                   const std::string &where) {
  if (value.is<std::string>()) {
    const std::string name = value.as<std::string>();
    const command::Command *cmd = app.commands().find_by_name(name);
    if (!cmd)
      throw std::invalid_argument(where + ": unknown command '" + name + "'");
    return cmd->id;
  }

  command::Command cmd;
  cmd.category = "lua";
  cmd.name = "lua#" + std::to_string(engine.next_anon_command());
  cmd.description = "user command";
  if (value.is<sol::function>()) {
    cmd.handler = guarded(where, value.as<sol::protected_function>(),
                          &engine.owners());
  } else if (value.is<sol::table>()) {
    sol::table t = value.as<sol::table>();
    if (!t["fn"].is<sol::function>())
      throw std::invalid_argument(
          where + ": table values must carry fn = function (a table without "
                  "fn is a key prefix)");
    cmd.handler =
        guarded(where, t.get<sol::protected_function>("fn"), &engine.owners());
    if (t["description"].is<std::string>())
      cmd.description = t.get<std::string>("description");
    if (t["visible_in_mx"].is<bool>())
      cmd.visible_in_mx = t.get<bool>("visible_in_mx");
  } else {
    throw std::invalid_argument(
        where + ": value must be a command name, function or {fn=...}");
  }
  auto added = app.commands().register_command(std::move(cmd));
  if (!added)
    throw std::invalid_argument(command::message(added.error()));
  return *added;
}

// Walk a binding table (design 11.1/11.2): nested tables continue the
// prefix, "_self" binds the prefix node itself, false unbinds.
void flatten(app::App &app, ScriptEngine &engine, sol::table table,
             key::KeySequence &prefix, keymap::Keymap &km) {
  for (auto &[k, value] : table) {
    if (!k.is<std::string>())
      throw std::invalid_argument(
          "binding table keys must be strings (key names)");
    const std::string name = k.as<std::string>();

    if (name == "_self") {
      auto bound = km.bind(prefix, resolve_command(app, engine, value, name));
      if (!bound)
        throw std::invalid_argument(keymap::message(bound.error()));
      continue;
    }

    const key::KeySequence expansion = expand_key_name(name, engine.aliases());
    prefix.insert(prefix.end(), expansion.begin(), expansion.end());

    if (value.is<bool>()) {
      if (!value.as<bool>())
        km.unbind(prefix);
    } else if (value.is<sol::table>() &&
               !value.as<sol::table>()["fn"].is<sol::function>()) {
      flatten(app, engine, value.as<sol::table>(), prefix, km);
    } else {
      auto bound = km.bind(prefix, resolve_command(app, engine, value, name));
      if (!bound)
        throw std::invalid_argument(keymap::message(bound.error()));
    }

    prefix.resize(prefix.size() - expansion.size());
  }
}

// ------------------------------------------------------------------
// otter.state.define / otter.state.keys — the state spec classifier
// (settings vs bindings, one list).
// ------------------------------------------------------------------

void bind_state_spec(app::App &app, ScriptEngine &engine,
                     const std::string &name, sol::table spec);

void define_state(app::App &app, ScriptEngine &engine, const std::string &name,
                  sol::table spec) {
  keymap::state::State st;
  st.name = name;
  st.display_name = name;
  st.text_input_policy = keymap::state::Text_input_policy::swallow;

  if (spec["display_name"].is<std::string>())
    st.display_name = spec.get<std::string>("display_name");
  if (spec["text_input"].is<std::string>())
    st.text_input_policy = parse_policy(spec.get<std::string>("text_input"));
  if (st.text_input_policy == keymap::state::Text_input_policy::redirect &&
      !spec["on_text_input"].is<sol::function>())
    throw std::invalid_argument("redirect states must provide on_text_input");
  if (spec["on_text_input"].is<sol::function>())
    st.on_text_input =
        guarded_text(name + ".on_text_input",
                     spec.get<sol::protected_function>("on_text_input"),
                     &engine.owners());
  if (spec["on_enter"].is<sol::function>())
    st.on_enter = guarded(name + ".on_enter",
                          spec.get<sol::protected_function>("on_enter"),
                          &engine.owners());
  if (spec["on_exit"].is<sol::function>())
    st.on_exit = guarded(name + ".on_exit",
                         spec.get<sol::protected_function>("on_exit"),
                         &engine.owners());

  const bool exists = app.states().find(name) != nullptr;
  auto added = app.states().register_state(std::move(st), exists);
  if (!added)
    throw std::invalid_argument(keymap::state::message(added.error()));
  bind_state_spec(app, engine, name, spec);
}

// A state spec mixes settings (the k_state_settings list) with
// bindings; strip the former, bind the rest — one list, one classifier.
void bind_state_spec(app::App &app, ScriptEngine &engine,
                     const std::string &name, sol::table spec) {
  auto *st = app.states().find(name);
  if (!st)
    throw std::invalid_argument("unknown state '" + name + "'");
  // the settings list IS the reserved-name list: erase then flatten,
  // so the classifier and the reserved knowledge live exactly once
  for (const std::string_view setting : k_state_settings)
    spec.set(std::string(setting), sol::lua_nil);
  key::KeySequence prefix;
  flatten(app, engine, spec, prefix, st->keymap);
}

// ------------------------------------------------------------------
// otter.mode.define — the A4 binding (spec §3): fills a ModeDef from
// the spec table, flattening spec.keys into the mode's own key layer
// with the same expand_key_name/flatten helpers the base keymap uses.
// ------------------------------------------------------------------

void define_mode(ScriptEngine &engine, const std::string &name,
                 sol::table spec) {
  ModeDef def;
  def.name = name;
  def.owner = std::string(engine.current_owner());
  if (spec.get_or("type", std::string("major")) == "minor")
    def.type = ModeDef::Type::minor;

  if (sol::object exts = spec["extensions"]; exts.is<sol::table>()) {
    for (const auto &entry : exts.as<sol::table>()) {
      if (entry.second.is<std::string>())
        def.extensions.push_back(entry.second.as<std::string>());
    }
  }

  if (sol::object reqs = spec["requires"]; reqs.is<sol::table>()) {
    for (const auto &entry : reqs.as<sol::table>()) {
      if (entry.second.is<std::string>())
        def.requires_.push_back(entry.second.as<std::string>());
    }
  }

  if (sol::object keys = spec["keys"]; keys.is<sol::table>()) {
    // The mode's own key layer: the same flattening rules as the base
    // keymap, bound in registration order. Requires an App (the values
    // resolve against the command registry); legacy tables throw a
    // script error without one.
    app::App *app = engine.app();
    if (app == nullptr)
      throw std::invalid_argument("mode keys need an editor session");
    key::KeySequence prefix;
    flatten(*app, engine, keys.as<sol::table>(), prefix, def.mode_keymap());
  }
  if (spec["auto_enable"].is<sol::function>()) {
    ScriptEngine *eng = &engine;
    sol::protected_function fn =
        spec.get<sol::protected_function>("auto_enable");
    def.auto_enable = [eng, fn](const document::Document &doc) -> bool {
      sol::state_view view(eng->lua_state()->raw());
      sol::object handle = sol::make_object(
          view, Doc_handle{eng, const_cast<document::Document *>(&doc)});
      const sol::protected_function_result r = fn(handle);
      if (!r.valid()) {
        const sol::error e = r;
        log_.warning("mode auto_enable failed: {}", e.what());
        return false;
      }
      return r.get_type(0) == sol::type::boolean && r.get<bool>(0);
    };
  }
  if (spec["setup"].is<sol::function>())
    def.setup = spec.get<sol::protected_function>("setup");
  if (spec["teardown"].is<sol::function>())
    def.teardown = spec.get<sol::protected_function>("teardown");
  if (spec["enable_fn"].is<sol::function>())
    def.enable_fn = spec.get<sol::protected_function>("enable_fn");
  if (spec["disable_fn"].is<sol::function>())
    def.disable_fn = spec.get<sol::protected_function>("disable_fn");
  engine.mode_manager()->register_mode(std::move(def));
}

} // namespace

// The one shared flatten entry point for binders outside this file
// (otter.panel.bind installs into a panel key layer). The anonymous-namespace
// `flatten` above stays the implementation; the empty prefix starts a fresh
// (non-nested) table. The single-row {seq=..., command=...} form that
// otter.keymap.bind also accepts is handled here: `flatten` would read those
// fields as key names.
void flatten_bindings(app::App &app, ScriptEngine &engine, sol::table table,
                      keymap::Keymap &km) {
  if (table["seq"].valid() && table["command"].valid()) {
    auto bound = km.bind(
        must_parse_seq(table.get<std::string>("seq"), &engine.aliases()),
        resolve_command(app, engine, table["command"], "bind"));
    if (!bound)
      throw std::invalid_argument(keymap::message(bound.error()));
    return;
  }
  key::KeySequence prefix;
  flatten(app, engine, table, prefix, km);
}

// ------------------------------------------------------------------
// The binder pass: one Legacy_bindings call binds the legacy otter.*
// tables. Closures capture the engine (by pointer), the App pointer
// (stable for the engine's lifetime) and the manifest vector — never
// the binder itself (it dies when bind_all returns).
// ------------------------------------------------------------------

} // namespace otter::script

namespace otter::script {

Legacy_bindings::Legacy_bindings(ScriptEngine &engine,
                                 std::vector<ApiEntry> *manifest)
    : engine_(engine), manifest_(manifest) {}

void Legacy_bindings::bind_all(sol::state &lua) {
  ScriptEngine &engine = engine_;
  std::vector<ApiEntry> *manifest = manifest_;
  app::App *app = engine.app();

  sol::table otter = lua["otter"].get_or_create<sol::table>();

  // otter.key
  sol::table k = otter["key"].get_or_create<sol::table>();
  k.set_function("alias", [&engine](const std::string &name,
                                    const std::string &expansion,
                                    sol::object opts) {
    engine.require_permission(Permission::ui_control, "otter.key.alias");
    const bool force = opts.is<sol::table>() &&
                       opts.as<sol::table>().get_or("override", false);
    auto added = engine.aliases().alias(name, expansion, force);
    if (!added)
      throw std::invalid_argument(key::alias::message(added.error()));
  });
  record_api_entry(manifest, "key.alias",
                   "name:string, expansion:string, {override?}=", "");

  k.set_function("unalias", [&engine](const std::string &name) {
    engine.require_permission(Permission::ui_control, "otter.key.unalias");
    engine.aliases().unalias(name);
  });
  record_api_entry(manifest, "key.unalias", "name:string", "");

  k.set_function("aliases",
                 [view = sol::state_view(lua.lua_state()), &engine]() mutable {
                   sol::table out = view.create_table();
                   for (const auto &[name, seq] : engine.aliases().list())
                     out[name] = key::format_seq(seq);
                   return out;
                 });
  record_api_entry(manifest, "key.aliases", "", "table");

  k.set_function("set_leader", [&engine](const std::string &name) {
    engine.require_permission(Permission::ui_control,
                              "otter.key.set_leader");
    key::set_leader(must_parse_key(name));
  });
  record_api_entry(manifest, "key.set_leader", "key:string", "");

  k.set_function("leader", [] { return key::format_key(key::leader_key()); });
  record_api_entry(manifest, "key.leader", "", "string");

  k.set_function("parse", [view = sol::state_view(lua.lua_state()),
                           &engine](const std::string &s) mutable {
    sol::table out = view.create_table();
    for (const key::Key &key : must_parse_seq(s, &engine.aliases()))
      out.add(key::format_key(key));
    return out;
  });
  record_api_entry(manifest, "key.parse", "seq:string", "table");
  k.set_function("format", [](const std::string &s) {
    return key::format_key(must_parse_key(s));
  });
  record_api_entry(manifest, "key.format", "key:string", "string");
  k.set_function("format_seq", [](const std::string &s) {
    return key::format_seq(must_parse_seq(s));
  });
  record_api_entry(manifest, "key.format_seq", "seq:string", "string");

  // otter.keymap (the always-on base layer). Every entry needs the App
  // (commands registry + base keymap); without one the legacy surface
  // degrades to script errors.
  sol::table km = otter["keymap"].get_or_create<sol::table>();
  km.set_function("bind", [app, &engine](sol::object a, sol::object b) {
    engine.require_permission(Permission::ui_control, "otter.keymap.bind");
    if (app == nullptr)
      throw std::invalid_argument("otter.keymap needs an editor session");
    if (a.is<std::string>() && b.is<std::string>()) {
      // string form: bind("ctrl-x ctrl-s", "command")
      auto bound = app->base_keymap().bind(
          must_parse_seq(a.as<std::string>(), &engine.aliases()),
          resolve_command(*app, engine, b, "bind"));
      if (!bound)
        throw std::invalid_argument(keymap::message(bound.error()));
      return;
    }
    if (!a.is<sol::table>())
      throw std::invalid_argument(
          "bind takes ('seq', 'command') or a binding table");
    sol::table t = a.as<sol::table>();
    if (t["seq"].valid() && t["command"].valid()) {
      auto bound = app->base_keymap().bind(
          must_parse_seq(t.get<std::string>("seq"), &engine.aliases()),
          resolve_command(*app, engine, t["command"], "bind"));
      if (!bound)
        throw std::invalid_argument(keymap::message(bound.error()));
      return;
    }
    key::KeySequence prefix;
    flatten(*app, engine, t, prefix, app->base_keymap());
  });
  record_api_entry(manifest, "keymap.bind",
                   "seq:string|table, command:(string|function|{fn:function,"
                   "description?:string,visible_in_mx?:boolean})?",
                   "");
  km.set_function("unbind", [app, &engine](const std::string &s) {
    engine.require_permission(Permission::ui_control, "otter.keymap.unbind");
    if (app == nullptr)
      return; // nothing to unbind without a session
    try {
      app->base_keymap().unbind(must_parse_seq(s, &engine.aliases()));
    } catch (const std::exception &) {
      // unbinding something unparseable is a no-op, not an error
    }
  });
  record_api_entry(manifest, "keymap.unbind", "seq:string", "");
  km.set_function("clear", [app, &engine]() {
    engine.require_permission(Permission::ui_control, "otter.keymap.clear");
    if (app == nullptr)
      return;
    app->base_keymap().clear();
  });
  record_api_entry(manifest, "keymap.clear", "", "");
  km.set_function("lookup",
                  [view = sol::state_view(lua.lua_state()), app,
                   &engine](const std::string &s) -> sol::object {
                    if (app == nullptr)
                      return sol::make_object(view, sol::lua_nil);
                    try {
                      const auto id = app->base_keymap().lookup(
                          must_parse_seq(s, &engine.aliases()));
                      if (!id)
                        return sol::make_object(view, sol::lua_nil);
                      return sol::make_object(view, *id);
                    } catch (const std::exception &) {
                      return sol::make_object(
                          view, sol::lua_nil); // bad key spec = no binding
                    }
                  });
  record_api_entry(manifest, "keymap.lookup", "seq:string", "id|nil");
  km.set_function(
      "bindings", [view = sol::state_view(lua.lua_state()), app]() mutable {
        sol::table out = view.create_table();
        if (app != nullptr) {
          for (const auto &[seq, id] : app->base_keymap().list_bindings()) {
            const command::Command *cmd = app->commands().get(id);
            out[key::format_seq(seq)] = cmd ? cmd->name : "?";
          }
        }
        return out;
      });
  record_api_entry(manifest, "keymap.bindings", "", "table");
  km.set_function("set_which_key", [app, &engine](bool enabled, sol::object delay) {
    engine.require_permission(Permission::ui_control,
                              "otter.keymap.set_which_key");
    if (app == nullptr)
      return;
    app->set_which_key(
        enabled, delay.is<std::uint32_t>() ? delay.as<std::uint32_t>() : 300);
  });
  record_api_entry(manifest, "keymap.set_which_key",
                   "enabled:boolean, delay?:integer", "");

  // otter.state
  sol::table st = otter["state"].get_or_create<sol::table>();
  st.set_function(
      "define", [app, &engine](const std::string &name, sol::table spec) {
        engine.require_permission(Permission::ui_control, "otter.state.define");
        if (app == nullptr)
          throw std::invalid_argument("otter.state needs an editor session");
        define_state(*app, engine, name, spec);
      });
  record_api_entry(manifest, "state.define", "name:string, spec:table", "");
  st.set_function("switch", [app, &engine](sol::object name) {
    engine.require_permission(Permission::ui_control, "otter.state.switch");
    if (app == nullptr)
      throw std::invalid_argument("otter.state needs an editor session");
    if (name.is<std::string>()) {
      auto switched = app->states().switch_to(name.as<std::string>());
      if (!switched)
        throw std::invalid_argument(keymap::state::message(switched.error()));
    } else {
      auto left = app->states().switch_to_none();
      if (!left)
        throw std::invalid_argument(keymap::state::message(left.error()));
    }
  });
  record_api_entry(manifest, "state.switch", "name:string|nil", "");
  st.set_function("remove", [app, &engine](const std::string &name) {
    engine.require_permission(Permission::ui_control, "otter.state.remove");
    if (app == nullptr)
      return;
    app->states().unregister_state(name);
  });
  record_api_entry(manifest, "state.remove", "name:string", "");

  st.set_function(
      "current",
      [view = sol::state_view(lua.lua_state()), app]() -> sol::object {
        if (app == nullptr)
          return sol::make_object(view, sol::lua_nil);
        const keymap::state::State *cur = app->states().active();
        return cur ? sol::make_object(view, cur->name)
                   : sol::make_object(view, sol::lua_nil);
      });
  record_api_entry(manifest, "state.current", "", "name|nil");
  st.set_function("list",
                  [view = sol::state_view(lua.lua_state()), app]() mutable {
                    sol::table out = view.create_table();
                    if (app != nullptr)
                      for (const std::string &n : app->states().names())
                        out.add(n);
                    return out;
                  });
  record_api_entry(manifest, "state.list", "", "table");

  st.set_function(
      "keys", [app, &engine](const std::string &name, sol::table spec) {
        engine.require_permission(Permission::ui_control, "otter.state.keys");
        if (app == nullptr)
          throw std::invalid_argument("otter.state needs an editor session");
        bind_state_spec(*app, engine, name, spec);
      });
  record_api_entry(manifest, "state.keys", "name:string, spec:table", "");
  st.set_function(
      "unbind", [app, &engine](const std::string &name, const std::string &s) {
        engine.require_permission(Permission::ui_control, "otter.state.unbind");
        if (app == nullptr)
          throw std::invalid_argument("otter.state needs an editor session");
        auto *state = app->states().find(name);
        if (!state)
          throw std::invalid_argument("unbind: unknown state '" + name + "'");
        state->keymap.unbind(must_parse_seq(s, &engine.aliases()));
      });
  record_api_entry(manifest, "state.unbind", "name:string, seq:string", "");

  // otter.command — register/unregister/find_by_name/execute/list. The execute
  // miss point is the cmd trigger's evaluation (ruling 16): an unknown
  // name checks the pending table, loads the declaring plugin, and
  // retries the lookup once.
  sol::table c = otter["command"].get_or_create<sol::table>();
  c.set_function("register", [app, &engine](const std::string &name,
                                            sol::table t) {
    if (app == nullptr)
      throw std::invalid_argument("otter.command needs an editor session");
    if (!t["handler"].is<sol::function>())
      throw std::invalid_argument("register: handler = function required");
    command::Command cmd;
    cmd.name = name;
    cmd.category = "lua";
    cmd.handler = guarded(name, t.get<sol::protected_function>("handler"),
                          &engine.owners());
    if (t["description"].is<std::string>())
      cmd.description = t.get<std::string>("description");
    if (t["category"].is<std::string>())
      cmd.category = t.get<std::string>("category");
    if (t["visible_in_mx"].is<bool>())
      cmd.visible_in_mx = t.get<bool>("visible_in_mx");
    if (t["visible_in_which_key"].is<bool>())
      cmd.visible_in_which_key = t.get<bool>("visible_in_which_key");
    const bool override_existing =
        t.get_or("override", false) && app->commands().find_by_name(name);
    auto added =
        app->commands().register_command(std::move(cmd), override_existing);
    if (!added)
      throw std::invalid_argument(command::message(added.error()));
  });
  record_api_entry(manifest, "command.register", "name:string, spec:table", "");

  c.set_function("unregister", [app](sol::object name_or_id) {
    if (app == nullptr)
      return;
    command::CommandId id = 0;
    if (name_or_id.is<std::string>()) {
      const command::Command *cmd =
          app->commands().find_by_name(name_or_id.as<std::string>());
      if (!cmd)
        return; // unknown name: a quiet no-op
      id = cmd->id;
    } else if (name_or_id.is<command::CommandId>()) {
      id = name_or_id.as<command::CommandId>();
    } else {
      return;
    }
    // spec 14.6 (注销时自动清理): the id leaves every keymap before it
    // leaves the registry — base plus every registered state.
    app->base_keymap().remove_command(id);
    for (const std::string &n : app->states().names())
      if (auto *st = app->states().find(n))
        st->keymap.remove_command(id);
    app->commands().unregister_command(id);
  });
  record_api_entry(manifest, "command.unregister", "name_or_id:string|integer",
                   "");
  c.set_function("find_by_name",
                 [view = sol::state_view(lua.lua_state()),
                  app](const std::string &name) -> sol::object {
                   if (app == nullptr)
                     return sol::make_object(view, sol::lua_nil);
                   const command::Command *cmd =
                       app->commands().find_by_name(name);
                   return cmd ? sol::make_object(view, cmd->id)
                              : sol::make_object(view, sol::lua_nil);
                 });
  record_api_entry(manifest, "command.find_by_name", "name:string", "id|nil");

  c.set_function("execute", [view = sol::state_view(lua.lua_state()), app,
                             &engine](sol::object name_or_id) {
    if (app == nullptr)
      throw std::invalid_argument("otter.command needs an editor session");
    command::CommandId id = 0;
    if (name_or_id.is<std::string>()) {
      const std::string name = name_or_id.as<std::string>();
      const command::Command *cmd = app->commands().find_by_name(name);
      if (!cmd) {
        // The cmd trigger's evaluation point (ruling 16): a pending
        // plugin declares the command — load it, retry the lookup once.
        if (engine.loader() != nullptr &&
            engine.loader()->note_cmd_trigger(name)) {
          engine.loader()->drain();
          cmd = app->commands().find_by_name(name);
        }
        if (!cmd)
          return false;
      }
      id = cmd->id;
    } else {
      id = name_or_id.as<command::CommandId>();
    }
    return app->commands()
        .execute(id)
        .has_value(); // Lua's contract stays boolean
  });
  record_api_entry(manifest, "command.execute", "name_or_id:string|integer",
                   "boolean");

  c.set_function("list",
                 [view = sol::state_view(lua.lua_state()), app]() mutable {
                   sol::table out = view.create_table();
                   if (app != nullptr) {
                     for (const auto *cmd : app->commands().list_for_mx()) {
                       sol::table e = view.create_table();
                       e["name"] = cmd->name;
                       e["description"] = cmd->description;
                       e["category"] = cmd->category;
                       out.add(e);
                     }
                   }
                   return out;
                 });
  record_api_entry(manifest, "command.list", "", "table");

  // otter.mode.define — the mode registration binding (spec §3): fills a
  // ModeDef from the spec table, flattening spec.keys into the mode's
  // own key layer with the shared expansion helpers.
  sol::table mode = otter["mode"].get_or_create<sol::table>();
  mode.set_function("define",
                    [&engine](const std::string &name, sol::table spec) {
                      if (sol::object keys = spec["keys"];
                          keys.is<sol::table>())
                        engine.require_permission(Permission::ui_control,
                                                  "otter.mode.define");
                      define_mode(engine, name, spec);
                    });
  record_api_entry(manifest, "mode.define", "name:string, spec:table", "");

  // otter.plugin — the loader's escape hatches.
  sol::table plugin = otter["plugin"].get_or_create<sol::table>();
  plugin.set_function("load", [&engine](const std::string &name) {
    ScriptLoader *loader = engine.loader();
    return loader != nullptr ? loader->request_load(name) : false;
  });
  record_api_entry(manifest, "plugin.load", "name:string", "boolean");
  plugin.set_function("define", [&engine](const sol::table &spec) {
    ScriptLoader *loader = engine.loader();
    if (loader != nullptr)
      loader->handle_define(spec);
  });
  record_api_entry(manifest, "plugin.define", "spec:table", "");

  // otter.mx
  sol::table mx = otter["mx"].get_or_create<sol::table>();
  mx.set_function("set_filter", [view = sol::state_view(lua.lua_state()),
                                 app, &engine](sol::function fn) {
    if (app == nullptr)
      throw std::invalid_argument("otter.mx needs an editor session");
    sol::protected_function f = fn;
    const std::string owner = std::string(engine.current_owner());
    app->set_mx_filter(
        [f, view, &engine, owner](const std::string &query,
                                  std::vector<const command::Command *> all)
            mutable -> std::vector<const command::Command *> {
          Plugin_scope scope(&engine.owners(), owner);
          sol::table in = view.create_table();
          for (const command::Command *cmd : all)
            in.add(cmd);
          const sol::protected_function_result r = f(query, in);
          if (!r.valid())
            return all; // a broken filter falls back to the default search
          if (r.get_type() != sol::type::table)
            return all; // a non-table result cannot filter: default search
          const sol::table out = r;
          std::vector<const command::Command *> filtered;
          for (std::size_t i = 1; i <= out.size(); ++i) {
            const sol::object o = out.get<sol::object>(i);
            if (o.is<const command::Command *>())
              filtered.push_back(o.as<const command::Command *>());
          }
          return filtered; // an empty table means "nothing matches"
        });
  });
  record_api_entry(manifest, "mx.set_filter", "filter:function", "");
  mx.set_function("set_max_visible", [app](std::size_t n) {
    if (app == nullptr)
      return;
    app->set_mx_max_visible(n);
  });
  record_api_entry(manifest, "mx.set_max_visible", "count:integer", "");

  // otter.lsp: server registration and diagnostics for scripts.
  sol::table lsp_api = otter["lsp"].get_or_create<sol::table>();
  lsp_api.set_function(
      "register_server", [app, &engine](const std::string &name,
                                        sol::table spec) {
        engine.require_permission(Permission::process_spawn,
                                  "otter.lsp.register_server");
        if (app == nullptr)
          throw std::invalid_argument("otter.lsp needs an editor session");
        const std::string language_id = spec.get_or("language_id", name);
        const std::string command = spec.get_or("command", name);
        // The four list fields share one shape: a Lua array of strings.
        const auto read_string_vector =
            [&](const char *key) -> std::vector<std::string> {
          std::vector<std::string> out;
          if (sol::object table = spec[key]; table.is<sol::table>()) {
            for (const auto &entry : table.as<sol::table>()) {
              const sol::object value = entry.second;
              if (value.is<std::string>())
                out.push_back(value.as<std::string>());
            }
          }
          return out;
        };
        std::vector<std::string> extensions = read_string_vector("extensions");
        std::vector<std::string> args = read_string_vector("args");
        // Exact basenames claim a file ahead of a generic extension match:
        // xmake.lua can run its own Lua server config beside ".lua".
        std::vector<std::string> filenames = read_string_vector("filenames");
        // Glob patterns claim a whole subtree ("xmake/**"); a bare pattern
        // matches the basename. Both are case-insensitive.
        std::vector<std::string> patterns = read_string_vector("patterns");
        app->lsp().register_server(
            name, language_id, std::move(extensions), std::move(filenames),
            command, lsp::LspManager::Args_source{std::move(args)},
            lsp::LspManager::Args_source{}, std::move(patterns));
      });
  record_api_entry(manifest, "lsp.register_server", "name:string, spec:table",
                   "");
  lsp_api.set_function("client_for",
                       [view = sol::state_view(lua.lua_state()),
                        app](const std::string &path) -> sol::object {
                         if (app == nullptr)
                           return sol::make_object(view, sol::lua_nil);
                         const std::string server =
                             app->lsp().server_for_path(path);
                         if (server.empty())
                           return sol::make_object(view, sol::lua_nil);
                         return sol::make_object(view, server);
                       });
  record_api_entry(manifest, "lsp.client_for", "path:string", "server|nil");
  lsp_api.set_function("diagnostics", [view = sol::state_view(lua.lua_state()),
                                       app](const std::string &path) {
    if (app == nullptr)
      throw std::invalid_argument("otter.lsp needs an editor session");
    return diagnostics_table(*app, view, platform::path_to_uri(path));
  });
  record_api_entry(manifest, "lsp.diagnostics", "path:string", "table");
  lsp_api.set_function("error_count",
                       [app](const std::string &path) -> std::size_t {
                         if (app == nullptr)
                           return 0u;
                         return app->lsp().diagnostics().error_count(
                             platform::path_to_uri(path));
                       });
  record_api_entry(manifest, "lsp.error_count", "path:string", "integer");
  lsp_api.set_function("warning_count",
                       [app](const std::string &path) -> std::size_t {
                         if (app == nullptr)
                           return 0u;
                         return app->lsp().diagnostics().warning_count(
                             platform::path_to_uri(path));
                       });
  record_api_entry(manifest, "lsp.warning_count", "path:string", "integer");
  // Editing features. Fire-and-forget: the response lands through the same
  // latch/landing pipeline a keypress uses, so there is no return value.
  lsp_api.set_function("rename", [app, &engine](const std::string &new_name) {
    engine.require_permission(Permission::document_write, "otter.lsp.rename");
    if (app == nullptr)
      throw std::invalid_argument("otter.lsp needs an editor session");
    app->lsp_rename_named(new_name);
  });
  record_api_entry(manifest, "lsp.rename", "new_name:string", "");
  lsp_api.set_function("format", [app, &engine] {
    engine.require_permission(Permission::document_write, "otter.lsp.format");
    if (app == nullptr)
      throw std::invalid_argument("otter.lsp needs an editor session");
    app->lsp_format_selection_or_document();
  });
  record_api_entry(manifest, "lsp.format", "", "");
  lsp_api.set_function("code_action", [app, &engine] {
    engine.require_permission(Permission::document_write,
                              "otter.lsp.code_action");
    if (app == nullptr)
      throw std::invalid_argument("otter.lsp needs an editor session");
    app->lsp_code_actions();
  });
  record_api_entry(manifest, "lsp.code_action", "", "");
  lsp_api.set_function("signature_help", [app] {
    if (app == nullptr)
      throw std::invalid_argument("otter.lsp needs an editor session");
    app->lsp_signature_help();
  });
  record_api_entry(manifest, "lsp.signature_help", "", "");

  // otter.macro: record raw key/text input, replay by name.
  sol::table macro_api = otter["macro"].get_or_create<sol::table>();
  macro_api.set_function("start_recording", [app](const std::string &name) {
    if (app == nullptr)
      throw std::invalid_argument("otter.macro needs an editor session");
    app->macro_start_recording(name);
  });
  record_api_entry(manifest, "macro.start_recording", "name:string", "");
  macro_api.set_function("stop_recording", [app] {
    if (app == nullptr)
      throw std::invalid_argument("otter.macro needs an editor session");
    app->macro_stop_recording();
  });
  record_api_entry(manifest, "macro.stop_recording", "", "");
  macro_api.set_function("play", [app](const std::string &name,
                                       long long repeat) {
    if (app == nullptr)
      throw std::invalid_argument("otter.macro needs an editor session");
    // Lua numbers arrive signed; a negative/zero count means once.
    return app->macro_play(name,
                           static_cast<std::size_t>(repeat > 0 ? repeat : 1));
  });
  record_api_entry(manifest, "macro.play", "name:string, repeat:integer",
                   "boolean");
  macro_api.set_function("list", [&lua, app] {
    sol::table out = sol::state_view(lua.lua_state()).create_table();
    if (app == nullptr)
      return out;
    int index = 1;
    for (std::string &name : app->macro_names())
      out[index++] = std::move(name);
    return out;
  });
  record_api_entry(manifest, "macro.list", "", "table");
  macro_api.set_function("clear", [app] {
    if (app == nullptr)
      throw std::invalid_argument("otter.macro needs an editor session");
    app->macro_clear();
  });
  record_api_entry(manifest, "macro.clear", "", "");
  macro_api.set_function("is_recording", [app] -> bool {
    return app != nullptr && app->macro_recording();
  });
  record_api_entry(manifest, "macro.is_recording", "", "boolean");

  // otter.prompt.ask(title, on_submit[, opts]) -> boolean. Wrong types
  // raise; a missing session warns and answers false. The callbacks stay
  // protected functions owned by this closure (never a state_view, the L1
  // reload lesson): opts = { initial = string, on_cancel = function }.
  sol::table prompt_api = otter["prompt"].get_or_create<sol::table>();
  prompt_api.set_function(
      "ask",
      [app, &engine](sol::object title_obj, sol::object submit_obj,
                     sol::object opts_obj) -> bool {
        engine.require_permission(Permission::ui_control,
                                  "otter.prompt.ask");
        if (title_obj.get_type() != sol::type::string)
          throw std::invalid_argument(
              "otter.prompt.ask: title must be a string");
        if (submit_obj.get_type() != sol::type::function)
          throw std::invalid_argument(
              "otter.prompt.ask: on_submit must be a function");
        std::string initial;
        std::function<void()> on_cancel;
        const std::string owner = std::string(engine.current_owner());
        if (opts_obj.valid() && opts_obj.get_type() != sol::type::lua_nil) {
          if (opts_obj.get_type() != sol::type::table)
            throw std::invalid_argument(
                "otter.prompt.ask: opts must be a table");
          sol::table opts = opts_obj.as<sol::table>();
          sol::object initial_obj = opts["initial"];
          if (initial_obj.valid() &&
              initial_obj.get_type() != sol::type::lua_nil) {
            if (initial_obj.get_type() != sol::type::string)
              throw std::invalid_argument(
                  "otter.prompt.ask: initial must be a string");
            initial = initial_obj.as<std::string>();
          }
          sol::object cancel_obj = opts["on_cancel"];
          if (cancel_obj.valid() && cancel_obj.get_type() != sol::type::lua_nil) {
            if (cancel_obj.get_type() != sol::type::function)
              throw std::invalid_argument(
                  "otter.prompt.ask: on_cancel must be a function");
            sol::protected_function cancel =
                cancel_obj.as<sol::protected_function>();
            on_cancel = [cancel = std::move(cancel), &engine,
                         owner]() mutable {
              Plugin_scope scope(&engine.owners(), owner);
              const sol::protected_function_result r = cancel();
              if (!r.valid()) {
                const sol::error e = r;
                log_.warning("otter.prompt.ask: on_cancel failed: {}",
                             e.what());
              }
            };
          }
        }
        if (app == nullptr) {
          log_.warning("otter.prompt.ask: no editor session");
          return false;
        }
        std::string title = title_obj.as<std::string>();
        sol::protected_function on_submit =
            submit_obj.as<sol::protected_function>();
        return app->open_text_prompt(
            std::move(title), std::move(initial),
            [submit = std::move(on_submit), &engine,
             owner](const std::string &text) mutable {
              Plugin_scope scope(&engine.owners(), owner);
              const sol::protected_function_result r = submit(text);
              if (!r.valid()) {
                const sol::error e = r;
                log_.warning("otter.prompt.ask: on_submit failed: {}",
                             e.what());
              }
            },
            std::move(on_cancel));
      });
  record_api_entry(manifest, "prompt.ask",
                   "title:string, on_submit:function, opts?:table", "boolean");

  // otter.event — soft-forwarded to the hooks registry (ruling 4):
  // on(name, fn) = hooks.add({name, ""}, fn); off(name) = clear(name).
  // The events map of the old Binder died here.
  sol::table event = otter["event"].get_or_create<sol::table>();
  event.set_function("on", [&engine](const std::string &name,
                                     sol::protected_function handler) {
    engine.hooks().add({name, std::string{}}, std::move(handler),
                       std::string(engine.current_owner()));
  });
  record_api_entry(manifest, "event.on", "name:string, fn:function", "");
  event.set_function("off", [&engine](const std::string &name) {
    engine.hooks().clear(name);
  });
  record_api_entry(manifest, "event.off", "name:string", "");

  // The diagnostics hook: LSP pushes on_diagnostics_changed through
  // emit_hook (the same (uri, diagnostics) payload the old events map
  // delivered) so event.on handlers keep their arguments and `on`
  // triggers still evaluate (ruling 16).
  if (app != nullptr) {
    app->lsp().set_diagnostics_callback([app, &engine](const std::string &uri) {
      sol::state_view view(engine.lua_state()->raw());
      engine.emit_hook("on_diagnostics_changed", std::span<const std::string>{},
                       uri, diagnostics_table(*app, view, uri));
    });
  }
}

sol::table diagnostics_table(app::App &app, sol::state_view lua,
                             const std::string &uri) {
  sol::table out = lua.create_table();
  int index = 1;
  for (const lsp::Diagnostic *diagnostic :
       app.lsp().diagnostics().query(uri, 0, static_cast<std::size_t>(-1))) {
    sol::table entry = lua.create_table();
    entry["start"] = diagnostic->start_byte;
    entry["end"] = diagnostic->end_byte;
    entry["severity"] = static_cast<int>(diagnostic->severity);
    entry["message"] = diagnostic->message;
    entry["source"] = diagnostic->source;
    out[index++] = entry;
  }
  return out;
}

} // namespace otter::script
