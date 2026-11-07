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

  properties.set_function(
      "add", [&engine](long long start, long long finish, sol::object face) {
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
        // rule_name stays empty here; batch B's rule driver stamps the rule
        // that produced each span when it wraps apply.
        engine.frame_properties().push_back(
            Property_span{from, to, face.as<std::string>(), {}});
      });
  record_api_entry(manifest, "properties.add",
                   "start:number, finish:number, face:string", "");
}

} // namespace otter::script
