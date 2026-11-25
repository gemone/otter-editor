#include "script/history_bindings.h"

#include "app/app.h"
#include "script/binding_support.h"
#include "script/script.h"

#include <algorithm>
#include <cstddef>
#include <string>

namespace otter::script {

History_bindings::History_bindings(ScriptEngine &engine,
                                   std::vector<ApiEntry> *manifest)
    : engine_(engine), manifest_(manifest) {}

void History_bindings::bind_all(sol::state &lua) {
  ScriptEngine &engine = engine_;
  std::vector<ApiEntry> *manifest = manifest_;
  app::App *app = engine.app();
  sol::state_view view(lua);

  sol::table otter = lua["otter"].get_or_create<sol::table>();
  sol::table history = otter["history"].get_or_create<sol::table>();

  // -- otter.history.nav ---------------------------------------------------
  sol::table nav = history["nav"].get_or_create<sol::table>();
  nav.set_function("list", [app, view]() mutable {
    sol::table out = view.create_table();
    if (app == nullptr)
      return out;
    const auto &timeline = app->navigation_history();
    out["cursor"] = timeline.cursor();
    sol::table items = view.create_table();
    std::size_t index = 1;
    for (const history::NavEntry &entry : timeline.items()) {
      sol::table row = view.create_table();
      row["path"] = entry.path;
      row["line"] = entry.line;
      row["character"] = entry.character;
      items[index++] = row;
    }
    out["items"] = items;
    return out;
  });
  record_api_entry(manifest, "history.nav.list", "",
                   "{cursor: integer, items: {path: string, line: integer, "
                   "character: integer}[]}");

  // Optional-limit parse shared by the four recent() binders: absent/nil
  // keeps `default_limit`, a non-number logs one warning, negatives clamp
  // the result to empty. Returns false when the caller should bail.
  const auto read_limit = [](const char *where, sol::object limit_obj,
                             std::size_t default_limit, std::size_t *out) {
    if (!limit_obj.valid() || limit_obj.get_type() == sol::type::lua_nil) {
      *out = default_limit;
      return true;
    }
    if (limit_obj.get_type() != sol::type::number) {
      warn_false(where, "limit must be a number");
      return false;
    }
    const int value = limit_obj.as<int>();
    if (value < 0) {
      warn_false(where, "limit must be non-negative");
      return false;
    }
    *out = static_cast<std::size_t>(value);
    return true;
  };
  // -- otter.history.command ----------------------------------------------
  sol::table command = history["command"].get_or_create<sol::table>();
  command.set_function("recent", [&, app, view](sol::object limit_obj) mutable {
    sol::table out = view.create_table();
    if (app == nullptr)
      return out;
    std::size_t limit = 0;
    if (!read_limit("otter.history.command.recent", limit_obj, 20, &limit))
      return out;
    std::size_t index = 1;
    for (const std::string *name : app->command_history().recent(limit))
      out[index++] = *name;
    return out;
  });
  record_api_entry(manifest, "history.command.recent", "limit?:integer",
                   "string[]");

  // -- otter.history.search / replace -------------------------------------
  sol::table search = history["search"].get_or_create<sol::table>();
  search.set_function("recent", [&, app, view](sol::object limit_obj) mutable {
    sol::table out = view.create_table();
    if (app == nullptr)
      return out;
    std::size_t limit = 0;
    if (!read_limit("otter.history.search.recent", limit_obj,
                    app->search_history().size(), &limit))
      return out;
    std::size_t index = 1;
    for (const std::string *query : app->search_history().recent(limit))
      out[index++] = *query;
    return out;
  });
  record_api_entry(manifest, "history.search.recent", "limit?:integer",
                   "string[]");

  sol::table replace = history["replace"].get_or_create<sol::table>();
  replace.set_function("recent", [&, app, view](sol::object limit_obj) mutable {
    sol::table out = view.create_table();
    if (app == nullptr)
      return out;
    std::size_t limit = 0;
    if (!read_limit("otter.history.replace.recent", limit_obj,
                    app->replace_history().size(), &limit))
      return out;
    std::size_t index = 1;
    for (const history::ReplacePair *pair :
         app->replace_history().recent(limit)) {
      sol::table row = view.create_table();
      row["find"] = pair->find;
      row["replace"] = pair->replace;
      out[index++] = row;
    }
    return out;
  });
  record_api_entry(manifest, "history.replace.recent", "limit?:integer",
                   "{find: string, replace: string}[]");

  // -- otter.history.recent ----------------------------------------------
  sol::table recent = history["recent"].get_or_create<sol::table>();
  recent.set_function("files", [&, app, view](sol::object limit_obj) mutable {
    sol::table out = view.create_table();
    if (app == nullptr)
      return out;
    std::size_t limit = 0;
    if (!read_limit("otter.history.recent.files", limit_obj,
                    app->recent_files().size(), &limit))
      return out;
    std::size_t index = 1;
    for (const history::RecentFile *file : app->recent_files().recent(limit)) {
      sol::table row = view.create_table();
      row["path"] = file->path;
      row["last_opened_unix"] = file->last_opened_unix;
      out[index++] = row;
    }
    return out;
  });
  record_api_entry(manifest, "history.recent.files", "limit?:integer",
                   "{path: string, last_opened_unix: integer}[]");

  recent.set_function("open", [app](sol::object index_obj) {
    if (app == nullptr) {
      warn_false("otter.history.recent.open", "no editor session");
      return false;
    }
    if (!index_obj.is<long long>() || index_obj.as<long long>() < 0)
      return warn_false("otter.history.recent.open",
                        "index must be a non-negative integer");
    return app->open_recent(
        static_cast<std::size_t>(index_obj.as<long long>()));
  });
  record_api_entry(manifest, "history.recent.open", "index:integer", "boolean");

  // -- clearing and bounds ------------------------------------------------
  history.set_function("clear_nav", [app]() {
    if (app != nullptr)
      app->clear_navigation_history();
  });
  history.set_function("clear_command", [app]() {
    if (app != nullptr)
      app->clear_command_history();
  });
  history.set_function("clear_recent", [app]() {
    if (app != nullptr)
      app->clear_recent_files();
  });
  history.set_function("clear_search", [app]() {
    if (app != nullptr)
      app->clear_search_history();
  });
  history.set_function("clear_replace", [app]() {
    if (app != nullptr)
      app->clear_replace_history();
  });
  record_api_entry(manifest, "history.clear_nav", "", "nil");
  record_api_entry(manifest, "history.clear_command", "", "nil");
  record_api_entry(manifest, "history.clear_recent", "", "nil");
  record_api_entry(manifest, "history.clear_search", "", "nil");
  record_api_entry(manifest, "history.clear_replace", "", "nil");

  const auto size_guard = [](const char *where, sol::object size_obj,
                             std::size_t *out) {
    if (size_obj.get_type() != sol::type::number) {
      warn_false(where, "size must be a number");
      return false;
    }
    const long long value = size_obj.as<long long>();
    if (value < 1 || value > 100000) {
      warn_false(where, "size must be 1..100000");
      return false;
    }
    *out = static_cast<std::size_t>(value);
    return true;
  };
  history.set_function("set_nav_max_size", [app, size_guard](sol::object size) {
    std::size_t value = 0;
    if (!size_guard("otter.history.set_nav_max_size", size, &value) ||
        app == nullptr)
      return false;
    app->set_navigation_max_size(value);
    return true;
  });
  history.set_function(
      "set_command_max_size", [app, size_guard](sol::object size) {
        std::size_t value = 0;
        if (!size_guard("otter.history.set_command_max_size", size, &value) ||
            app == nullptr)
          return false;
        app->set_command_max_size(value);
        return true;
      });
  history.set_function(
      "set_recent_max_size", [app, size_guard](sol::object size) {
        std::size_t value = 0;
        if (!size_guard("otter.history.set_recent_max_size", size, &value) ||
            app == nullptr)
          return false;
        app->set_recent_max_size(value);
        return true;
      });
  history.set_function(
      "set_search_max_size", [app, size_guard](sol::object size) {
        std::size_t value = 0;
        if (!size_guard("otter.history.set_search_max_size", size, &value) ||
            app == nullptr)
          return false;
        app->set_search_max_size(value);
        return true;
      });
  history.set_function(
      "set_replace_max_size", [app, size_guard](sol::object size) {
        std::size_t value = 0;
        if (!size_guard("otter.history.set_replace_max_size", size, &value) ||
            app == nullptr)
          return false;
        app->set_replace_max_size(value);
        return true;
      });
  record_api_entry(manifest, "history.set_nav_max_size", "size:integer", "nil");
  record_api_entry(manifest, "history.set_command_max_size", "size:integer",
                   "nil");
  record_api_entry(manifest, "history.set_recent_max_size", "size:integer",
                   "nil");
  record_api_entry(manifest, "history.set_search_max_size", "size:integer",
                   "nil");
  record_api_entry(manifest, "history.set_replace_max_size", "size:integer",
                   "nil");
}

} // namespace otter::script
