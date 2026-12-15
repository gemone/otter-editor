#include "script/terminal_bindings.h"

#include "app/app.h"
#include "script/binding_support.h"
#include "script/script.h"

#include <sol/sol.hpp>

#include <string>

namespace otter::script {

Terminal_bindings::Terminal_bindings(ScriptEngine &engine,
                                     std::vector<ApiEntry> *manifest)
    : engine_(engine), manifest_(manifest) {}

void Terminal_bindings::bind_all(sol::state &lua) {
  // Closures capture the App by pointer — never `this`.
  ScriptEngine &engine = engine_;
  std::vector<ApiEntry> *manifest = manifest_;
  app::App *app = engine.app();

  sol::table otter = lua["otter"].get_or_create<sol::table>();
  sol::table terminal = otter["terminal"].get_or_create<sol::table>();

  terminal.set_function("open", [app, &engine]() {
    return session_guarded("otter.terminal.open", app, false, [app, &engine] {
      engine.require_permission(Permission::process_spawn,
                                "otter.terminal.open");
      return app->terminal_open();
    });
  });
  record_api_entry(manifest, "terminal.open", "", "boolean");

  terminal.set_function("close", [app, &engine]() {
    return session_guarded("otter.terminal.close", app, false, [app, &engine] {
      engine.require_permission(Permission::process_spawn,
                                "otter.terminal.close");
      return app->terminal_close();
    });
  });
  record_api_entry(manifest, "terminal.close", "", "boolean");

  terminal.set_function("running", [app]() {
    return guarded("otter.terminal.running", false,
                   [app] { return app != nullptr && app->terminal_running(); });
  });
  record_api_entry(manifest, "terminal.running", "", "boolean");

  terminal.set_function("send", [app, &engine](sol::object text_obj) {
    return session_guarded("otter.terminal.send", app, false, [&] {
      engine.require_permission(Permission::process_spawn,
                                "otter.terminal.send");
      const auto text = read_string("otter.terminal.send", text_obj);
      if (!text)
        return false;
      return app->terminal_send(*text);
    });
  });
  record_api_entry(manifest, "terminal.send", "text:string", "boolean");

  terminal.set_function("spawn", [app, &engine](sol::object shell_obj,
                                                sol::object dir_obj) {
    return session_guarded("otter.terminal.spawn", app, false, [&] {
      engine.require_permission(Permission::process_spawn,
                                "otter.terminal.spawn");
      const auto shell = read_string("otter.terminal.spawn", shell_obj);
      if (!shell)
        return false;
      std::string dir;
      if (dir_obj.valid() && dir_obj.get_type() != sol::type::none) {
        const auto read_dir = read_string("otter.terminal.spawn", dir_obj);
        if (!read_dir)
          return false;
        dir = *read_dir;
      }
      return app->terminal_spawn(*shell, dir);
    });
  });
  record_api_entry(manifest, "terminal.spawn", "shell:string, dir:string?",
                   "boolean");
}

} // namespace otter::script
