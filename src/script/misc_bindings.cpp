#include "script/misc_bindings.h"

#include "log/log.h"
#include "script/doc_usertype.h"

#include <chrono>
#include <string>
#include <utility>
#include <vector>

namespace otter::script {

const otter::log::Logger Misc_bindings::log_ = {};

Misc_bindings::Misc_bindings(ScriptEngine &engine,
                             std::vector<ApiEntry> *manifest)
    : engine_(engine), manifest_(manifest) {}

void Misc_bindings::bind_all(sol::state &lua) {
  // Closures capture copies bound to the engine object and the manifest
  // vector — never `this` (the binder dies when bind_all returns).
  ScriptEngine &engine = engine_;
  std::vector<ApiEntry> *manifest = manifest_;

  sol::table otter = lua["otter"].get_or_create<sol::table>();

  // otter.log: the message passes through as-is; the prefix comes from
  // the compile-time source_location default at these wrappers.
  sol::table log_table = otter["log"].get_or_create<sol::table>();
  log_table.set_function(
      "info", [](const std::string &message) { log_.info(message); });
  record_api_entry(manifest, "log.info", "message:string", "");
  log_table.set_function(
      "warning", [](const std::string &message) { log_.warning(message); });
  record_api_entry(manifest, "log.warning", "message:string", "");
  log_table.set_function(
      "error", [](const std::string &message) { log_.error(message); });
  record_api_entry(manifest, "log.error", "message:string", "");
  log_table.set_function(
      "debug", [](const std::string &message) { log_.debug(message); });
  record_api_entry(manifest, "log.debug", "message:string", "");

  // otter.time.now_ms: steady-clock milliseconds.
  sol::table time_table = otter["time"].get_or_create<sol::table>();
  time_table.set_function("now_ms", []() -> long long {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  });
  record_api_entry(manifest, "time.now_ms", "", "number");

  // otter.config: forwarders onto the engine's ConfigStore.
  sol::table config = otter["config"].get_or_create<sol::table>();
  config.set_function("set",
                      [&engine](const std::string &key, sol::object value) {
                        engine.config().set(key, std::move(value));
                      });
  record_api_entry(manifest, "config.set", "key:string, value", "");
  config.set_function("get",
                      [&engine](const std::string &key, sol::object fallback) {
                        return engine.config().get(key, fallback);
                      });
  record_api_entry(manifest, "config.get", "key:string, default?", "");
  config.set_function("has", [&engine](const std::string &key) {
    return engine.config().has(key);
  });
  record_api_entry(manifest, "config.has", "key:string", "boolean");
  config.set_function("clear", [&engine]() { engine.config().clear(); });
  record_api_entry(manifest, "config.clear", "", "");

  // otter._internal: the manifest reader and the doc-object getter the
  // tests (and batch B) resolve doc objects through.
  sol::table internal = otter["_internal"].get_or_create<sol::table>();
  internal.set_function("api_manifest", [manifest](sol::this_state ts) {
    sol::state_view lua(ts);
    sol::table out = lua.create_table();
    int index = 1;
    for (const ApiEntry &entry : *manifest) {
      sol::table row = lua.create_table();
      row["name"] = entry.name;
      row["params"] = entry.params;
      row["returns"] = entry.returns;
      out[index++] = row;
    }
    return out;
  });
  record_api_entry(manifest, "_internal.api_manifest", "", "table");
  internal.set_function("focused_doc",
                        [&engine](sol::this_state ts) -> sol::object {
                          document::Document *doc = engine.focused_doc();
                          if (doc == nullptr)
                            return sol::make_object(ts, sol::lua_nil);
                          return sol::make_object(ts, Doc_handle{&engine, doc});
                        });
  record_api_entry(manifest, "_internal.focused_doc", "", "doc");
}

} // namespace otter::script
