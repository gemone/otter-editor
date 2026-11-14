// PCRE2-backed regular-expression search. Byte-oriented like the literal
// matcher (no PCRE2_UTF), so offsets stay document bytes even for arbitrary
// content. The match loop installs an auto-callout: PCRE2 calls it while
// backtracking, and the callout aborts the match once the wall-clock
// deadline passes, so a pathological pattern cannot freeze the editor.
//
// Compile errors are returned as text (never thrown); a timed-out search
// keeps the matches found before the abort and sets `timed_out`.

#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "editor/search.h"

namespace otter::editor {

// One match's capture spans, addressed by the replacement language: index 0
// is the whole match (\0), 1..9 are the pattern's capture groups (\1..\9).
// An unset group carries {k_no_group, k_no_group} (expands to empty text);
// spans are document byte offsets.
constexpr std::size_t k_no_group = static_cast<std::size_t>(-1);

struct Regex_captures {
  // Default = every slot unset, so a partial fill never exposes garbage.
  std::array<std::pair<std::size_t, std::size_t>, 10> span = [] {
    std::array<std::pair<std::size_t, std::size_t>, 10> unset{};
    unset.fill({k_no_group, k_no_group});
    return unset;
  }();
};

// Capture sets parallel Regex_result::matches (same size when the pattern
// has capturing groups, empty otherwise — a groupless pattern pays nothing).
struct Regex_result {
  std::vector<Search_match> matches;
  std::vector<Regex_captures> captures;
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
