#include "script/property_bindings.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace otter::script {

Property_bindings::Property_bindings(ScriptEngine &engine,
                                     std::vector<ApiEntry> *manifest)
    : engine_(engine), manifest_(manifest) {}

void Property_bindings::bind_all(sol::state &lua) {
  // Closures capture a copy bound to the engine object, never `this`.
  ScriptEngine &engine = engine_;
  std::vector<ApiEntry> *manifest = manifest_;

  sol::table otter = lua["otter"].get_or_create<sol::table>();
  sol::table properties = otter["properties"].get_or_create<sol::table>();

  properties.set_function("add", [&engine](long long start, long long finish,
                                           sol::object face,
                                           sol::object rule_name) {
    // The render-phase gate (ruling 3): outside rendering there is no
    // frame collector to fill, so the call is an error.
    if (!engine.render_phase())
      throw std::invalid_argument("otter.properties.add outside rendering");
    std::size_t from = offset_arg(start, "start");
    std::size_t to = offset_arg(finish, "finish");
    if (from > to)
      std::swap(from, to);
    if (!face.is<std::string>() || face.as<std::string>().empty())
      throw std::invalid_argument("face must be a non-empty string");
    // The optional fourth argument names the rule that produced the
    // span (the rule driver passes its rule's name through apply's
    // extra argument; direct adds leave it nil for the empty name).
    std::string rule;
    if (!rule_name.is<sol::lua_nil_t>()) {
      if (!rule_name.is<std::string>())
        throw std::invalid_argument("rule_name must be a string");
      rule = rule_name.as<std::string>();
    }
    engine.frame_properties().push_back(
        Property_span{from, to, face.as<std::string>(), std::move(rule)});
  });
  record_api_entry(manifest, "properties.add",
                   "start:integer, finish:integer, face:string, rule_name?:"
                   "string",
                   "");
}

} // namespace otter::script
