#include "script/message_bindings.h"

#include <algorithm>
#include <optional>
#include <utility>
#include <vector>

#include "app/app.h"
#include "script/binding_support.h"
#include "script/script.h"

namespace otter::script {

namespace {

std::optional<app::Severity> parse_severity(const std::string &name) {
  if (name == "info")
    return app::Severity::info;
  if (name == "success")
    return app::Severity::success;
  if (name == "warn")
    return app::Severity::warn;
  if (name == "error")
    return app::Severity::error;
  return std::nullopt;
}

sol::table message_table(sol::state &lua, const app::Message &message) {
  sol::table entry = lua.create_table();
  entry["id"] = static_cast<double>(message.id);
  entry["severity"] = app::Notifications::severity_name(message.severity);
  entry["text"] = message.text;
  entry["detail"] = message.detail;
  entry["source"] = message.source;
  entry["count"] = static_cast<double>(message.count);
  return entry;
}

} // namespace

Message_bindings::Message_bindings(ScriptEngine &engine,
                                   std::vector<ApiEntry> *manifest)
    : engine_(engine), manifest_(manifest) {}

void Message_bindings::bind_all(sol::state &lua) {
  ScriptEngine &engine = engine_;
  std::vector<ApiEntry> *manifest = manifest_;
  app::App *app = engine.app();

  sol::table otter = lua["otter"].get_or_create<sol::table>();
  sol::table messages = otter["message"].get_or_create<sol::table>();

  messages.set_function(
      "post",
      [app, &lua, &engine](const std::string &severity, const std::string &text,
                           sol::optional<sol::table> options) -> sol::object {
        sol::state_view view(lua);
        engine.require_permission(Permission::ui_control,
                                  "otter.message.post");
        const auto fail = [&](const std::string &message) -> sol::object {
          return sol::make_object(
              view, warn_false("otter.message.post", message));
        };
        if (app == nullptr)
          return sol::make_object(view, false);
        const auto parsed = parse_severity(severity);
        if (!parsed || text.empty())
          return fail("severity must be info/success/warn/error and the "
                      "text must not be empty");
        app::Message_options opts;
        sol::object actions_value;
        if (options) {
          opts.detail =
              options->get<sol::optional<std::string>>("detail").value_or(
                  std::string{});
          opts.source =
              options->get<sol::optional<std::string>>("source").value_or(
                  std::string{});
          const int duration = options->get_or("duration_ms", 0);
          if (duration < 0 || duration > 30000)
            return fail("duration_ms must be 0..30000");
          opts.duration_ms = static_cast<std::uint32_t>(duration);
          actions_value = options->get<sol::object>("actions");
        }
        if (!actions_value.valid() ||
            actions_value.get_type() == sol::type::lua_nil) {
          const std::uint64_t id = app->post_lua_message(*parsed, text, opts);
          return sol::make_object(view, static_cast<double>(id));
        }
        if (actions_value.get_type() != sol::type::table)
          return fail("actions must be a table");

        // Validate the WHOLE table first: a rejected post must not leak
        // registry rows into the live generation.
        sol::table table = actions_value.as<sol::table>();
        const std::size_t count = table.size();
        if (count == 0 || count > app::kPopupActionSlots)
          return fail("actions must hold 1.." +
                      std::to_string(app::kPopupActionSlots) + " entries");
        struct Validated {
          std::string label;
          std::string key;
          sol::protected_function run;
        };
        std::vector<Validated> validated;
        validated.reserve(count);
        std::vector<std::string> keys;
        keys.reserve(count);
        for (std::size_t index = 1; index <= count; ++index) {
          sol::object entry_value = table[index];
          if (entry_value.get_type() != sol::type::table)
            return fail("each action must be a table {label, run, key?}");
          sol::table entry = entry_value.as<sol::table>();

          sol::object label_value = entry["label"];
          if (label_value.get_type() != sol::type::string)
            return fail("action label must be a non-empty string");
          std::string label = label_value.as<std::string>();
          if (label.empty())
            return fail("action label must be a non-empty string");

          sol::object run_value = entry["run"];
          if (run_value.get_type() != sol::type::function)
            return fail("action run must be a function");

          std::string key;
          sol::object key_value = entry["key"];
          if (key_value.valid() &&
              key_value.get_type() != sol::type::lua_nil) {
            if (key_value.get_type() != sol::type::string)
              return fail("action key must be a one-character string");
            key = key_value.as<std::string>();
            if (key.size() != 1)
              return fail("action key must be a one-character string");
            const auto byte = static_cast<unsigned char>(key[0]);
            // SDL folds shift-only punctuation to that character with no
            // modifier (":" on shift+;), so punctuation is safe; an uppercase
            // LETTER arrives as a lowercase code plus Shift and could never
            // match the unmodified-key dispatcher. Digits stay reserved for
            // the numbered slots.
            if (byte < 0x21 || byte > 0x7E ||
                (byte >= '1' && byte <= '9'))
              return fail("action key must be a printable non-digit character");
            if (byte >= 'A' && byte <= 'Z')
              return fail("action key must be lowercase (Shift+letter cannot "
                          "reach the card)");
            if (byte == 'y' || byte == 'n')
              return fail("action key '" + key +
                          "' conflicts with popup_yes (use the row instead)");
            if (std::find(keys.begin(), keys.end(), key) != keys.end())
              return fail("action keys must be unique");
            keys.push_back(key);
          }
          validated.push_back(Validated{std::move(label), std::move(key),
                                        run_value.as<sol::protected_function>()});
        }

        std::vector<app::Script_action> actions;
        actions.reserve(validated.size());
        for (Validated &row : validated) {
          const std::uint64_t ref = engine.actions().add(
              row.label, row.key, std::move(row.run),
              std::string(engine.current_owner()));
          actions.push_back(
              app::Script_action{std::move(row.label), std::move(row.key), ref});
        }
        const std::uint64_t id =
            app->post_lua_action_message(*parsed, text, opts,
                                         std::move(actions));
        return sol::make_object(view, static_cast<double>(id));
      });
  record_api_entry(manifest, "message.post",
                   "severity:string, text:string, options?:table", "integer");

  messages.set_function("dismiss", [app, &engine](double id) {
    engine.require_permission(Permission::ui_control,
                              "otter.message.dismiss");
    if (app == nullptr)
      return warn_false("otter.message.dismiss", "no editor session");
    return app->dismiss_lua_message(static_cast<std::uint64_t>(id));
  });
  record_api_entry(manifest, "message.dismiss", "id:integer", "boolean");

  messages.set_function("current", [app, &lua]() -> sol::object {
    sol::state_view view(lua);
    if (app == nullptr)
      return sol::lua_nil;
    const app::Message *message = app->notifications().current();
    if (message == nullptr)
      return sol::lua_nil;
    return sol::make_object(view, message_table(lua, *message));
  });
  record_api_entry(manifest, "message.current", "", "table|nil");

  messages.set_function("history", [app, &lua](sol::optional<int> limit) {
    sol::state_view view(lua);
    sol::table out = lua.create_table();
    if (app == nullptr)
      return out;
    const std::size_t count = static_cast<std::size_t>(
        limit && *limit > 0 ? *limit : app::kHistory_view);
    std::size_t index = 1;
    for (const app::Message &message : app->notifications().history()) {
      if (index > count)
        break;
      out[index++] = message_table(lua, message);
    }
    return out;
  });
  record_api_entry(manifest, "message.history", "limit?:integer", "table[]");

  messages.set_function(
      "configure",
      [app, &engine](sol::optional<sol::table> options) {
        engine.require_permission(Permission::ui_control,
                                  "otter.message.configure");
        if (app == nullptr)
          return warn_false("otter.message.configure", "no editor session");
        if (!options)
          return true;
        const sol::object position = options->get<sol::object>("popup_position");
        if (!position.valid() ||
            position.get_type() == sol::type::lua_nil)
          return true;
        const auto name = read_string("otter.message.configure", position);
        if (!name)
          return false;
        const auto anchor = app::parse_popup_anchor(*name);
        if (!anchor)
          return warn_false("otter.message.configure",
                            "unknown popup_position '" + *name + "'");
        app->set_popup_anchor(*anchor);
        return true;
      });
  record_api_entry(manifest, "message.configure", "options?:table", "boolean");
}

} // namespace otter::script
