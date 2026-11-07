#include "lua/lua.h"

#include "app/app.h"
#include "command/command.h"
#include "key/alias.h"
#include "keymap/keymap.h"
#include "keymap/state.h"
#include "platform/uri.h"

#include <sol/sol.hpp>

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace otter::lua {

using command::CommandId;
using keymap::Keymap;

std::string message(const Error &error) {
  if (error.rollback.empty())
    return error.detail;
  return error.detail + "\nrollback: " + error.rollback;
}

namespace {

// Parse adapters for the sol2 boundary: a bad key spec is a Lua error, so
// the throw is confined here (sol2 catches it and reports the script
// error; C++ callers only ever see Config::load's expected).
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

// One key-name from a binding-table key. The table KEY carries the same
// expressive power as the string form: "ctrl-x" is one chord (the dash
// only means modifiers), while bare multi-key names split — ["g g"] and
// [gg] and nested g={g=...} all preprocess to the same sequence.
key::KeySequence expand_key_name(const std::string &name,
                                 const key::alias::Name_registry &aliases) {
  if (name == "leader")
    return {key::leader_key()};
  if (const auto expansion = aliases.resolve(name))
    return *expansion;
  if (name.find(' ') != std::string::npos)
    return must_parse_seq(name, &aliases);
  // bare consecutive keys ("gg", "dj"): every char is one key — a dash
  // would mean a modifier and <...> a special name, both handled below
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

// The five settings a State spec carries; binding-table flattening must
// skip exactly these (a single list — the lockstep duplicate died here).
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

command::Handler guarded(std::string name, sol::protected_function void_fn) {
  return [name = std::move(name), void_fn]() -> command::Result<void> {
    return guarded_call(void_fn, name);
  };
}

std::function<command::Result<void>(std::string_view)>
guarded_text(std::string name, sol::protected_function text_fn) {
  return [name = std::move(name),
          text_fn](std::string_view text) -> command::Result<void> {
    return guarded_call(text_fn, name, std::string(text));
  };
}

// The otter.* API plus everything it works through. The Lua state owns
// every function object captured into command handlers, so it must
// outlive the registry entries — App owns the Config that owns this.
struct Binder {
  app::App &app;
  command::CommandRegistry &commands;
  Keymap &base;
  keymap::state::StateRegistry &states;
  key::alias::Name_registry aliases;
  sol::state lua;
  std::size_t anon_counter = 0; // generated command names
  // otter.event handlers, by event name; snapshot/restored with the rest.
  std::unordered_map<std::string, std::vector<sol::protected_function>> events;

  sol::table diagnostics_table(const std::string &uri);
  void fire_diagnostics(const std::string &uri);

  key::KeySequence parse_seq_str(const std::string &s) {
    return must_parse_seq(s, &aliases);
  }

  // A binding-table VALUE: a command name, a bare function (anonymous
  // command) or {fn=..., description=...}.
  CommandId resolve_command(sol::object value, const std::string &where);

  // Walk a binding table (design 11.1/11.2): nested tables continue the
  // prefix, "_self" binds the prefix node itself, false unbinds.
  void flatten(sol::table table, key::KeySequence &prefix, Keymap &km);

  // A state spec mixes settings (the k_state_settings list) with
  // bindings; strip the former, bind the rest — one list, one classifier.
  void define_state(const std::string &name, sol::table spec);
  void bind_state_spec(const std::string &name, sol::table spec);

  void register_api();
};

CommandId Binder::resolve_command(sol::object value, const std::string &where) {
  if (value.is<std::string>()) {
    const std::string name = value.as<std::string>();
    const command::Command *cmd = commands.find_by_name(name);
    if (!cmd)
      throw std::invalid_argument(where + ": unknown command '" + name + "'");
    return cmd->id;
  }

  command::Command cmd;
  cmd.category = "lua";
  cmd.name = "lua#" + std::to_string(++anon_counter);
  cmd.description = "user command";
  if (value.is<sol::function>()) {
    cmd.handler = guarded(where, value.as<sol::protected_function>());
  } else if (value.is<sol::table>()) {
    sol::table t = value.as<sol::table>();
    if (!t["fn"].is<sol::function>())
      throw std::invalid_argument(
          where + ": table values must carry fn = function (a table without "
                  "fn is a key prefix)");
    cmd.handler = guarded(where, t.get<sol::protected_function>("fn"));
    if (t["description"].is<std::string>())
      cmd.description = t.get<std::string>("description");
    if (t["visible_in_mx"].is<bool>())
      cmd.visible_in_mx = t.get<bool>("visible_in_mx");
  } else {
    throw std::invalid_argument(
        where + ": value must be a command name, function or {fn=...}");
  }
  auto added = commands.register_command(std::move(cmd));
  if (!added)
    throw std::invalid_argument(command::message(added.error()));
  return *added;
}

void Binder::flatten(sol::table table, key::KeySequence &prefix, Keymap &km) {
  for (auto &[k, value] : table) {
    if (!k.is<std::string>())
      throw std::invalid_argument(
          "binding table keys must be strings (key names)");
    const std::string name = k.as<std::string>();

    if (name == "_self") {
      auto bound = km.bind(prefix, resolve_command(value, name));
      if (!bound)
        throw std::invalid_argument(keymap::message(bound.error()));
      continue;
    }

    const key::KeySequence expansion = expand_key_name(name, aliases);
    prefix.insert(prefix.end(), expansion.begin(), expansion.end());

    if (value.is<bool>()) {
      if (!value.as<bool>())
        km.unbind(prefix);
    } else if (value.is<sol::table>() &&
               !value.as<sol::table>()["fn"].is<sol::function>()) {
      flatten(value.as<sol::table>(), prefix, km);
    } else {
      auto bound = km.bind(prefix, resolve_command(value, name));
      if (!bound)
        throw std::invalid_argument(keymap::message(bound.error()));
    }

    prefix.resize(prefix.size() - expansion.size());
  }
}

void Binder::define_state(const std::string &name, sol::table spec) {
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
                     spec.get<sol::protected_function>("on_text_input"));
  if (spec["on_enter"].is<sol::function>())
    st.on_enter = guarded(name + ".on_enter",
                          spec.get<sol::protected_function>("on_enter"));
  if (spec["on_exit"].is<sol::function>())
    st.on_exit = guarded(name + ".on_exit",
                         spec.get<sol::protected_function>("on_exit"));

  const bool exists = states.find(name) != nullptr;
  auto added = states.register_state(std::move(st), exists);
  if (!added)
    throw std::invalid_argument(keymap::state::message(added.error()));
  bind_state_spec(name, spec);
}

void Binder::bind_state_spec(const std::string &name, sol::table spec) {
  auto *st = states.find(name);
  if (!st)
    throw std::invalid_argument("unknown state '" + name + "'");
  // the settings list IS the reserved-name list: erase then flatten,
  // so the classifier and the reserved knowledge live exactly once
  for (const std::string_view setting : k_state_settings)
    spec.set(std::string(setting), sol::lua_nil);
  key::KeySequence prefix;
  flatten(spec, prefix, st->keymap);
}

// -- rollback -----------------------------------------------------------------
// Everything a script could touch, snapshotted before it runs. On
// failure the snapshot goes back exactly: bindings rebind under their
// original command ids, overridden commands regain their handlers,
// script-added commands and states disappear.
struct Snapshot {
  std::vector<std::pair<key::KeySequence, CommandId>> base;
  std::vector<std::pair<std::string,
                        std::vector<std::pair<key::KeySequence, CommandId>>>>
      states;
  std::vector<command::Command> commands; // full copies, ids included
  std::vector<std::pair<std::string, key::KeySequence>> aliases;
  std::unordered_map<std::string, std::vector<sol::protected_function>> events;
  key::Key leader;
  std::string active_state;
};

void take_snapshot(Binder &b, Snapshot &s) {
  s.base = b.base.list_bindings();
  for (const std::string &n : b.states.names())
    if (const auto *st = b.states.find(n))
      s.states.emplace_back(n, st->keymap.list_bindings());
  for (const command::Command *cmd : b.commands.all())
    s.commands.push_back(*cmd);
  s.aliases = b.aliases.list();
  s.events = b.events;
  s.leader = key::leader_key();
  s.active_state = b.states.active_name();
}

std::string restore_snapshot(Binder &b, const Snapshot &s) {
  std::string rollback;
  // a failing on_exit must not abort the rest of the rollback;
  // switch_to_none already cleared the active name before the hook ran
  if (auto off = b.states.switch_to_none(); !off)
    rollback = keymap::state::message(off.error());

  // commands: whatever holds a snapshotted name now is dropped, the
  // snapshot goes back under its ORIGINAL id — bindings keep working
  for (const command::Command &snap : s.commands) {
    if (const command::Command *cur = b.commands.find_by_name(snap.name))
      b.commands.unregister_command(cur->id);
    b.commands.restore(snap);
  }
  // script-added commands (absent from the snapshot) go too
  for (const command::Command *cur : b.commands.all()) {
    const bool known =
        std::any_of(s.commands.begin(), s.commands.end(),
                    [&](const command::Command &c) { return c.id == cur->id; });
    if (!known)
      b.commands.unregister_command(cur->id);
  }
  // keymaps
  b.base.clear();
  for (const auto &[seq, id] : s.base)
    (void)b.base.bind(seq, id); // snapshot rows were valid when recorded
  for (const std::string &n : b.states.names()) {
    const bool known = std::any_of(s.states.begin(), s.states.end(),
                                   [&](const auto &e) { return e.first == n; });
    if (!known)
      b.states.unregister_state(n); // script-added state
  }
  for (const auto &[name, bindings] : s.states) {
    auto *st = b.states.find(name);
    if (!st)
      continue; // script deleted a state and nothing re-added it: stays
    st->keymap.clear();
    for (const auto &[seq, id] : bindings)
      (void)st->keymap.bind(seq, id); // snapshot rows were valid when recorded
  }

  // aliases + leader
  for (const auto &[name, seq] : b.aliases.list())
    b.aliases.unalias(name);
  for (const auto &[name, seq] : s.aliases)
    (void)b.aliases.alias(name, key::format_seq(seq), /*override=*/true);
  key::set_leader(s.leader);

  // the broken script may have removed the state that was active before it
  // ran; a vanished state is a no-op, never an error in the rollback path
  if (!s.active_state.empty() && b.states.find(s.active_state) != nullptr)
    (void)b.states.switch_to(s.active_state);
  b.events = s.events;
  return rollback;
}

} // namespace

struct Config::Impl {
  Binder binder;

  explicit Impl(app::App &a)
      : binder{a, a.commands(), a.base_keymap(), a.states()} {
    binder.lua.open_libraries(sol::lib::base, sol::lib::string,
                              sol::lib::table);
    binder.register_api();
    a.lsp().set_diagnostics_callback(
        [this](const std::string &uri) { binder.fire_diagnostics(uri); });
  }
};

// -- the otter.* API (design 10)
// -----------------------------------------------

void Binder::register_api() {
  sol::table otter = lua["otter"].get_or_create<sol::table>();

  // otter.key
  sol::table k = otter["key"].get_or_create<sol::table>();
  k.set_function("alias", [this](const std::string &name,
                                 const std::string &expansion,
                                 sol::object opts) {
    const bool force = opts.is<sol::table>() &&
                       opts.as<sol::table>().get_or("override", false);
    auto added = aliases.alias(name, expansion, force);
    if (!added)
      throw std::invalid_argument(key::alias::message(added.error()));
  });
  k.set_function("unalias",
                 [this](const std::string &name) { aliases.unalias(name); });
  k.set_function("aliases", [this]() {
    sol::table out = lua.create_table();
    for (const auto &[name, seq] : aliases.list())
      out[name] = key::format_seq(seq);
    return out;
  });
  k.set_function("set_leader", [](const std::string &name) {
    key::set_leader(must_parse_key(name));
  });
  k.set_function("leader", [] { return key::format_key(key::leader_key()); });
  k.set_function("parse", [this](const std::string &s) {
    sol::table out = lua.create_table();
    for (const key::Key &key : parse_seq_str(s))
      out.add(key::format_key(key));
    return out;
  });
  k.set_function("format", [](const std::string &s) {
    return key::format_key(must_parse_key(s));
  });
  k.set_function("format_seq", [](const std::string &s) {
    return key::format_seq(must_parse_seq(s));
  });

  // otter.keymap (the always-on base layer)
  sol::table km = otter["keymap"].get_or_create<sol::table>();
  km.set_function("bind", [this](sol::object a, sol::object b) {
    if (a.is<std::string>() && b.is<std::string>()) {
      // string form: bind("ctrl-x ctrl-s", "save_file")
      auto bound = base.bind(parse_seq_str(a.as<std::string>()),
                             resolve_command(b, "bind"));
      if (!bound)
        throw std::invalid_argument(keymap::message(bound.error()));
      return;
    }
    if (!a.is<sol::table>())
      throw std::invalid_argument(
          "bind takes ('seq', 'command') or a binding table");
    sol::table t = a.as<sol::table>();
    if (t["seq"].valid() && t["command"].valid()) {
      auto bound = base.bind(parse_seq_str(t.get<std::string>("seq")),
                             resolve_command(t["command"], "bind"));
      if (!bound)
        throw std::invalid_argument(keymap::message(bound.error()));
      return;
    }
    key::KeySequence prefix;
    flatten(t, prefix, base);
  });
  km.set_function("unbind", [this](const std::string &s) {
    try {
      base.unbind(parse_seq_str(s));
    } catch (const std::exception &) {
      // unbinding something unparseable is a no-op, not an error
    }
  });
  km.set_function("clear", [this] { base.clear(); });
  km.set_function("lookup", [this](const std::string &s) -> sol::object {
    try {
      const auto id = base.lookup(parse_seq_str(s));
      if (!id)
        return sol::make_object(lua, sol::lua_nil);
      return sol::make_object(lua, *id);
    } catch (const std::exception &) {
      return sol::make_object(lua, sol::lua_nil); // bad key spec = no binding
    }
  });
  km.set_function("bindings", [this]() {
    sol::table out = lua.create_table();
    for (const auto &[seq, id] : base.list_bindings()) {
      const command::Command *cmd = commands.get(id);
      out[key::format_seq(seq)] = cmd ? cmd->name : "?";
    }
    return out;
  });
  km.set_function("set_which_key", [this](bool enabled, sol::object delay) {
    app.set_which_key(
        enabled, delay.is<std::uint32_t>() ? delay.as<std::uint32_t>() : 300);
  });

  // otter.state
  sol::table st = otter["state"].get_or_create<sol::table>();
  st.set_function("define", [this](const std::string &name, sol::table spec) {
    define_state(name, spec);
  });
  st.set_function("switch", [this](sol::object name) {
    if (name.is<std::string>()) {
      auto switched = states.switch_to(name.as<std::string>());
      if (!switched)
        throw std::invalid_argument(keymap::state::message(switched.error()));
    } else {
      auto left = states.switch_to_none();
      if (!left)
        throw std::invalid_argument(keymap::state::message(left.error()));
    }
  });
  st.set_function("remove", [this](const std::string &name) {
    states.unregister_state(name);
  });
  st.set_function("current", [this]() -> sol::object {
    const keymap::state::State *cur = states.active();
    return cur ? sol::make_object(lua, cur->name)
               : sol::make_object(lua, sol::lua_nil);
  });
  st.set_function("list", [this]() {
    sol::table out = lua.create_table();
    for (const std::string &n : states.names())
      out.add(n);
    return out;
  });
  st.set_function("keys", [this](const std::string &name, sol::table spec) {
    bind_state_spec(name, spec);
  });
  st.set_function(
      "unbind", [this](const std::string &name, const std::string &s) {
        auto *state = states.find(name);
        if (!state)
          throw std::invalid_argument("unbind: unknown state '" + name + "'");
        state->keymap.unbind(parse_seq_str(s));
      });

  // otter.command
  sol::table c = otter["command"].get_or_create<sol::table>();
  c.set_function("register", [this](const std::string &name, sol::table t) {
    if (!t["handler"].is<sol::function>())
      throw std::invalid_argument("register: handler = function required");
    command::Command cmd;
    cmd.name = name;
    cmd.category = "lua";
    cmd.handler = guarded(name, t.get<sol::protected_function>("handler"));
    if (t["description"].is<std::string>())
      cmd.description = t.get<std::string>("description");
    if (t["category"].is<std::string>())
      cmd.category = t.get<std::string>("category");
    if (t["visible_in_mx"].is<bool>())
      cmd.visible_in_mx = t.get<bool>("visible_in_mx");
    if (t["visible_in_which_key"].is<bool>())
      cmd.visible_in_which_key = t.get<bool>("visible_in_which_key");
    const bool override_existing =
        t.get_or("override", false) && commands.find_by_name(name);
    auto added = commands.register_command(std::move(cmd), override_existing);
    if (!added)
      throw std::invalid_argument(command::message(added.error()));
  });
  c.set_function("unregister", [this](sol::object name_or_id) {
    CommandId id = 0;
    if (name_or_id.is<std::string>()) {
      const command::Command *cmd =
          commands.find_by_name(name_or_id.as<std::string>());
      if (!cmd)
        return; // unknown name: a quiet no-op
      id = cmd->id;
    } else if (name_or_id.is<CommandId>()) {
      id = name_or_id.as<CommandId>();
    } else {
      return;
    }
    // spec 14.6 (注销时自动清理): the id leaves every keymap before it
    // leaves the registry, so no binding outlives its command — base
    // plus every registered state
    base.remove_command(id);
    for (const std::string &n : states.names())
      if (auto *st = states.find(n))
        st->keymap.remove_command(id);
    commands.unregister_command(id);
  });
  c.set_function("find_by_name",
                 [this](const std::string &name) -> sol::object {
                   const command::Command *cmd = commands.find_by_name(name);
                   return cmd ? sol::make_object(lua, cmd->id)
                              : sol::make_object(lua, sol::lua_nil);
                 });
  c.set_function("execute", [this](sol::object name_or_id) {
    CommandId id = 0;
    if (name_or_id.is<std::string>()) {
      const command::Command *cmd =
          commands.find_by_name(name_or_id.as<std::string>());
      if (!cmd)
        return false;
      id = cmd->id;
    } else {
      id = name_or_id.as<CommandId>();
    }
    return commands.execute(id).has_value(); // Lua's contract stays boolean
  });
  c.set_function("list", [this]() {
    sol::table out = lua.create_table();
    for (const auto *cmd : commands.list_for_mx()) {
      sol::table e = lua.create_table();
      e["name"] = cmd->name;
      e["description"] = cmd->description;
      e["category"] = cmd->category;
      out.add(e);
    }
    return out;
  });

  // otter.mx
  sol::table mx = otter["mx"].get_or_create<sol::table>();
  mx.set_function("set_filter", [this](sol::function fn) {
    sol::protected_function f = fn;
    app.set_mx_filter(
        [f, &lua = this->lua](const std::string &query,
                              std::vector<const command::Command *> all)
            -> std::vector<const command::Command *> {
          sol::table in = lua.create_table();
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
  mx.set_function("set_max_visible",
                  [this](std::size_t n) { app.set_mx_max_visible(n); });

  // otter.lsp: server registration and diagnostics for scripts.
  sol::table lsp_api = otter["lsp"].get_or_create<sol::table>();
  lsp_api.set_function(
      "register_server", [this](const std::string &name, sol::table spec) {
        const std::string language_id = spec.get_or("language_id", name);
        const std::string command = spec.get_or("command", name);
        std::vector<std::string> extensions;
        if (sol::object ext = spec["extensions"]; ext.is<sol::table>()) {
          for (const auto &entry : ext.as<sol::table>()) {
            const sol::object value = entry.second;
            if (value.is<std::string>())
              extensions.push_back(value.as<std::string>());
          }
        }
        std::vector<std::string> args;
        if (sol::object arg_table = spec["args"]; arg_table.is<sol::table>()) {
          for (const auto &entry : arg_table.as<sol::table>()) {
            const sol::object value = entry.second;
            if (value.is<std::string>())
              args.push_back(value.as<std::string>());
          }
        }
        app.lsp().register_server(name, language_id, std::move(extensions),
                                  command, std::move(args));
      });
  lsp_api.set_function(
      "client_for", [this](const std::string &path) -> sol::object {
        const std::string server = app.lsp().server_for_path(path);
        if (server.empty())
          return sol::make_object(lua, sol::lua_nil);
        return sol::make_object(lua, server);
      });
  lsp_api.set_function("diagnostics", [this](const std::string &path) {
    return diagnostics_table(platform::path_to_uri(path));
  });
  lsp_api.set_function("error_count", [this](const std::string &path) {
    return app.lsp().diagnostics().error_count(platform::path_to_uri(path));
  });
  lsp_api.set_function("warning_count", [this](const std::string &path) {
    return app.lsp().diagnostics().warning_count(platform::path_to_uri(path));
  });

  // otter.event: on/off for editor events (on_diagnostics_changed).
  sol::table event = otter["event"].get_or_create<sol::table>();
  event.set_function(
      "on", [this](const std::string &name, sol::protected_function handler) {
        events[name].push_back(std::move(handler));
      });
  event.set_function("off",
                     [this](const std::string &name) { events.erase(name); });
}

sol::table Binder::diagnostics_table(const std::string &uri) {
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

void Binder::fire_diagnostics(const std::string &uri) {
  const auto handlers = events.find("on_diagnostics_changed");
  if (handlers == events.end())
    return;
  const sol::table diagnostics = diagnostics_table(uri);
  for (auto &handler : handlers->second) {
    // A broken event handler is the script's problem, not the editor's.
    const sol::protected_function_result result = handler(uri, diagnostics);
    (void)result;
  }
}

// -- Config
// --------------------------------------------------------------------

Config::Config(app::App &app) : impl_(std::make_unique<Impl>(app)) {}

Config::~Config() = default;

Result<void> Config::load(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in.good())
    return {}; // no config file: nothing to do, defaults stand

  Binder &b = impl_->binder;
  Snapshot snap;
  take_snapshot(b, snap);

  const sol::protected_function_result result =
      b.lua.safe_script_file(path, sol::script_pass_on_error);
  if (result.valid())
    return {};

  const sol::error err = result;
  // Rollback is the last line of defense; its own failures are reported
  // alongside the script error, never thrown.
  const std::string rollback = restore_snapshot(b, snap);
  return std::unexpected(Error{err.what(), rollback});
}

} // namespace otter::lua
