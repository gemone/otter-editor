#include "script/ts_bindings.h"

#include "syntax/syntax.h"

namespace otter::script {

Ts_bindings::Ts_bindings(ScriptEngine &engine, std::vector<ApiEntry> *manifest)
    : engine_(engine), manifest_(manifest) {}

void Ts_bindings::bind_all(sol::state &lua) {
  // Closures capture copies bound to the engine object and the manifest
  // vector — never `this` (the binder dies when bind_all returns).
  ScriptEngine &engine = engine_;
  std::vector<ApiEntry> *manifest = manifest_;

  sol::table otter = lua["otter"].get_or_create<sol::table>();
  sol::table ts = otter["ts"].get_or_create<sol::table>();

  // The focused document's syntax spans for [start, finish): the same
  // rows App::draw consumes (memoized by the engine; a range outside the
  // parsed window is clamped by the engine itself). No engine, no syntax
  // chain, or an inverted range answers an empty table.
  ts.set_function("spans", [&engine](sol::this_state ts_state, long long start,
                                     long long finish) {
    sol::state_view view(ts_state);
    sol::table out = view.create_table();
    syntax::Syntax_engine *syntax = engine.syntax();
    if (syntax == nullptr || engine.focused_doc() == nullptr)
      return out;
    if (start < 0 || finish < start)
      return out;
    int index = 1;
    for (const syntax::Span &span :
         syntax->highlight_spans(static_cast<std::size_t>(start),
                                 static_cast<std::size_t>(finish))) {
      sol::table row = view.create_table();
      row["start"] = static_cast<long long>(span.start_byte);
      row["finish"] = static_cast<long long>(span.end_byte);
      row["scope"] = std::string(span.scope);
      out[index++] = row;
    }
    return out;
  });
  record_api_entry(manifest, "ts.spans", "start:integer, finish:integer",
                   "table");
}

} // namespace otter::script
