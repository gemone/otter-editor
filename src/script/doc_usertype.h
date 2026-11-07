// The doc usertype (ruling 6): the first-class document object Lua holds
// in a variable. Every object carries a Doc_handle — which engine it
// answers to (the render-phase write guard and the mode name come from
// there) plus the document it operates on — and every method goes through
// document::Document's own change pipeline (undo wiring swaps the channel
// in batch B).
//
// A3 limitation, on purpose: a document closed while a Lua object still
// refers to it leaves the handle dangling (the null-doc case throws; the
// closed-doc case is batch B's lifecycle wiring).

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
// handle constructed without a document; every method rejects it.
struct Doc_handle {
  ScriptEngine *engine = nullptr;
  document::Document *doc = nullptr;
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

// Registers the "doc" usertype binding the pinned method set. Called by
// ApiBindings::bind_all before any binder that pushes Doc_handle objects.
void register_doc_usertype(sol::state &lua);

// The focused document as a handle; throws "no focused document" when
// none. Shared by the otter.buffer sugar, editor bindings and the
// otter._internal getter.
Doc_handle focused_handle(ScriptEngine &engine);

} // namespace otter::script
