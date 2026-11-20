// Literal search over a document text: non-overlapping matches, ASCII
// case folding, no regex (v1). Kept pure (no Document/Editor dependency) so
// the App can recompute matches after every edit without hidden state.
//
// Matches are byte ranges into the searched text; the caller owns
// navigation (next/previous) and replacement.

#pragma once

#include <cstddef>
#include <optional>
#include <string_view>
#include <vector>

namespace otter::editor {

struct Search_match {
  std::size_t start = 0;
  std::size_t end = 0; // exclusive
};

// Every non-overlapping occurrence, left to right. An empty query yields
// no matches. `case_sensitive` compares bytes exactly; otherwise ASCII
// letters fold to lower case (non-ASCII bytes compare exactly, so a
// multi-byte code point still matches itself).
//
// The App's search path now compiles literal queries through PCRE2
// (compile_regex with PCRE2_LITERAL); this scanner remains as the
// independent literal reference the tests compare against.
std::vector<Search_match> find_all(std::string_view text,
                                   std::string_view query,
                                   bool case_sensitive = false,
                                   bool whole_word = false);

// Byte comparison under the search's case mode (ASCII folding only).
bool chars_equal(char text, char query, bool case_sensitive);

// True when `query` contains an ASCII upper-case letter. The App uses it for
// smart case: an all-lowercase query searches case-insensitively, a query
// with any upper-case letter searches exactly.
bool has_upper_ascii(std::string_view query);

// Index of the match to move to from a caret at `from`: the first match
// starting at/after it (forward), or the last match ending at/before it
// (backward), wrapping at either end. Nullopt when there is no match.
std::optional<std::size_t>
next_match_index(const std::vector<Search_match> &matches, std::size_t from,
                 bool forward);

// Index of the match a selection [first, second) names: an exact match when
// one is selected, else the first match at/after `first`. Used by replace-
// one after a search jump. Nullopt when no match exists.
std::optional<std::size_t>
current_match_index(const std::vector<Search_match> &matches, std::size_t first,
                    std::size_t second);

} // namespace otter::editor
