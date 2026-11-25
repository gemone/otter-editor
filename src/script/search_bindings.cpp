#include "script/search_bindings.h"

#include "app/app.h"
#include "script/binding_support.h"
#include "script/script.h"

namespace otter::script {

Search_bindings::Search_bindings(ScriptEngine &engine,
                                 std::vector<ApiEntry> *manifest)
    : engine_(engine), manifest_(manifest) {}

void Search_bindings::bind_all(sol::state &lua) {
  ScriptEngine &engine = engine_;
  std::vector<ApiEntry> *manifest = manifest_;
  app::App *app = engine.app();

  sol::table otter = lua["otter"].get_or_create<sol::table>();
  sol::table search = otter["search"].get_or_create<sol::table>();

  search.set_function("set_timeout", [app](int milliseconds) {
    if (app == nullptr)
      return warn_false("otter.search.set_timeout", "no editor session");
    if (milliseconds < 1 || milliseconds > 10000)
      return warn_false("otter.search.set_timeout",
                        "timeout must be 1..10000 ms");
    app->set_search_timeout_ms(static_cast<std::uint32_t>(milliseconds));
    return true;
  });
  record_api_entry(manifest, "search.set_timeout", "milliseconds:integer",
                   "boolean");

  search.set_function("set_debounce", [app](int milliseconds) {
    if (app == nullptr)
      return warn_false("otter.search.set_debounce", "no editor session");
    if (milliseconds < 0 || milliseconds > 10000)
      return warn_false("otter.search.set_debounce",
                        "debounce must be 0..10000 ms");
    app->set_search_debounce_ms(static_cast<std::uint32_t>(milliseconds));
    return true;
  });
  record_api_entry(manifest, "search.set_debounce", "milliseconds:integer",
                   "boolean");

  search.set_function("debounce", [app]() -> int {
    if (app == nullptr)
      return 0;
    return static_cast<int>(app->search_debounce_ms());
  });
  record_api_entry(manifest, "search.debounce", "", "integer");

  search.set_function("timeout", [app]() -> int {
    return app == nullptr ? 0 : static_cast<int>(app->search_timeout_ms());
  });
  record_api_entry(manifest, "search.timeout", "", "integer");

  search.set_function("set_regex", [app](bool enabled) {
    if (app == nullptr)
      return warn_false("otter.search.set_regex", "no editor session");
    app->set_regex_search(enabled);
    return true;
  });
  record_api_entry(manifest, "search.set_regex", "enabled:boolean", "boolean");

  search.set_function("regex", [app]() {
    return app != nullptr && app->regex_search();
  });
  record_api_entry(manifest, "search.regex", "", "boolean");
}

} // namespace otter::script
