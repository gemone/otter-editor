#include "script/doc_usertype.h"

#include "app/app.h"
#include "document/document.h"
#include "script/mode_manager.h"

#include <stdexcept>
#include <utility>
#include <vector>

namespace otter::script {

namespace {

// The null-doc rejection every method starts with.
const document::Document &checked(const Doc_handle &self) {
  if (self.doc == nullptr)
    throw std::invalid_argument("doc object has no document");
  return *self.doc;
}

// The write path: the same null check plus the render-phase guard
// (ruling 3) — buffer writes throw while rendering, so a rule's apply
// cannot mutate the buffer mid-frame.
document::Document &checked_writable(Doc_handle &self) {
  if (self.engine->render_phase())
    throw std::invalid_argument("buffer is read-only during rendering");
  // The per-buffer latch (a generated diff side, V3): direct doc writes
  // from rules and built-in commands must not bypass it, or a read-only
  // buffer could be edited into a state that saves refuse and closes trap.
  app::App *app = self.engine->app();
  if (app != nullptr && app->document_read_only(*self.doc))
    throw std::invalid_argument("buffer is read-only");
  return const_cast<document::Document &>(checked(self));
}

// The major mode name (mode_stack[0], "" when the document has none) —
// batch A answers grammar() and language() from it.
std::string major_mode_of(const Doc_handle &self) {
  const std::vector<std::string> stack =
      self.engine->mode_manager()->mode_stack(*self.doc);
  return stack.empty() ? std::string{} : stack.front();
}

} // namespace

std::size_t doc_line_count(const Doc_handle &self) {
  return checked(self).line_count();
}

std::string doc_line(const Doc_handle &self, long long line) {
  return checked(self).line_at(offset_arg(line, "line"));
}

std::string doc_path(const Doc_handle &self) {
  return std::string(self.engine->path_of(self.doc));
}

std::size_t doc_byte_length(const Doc_handle &self) {
  return checked(self).byte_length();
}

std::size_t doc_line_start_byte(const Doc_handle &self, long long line) {
  return checked(self).byte_offset_of_line(offset_arg(line, "line"));
}

std::size_t doc_line_end_byte(const Doc_handle &self, long long line) {
  const document::Document &doc = checked(self);
  const std::size_t index = offset_arg(line, "line");
  // The line's content length excludes the newline, so start + content
  // is the byte just past the line — text_in_range(start, end) yields it.
  return doc.byte_offset_of_line(index) + doc.line_at(index).size();
}

std::string doc_text_in_range(const Doc_handle &self, long long start,
                              long long finish) {
  return checked(self).text_in_range(offset_arg(start, "start"),
                                     offset_arg(finish, "finish"));
}

void doc_insert(Doc_handle &self, long long offset, std::string_view text) {
  self.engine->require_permission(Permission::document_write, "buffer.insert");
  checked_writable(self).insert(offset_arg(offset, "offset"), text);
}

void doc_erase(Doc_handle &self, long long offset, long long length) {
  self.engine->require_permission(Permission::document_write, "buffer.erase");
  checked_writable(self).erase(offset_arg(offset, "offset"),
                               offset_arg(length, "length"));
}

std::size_t doc_line_of_offset(const Doc_handle &self, long long offset) {
  return checked(self).offset_to_line_col(offset_arg(offset, "offset")).first;
}

std::size_t doc_offset_of_line(const Doc_handle &self, long long line) {
  return checked(self).byte_offset_of_line(offset_arg(line, "line"));
}

bool doc_is_dirty(const Doc_handle &self) { return checked(self).modified(); }

std::uint64_t doc_revision(const Doc_handle &self) {
  return checked(self).revision();
}

std::string doc_grammar(const Doc_handle &self) { return major_mode_of(self); }

std::string doc_language(const Doc_handle &self) { return major_mode_of(self); }

// Registers the "doc" usertype binding the pinned method set — one
// set_function per pinned method, no extras (spec §4). Each method also
// lands in the manifest as "doc:method" so `otter._internal.api_manifest`
// stays the single source of truth over the whole otter.* surface.
void register_doc_usertype(sol::state &lua, std::vector<ApiEntry> *manifest) {
  sol::usertype<Doc_handle> doc_type = lua.new_usertype<Doc_handle>("doc");
  doc_type.set("line", &doc_line);
  record_api_entry(manifest, "doc:line", "line:integer", "string");
  doc_type.set("line_count", &doc_line_count);
  record_api_entry(manifest, "doc:line_count", "", "integer");
  doc_type.set("path", &doc_path);
  record_api_entry(manifest, "doc:path", "", "string");
  doc_type.set("byte_length", &doc_byte_length);
  record_api_entry(manifest, "doc:byte_length", "", "integer");
  doc_type.set("line_start_byte", &doc_line_start_byte);
  record_api_entry(manifest, "doc:line_start_byte", "line:integer", "integer");
  doc_type.set("line_end_byte", &doc_line_end_byte);
  record_api_entry(manifest, "doc:line_end_byte", "line:integer", "integer");
  doc_type.set("text_in_range", &doc_text_in_range);
  record_api_entry(manifest, "doc:text_in_range",
                   "start:integer, finish:integer", "string");
  doc_type.set("insert", &doc_insert);
  record_api_entry(manifest, "doc:insert", "offset:integer, text:string", "");
  doc_type.set("erase", &doc_erase);
  record_api_entry(manifest, "doc:erase", "offset:integer, length:integer", "");
  doc_type.set("line_of_offset", &doc_line_of_offset);
  record_api_entry(manifest, "doc:line_of_offset", "offset:integer", "integer");
  doc_type.set("offset_of_line", &doc_offset_of_line);
  record_api_entry(manifest, "doc:offset_of_line", "line:integer", "integer");
  doc_type.set("is_dirty", &doc_is_dirty);
  record_api_entry(manifest, "doc:is_dirty", "", "boolean");
  doc_type.set("revision", &doc_revision);
  record_api_entry(manifest, "doc:revision", "", "integer");
  doc_type.set("grammar", &doc_grammar);
  record_api_entry(manifest, "doc:grammar", "", "string");
  doc_type.set("language", &doc_language);
  record_api_entry(manifest, "doc:language", "", "string");
}

// The focused document as a handle; throws "no focused document" when
// none. Shared by the otter.buffer sugar, editor bindings and the
// otter._internal getter.
Doc_handle focused_handle(ScriptEngine &engine) {
  document::Document *doc = engine.focused_doc();
  if (doc == nullptr)
    throw std::invalid_argument("no focused document");
  return Doc_handle{&engine, doc};
}

} // namespace otter::script