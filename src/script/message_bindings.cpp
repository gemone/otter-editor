#include "script/message_bindings.h"

#include <optional>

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
      [app, &lua](const std::string &severity, const std::string &text,
                  sol::optional<sol::table> options) -> sol::object {
        sol::state_view view(lua);
        if (app == nullptr)
          return sol::make_object(view, false);
        const auto parsed = parse_severity(severity);
        if (!parsed || text.empty())
          return sol::make_object(
              view,
              warn_false("otter.message.post",
                         "severity must be info/success/warn/error and the "
                         "text must not be empty"));
        app::Message_options opts;
        if (options) {
          opts.detail =
              options->get<sol::optional<std::string>>("detail").value_or(
                  std::string{});
          opts.source =
              options->get<sol::optional<std::string>>("source").value_or(
                  std::string{});
          const int duration = options->get_or("duration_ms", 0);
          if (duration < 0 || duration > 30000)
            return sol::make_object(view,
                                    warn_false("otter.message.post",
                                               "duration_ms must be 0..30000"));
          opts.duration_ms = static_cast<std::uint32_t>(duration);
        }
        const std::uint64_t id = app->post_lua_message(*parsed, text, opts);
        return sol::make_object(view, static_cast<double>(id));
      });
  record_api_entry(manifest, "message.post",
                   "severity:string, text:string, options?:table", "number");

  messages.set_function("dismiss", [app](double id) {
    if (app == nullptr)
      return warn_false("otter.message.dismiss", "no editor session");
    return app->dismiss_lua_message(static_cast<std::uint64_t>(id));
  });
  record_api_entry(manifest, "message.dismiss", "id:number", "boolean");

  messages.set_function("current", [app, &lua]() -> sol::object {
    sol::state_view view(lua);
    if (app == nullptr)
      return sol::nil;
    const app::Message *message = app->notifications().current();
    if (message == nullptr)
      return sol::nil;
    return sol::make_object(view, message_table(lua, *message));
  });
  record_api_entry(manifest, "message.current", "", "table");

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
  record_api_entry(manifest, "message.history", "limit?:number", "table");
}

} // namespace otter::script
