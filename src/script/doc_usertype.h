// The doc usertype (ruling 6): the first-class document object Lua holds
// in a variable. Every object carries a Doc_handle — which engine it
// answers to (the render-phase write guard and the mode name come from
// there) plus the document it operates on — and every method goes through
// document::Document's own change pipeline.
//
// Lifecycle: a document closed while a Lua object still refers to it is
// nulled out (engine::on_document_closed walks the live handles), so the
// old object throws "doc object has no document" instead of touching the
// replacement buffer.

#pragma once

#include "script/api_bindings.h"
#include "script/script.h"

#include <sol/sol.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace otter::script {

// The payload every doc usertype object carries. `doc` is null only for a
// handle constructed without a document — or one whose document CLOSED
// (on_document_closed nulls it out), which every method then rejects, so
// a Lua-held object can never touch a replaced buffer.
// Registration: every constructed handle joins its engine's live list
// (track_doc_handle) and leaves it in its destructor (untrack), so the
// engine can null them in bulk when a document closes.
struct Doc_handle {
  ScriptEngine *engine = nullptr;
  document::Document *doc = nullptr;

  Doc_handle() = default;
  Doc_handle(ScriptEngine *owner, document::Document *document)
      : engine(owner), doc(document) {
    if (engine != nullptr)
      engine->track_doc_handle(this);
  }
  Doc_handle(const Doc_handle &other) : engine(other.engine), doc(other.doc) {
    if (engine != nullptr)
      engine->track_doc_handle(this);
  }
  Doc_handle &operator=(const Doc_handle &other) {
    if (this == &other)
      return *this;
    if (engine != nullptr)
      engine->untrack_doc_handle(this);
    engine = other.engine;
    doc = other.doc;
    if (engine != nullptr)
      engine->track_doc_handle(this);
    return *this;
  }
  ~Doc_handle() {
    if (engine != nullptr)
      engine->untrack_doc_handle(this);
  }
};

// -- the pinned method set (spec §4) ---------------------------------------
// One free function per method. The usertype and the otter.buffer sugar
// bind exactly this list; all line numbers and byte offsets are 0-based,
// matching document::Document. Out-of-range arguments surface as
// std::out_of_range from Document, which sol2 reports as a script error.

std::size_t doc_line_count(const Doc_handle &self);
std::string doc_line(const Doc_handle &self, long long line);
std::string doc_path(const Doc_handle &self);
std::size_t doc_byte_length(const Doc_handle &self);
std::size_t doc_line_start_byte(const Doc_handle &self, long long line);
// The byte just past the line's last content byte (the newline is NOT
// included), so text_in_range(start_byte, end_byte) returns the line.
std::size_t doc_line_end_byte(const Doc_handle &self, long long line);
std::string doc_text_in_range(const Doc_handle &self, long long start,
                              long long finish);
void doc_insert(Doc_handle &self, long long offset, std::string_view text);
void doc_erase(Doc_handle &self, long long offset, long long length);
// The line containing `offset` — a newline byte belongs to its own line.
std::size_t doc_line_of_offset(const Doc_handle &self, long long offset);
std::size_t doc_offset_of_line(const Doc_handle &self, long long line);
bool doc_is_dirty(const Doc_handle &self);
std::uint64_t doc_revision(const Doc_handle &self);
// Batch A: both return the major mode name (mode_stack[0], "" when the
// document has none). grammar() moves to the LanguageRegistry in batch C.
std::string doc_grammar(const Doc_handle &self);
std::string doc_language(const Doc_handle &self);

// Registers the "doc" usertype binding the pinned method set, recording
// each method as a "doc:method" manifest row (params list the explicit
// arguments — colon calls pass the object itself). Called by
// ApiBindings::bind_all before any binder that pushes Doc_handle objects.
void register_doc_usertype(sol::state &lua, std::vector<ApiEntry> *manifest);

// The focused document as a handle; throws "no focused document" when
// none. Shared by the otter.buffer sugar, editor bindings and the
// otter._internal getter.
Doc_handle focused_handle(ScriptEngine &engine);

} // namespace otter::script
