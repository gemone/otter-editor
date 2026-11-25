#include "script/buffer_bindings.h"

namespace otter::script {

namespace {

// The sugar wrappers share one shape: build the focused-document handle,
// then forward to the shared implementations in doc_usertype.cpp. The
// deduction peels the Doc_handle off each method's signature, so the
// wrapper takes only the user arguments — one method list shared with
// the usertype registration (the pinned set, spec §4).
template <class R, class Head, class... Rest>
void bind_sugar(R (*fn)(Head, Rest...), sol::table &table, ScriptEngine &engine,
                const char *name) {
  table.set_function(name, [&engine, fn](Rest... args) -> R {
    Doc_handle self = focused_handle(engine);
    return fn(self, std::move(args)...);
  });
}

} // namespace

Buffer_bindings::Buffer_bindings(ScriptEngine &engine,
                                 std::vector<ApiEntry> *manifest)
    : engine_(engine), manifest_(manifest) {}

// One line per pinned method, each paired with its manifest row — the
// set MUST match the usertype's exactly (spec §4: the sugar's method set
// IS the doc usertype method set).
void Buffer_bindings::bind_all(sol::state &lua) {
  sol::table otter = lua["otter"].get_or_create<sol::table>();
  sol::table buffer = otter["buffer"].get_or_create<sol::table>();

  bind_sugar(&doc_line, buffer, engine_, "line");
  record_api_entry(manifest_, "buffer.line", "line:integer", "string");
  bind_sugar(&doc_line_count, buffer, engine_, "line_count");
  record_api_entry(manifest_, "buffer.line_count", "", "integer");
  bind_sugar(&doc_path, buffer, engine_, "path");
  record_api_entry(manifest_, "buffer.path", "", "string");
  bind_sugar(&doc_byte_length, buffer, engine_, "byte_length");
  record_api_entry(manifest_, "buffer.byte_length", "", "integer");
  bind_sugar(&doc_line_start_byte, buffer, engine_, "line_start_byte");
  record_api_entry(manifest_, "buffer.line_start_byte", "line:integer",
                   "integer");
  bind_sugar(&doc_line_end_byte, buffer, engine_, "line_end_byte");
  record_api_entry(manifest_, "buffer.line_end_byte", "line:integer",
                   "integer");
  bind_sugar(&doc_text_in_range, buffer, engine_, "text_in_range");
  record_api_entry(manifest_, "buffer.text_in_range",
                   "start:integer, finish:integer", "string");
  bind_sugar(&doc_insert, buffer, engine_, "insert");
  record_api_entry(manifest_, "buffer.insert", "offset:integer, text:string",
                   "");
  bind_sugar(&doc_erase, buffer, engine_, "erase");
  record_api_entry(manifest_, "buffer.erase", "offset:integer, length:integer",
                   "");
  bind_sugar(&doc_line_of_offset, buffer, engine_, "line_of_offset");
  record_api_entry(manifest_, "buffer.line_of_offset", "offset:integer",
                   "integer");
  bind_sugar(&doc_offset_of_line, buffer, engine_, "offset_of_line");
  record_api_entry(manifest_, "buffer.offset_of_line", "line:integer",
                   "integer");
  bind_sugar(&doc_is_dirty, buffer, engine_, "is_dirty");
  record_api_entry(manifest_, "buffer.is_dirty", "", "boolean");
  bind_sugar(&doc_revision, buffer, engine_, "revision");
  record_api_entry(manifest_, "buffer.revision", "", "integer");
  bind_sugar(&doc_grammar, buffer, engine_, "grammar");
  record_api_entry(manifest_, "buffer.grammar", "", "string");
  bind_sugar(&doc_language, buffer, engine_, "language");
  record_api_entry(manifest_, "buffer.language", "", "string");
}

} // namespace otter::script
