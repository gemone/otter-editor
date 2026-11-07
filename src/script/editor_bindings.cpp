#include "script/editor_bindings.h"

#include "script/doc_usertype.h"

namespace otter::script {

Editor_bindings::Editor_bindings(ScriptEngine &engine,
                                 std::vector<ApiEntry> *manifest)
    : engine_(engine), manifest_(manifest) {}

void Editor_bindings::bind_all(sol::state &lua) {
  // Closures capture copies bound to the engine object and the manifest
  // vector — never `this` (the binder dies when bind_all returns).
  ScriptEngine &engine = engine_;
  std::vector<ApiEntry> *manifest = manifest_;

  sol::table otter = lua["otter"].get_or_create<sol::table>();
  sol::table editor = otter["editor"].get_or_create<sol::table>();

  // The focused document as a doc object, or nil without one.
  editor.set_function("focused_doc",
                      [&engine](sol::this_state ts) -> sol::object {
                        document::Document *doc = engine.focused_doc();
                        if (doc == nullptr)
                          return sol::make_object(ts, sol::lua_nil);
                        return sol::make_object(ts, Doc_handle{&engine, doc});
                      });
  record_api_entry(manifest, "editor.focused_doc", "", "doc");

  editor.set_function("path", [&engine]() {
    Doc_handle self = focused_handle(engine);
    return doc_path(self);
  });
  record_api_entry(manifest, "editor.path", "", "string");

  editor.set_function("line_count", [&engine]() {
    Doc_handle self = focused_handle(engine);
    return doc_line_count(self);
  });
  record_api_entry(manifest, "editor.line_count", "", "number");
}

} // namespace otter::script
