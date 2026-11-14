// PCRE2-backed regular-expression search. Byte-oriented like the literal
// matcher (no PCRE2_UTF), so offsets stay document bytes even for arbitrary
// content. The match loop installs an auto-callout: PCRE2 calls it while
// backtracking, and the callout aborts the match once the wall-clock
// deadline passes, so a pathological pattern cannot freeze the editor.
//
// Compile errors are returned as text (never thrown); a timed-out search
// keeps the matches found before the abort and sets `timed_out`.

#pragma once

#include <chrono>
#include <string>
#include <string_view>
#include <vector>

#include "editor/search.h"

namespace otter::editor {

struct Regex_result {
  std::vector<Search_match> matches;
  std::string error; // empty when the pattern compiled
  bool timed_out = false;
};

// Empty patterns produce no matches (the caller decides whether an empty
// query means "repeat the last search"). `whole_word` applies the same
// ASCII boundary rule as the literal matcher.
Regex_result find_all_regex(std::string_view text, std::string_view pattern,
                            bool case_sensitive, bool whole_word,
                            std::chrono::milliseconds timeout);

} // namespace otter::editor
