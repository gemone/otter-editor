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

struct pcre2_real_code_8; // the widths-specific struct pcre2.h typedefs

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

// Owning compiled pattern. PCRE2 codes are immutable after compile and
// safe for CONCURRENT matching from several threads — each thread pairs
// the code with its own match_data (scan_regex_window keeps one per
// thread). The type is complete only where pcre2.h is included; the
// members live in regex.cpp.
class Regex_program {
public:
  Regex_program() = default;
  ~Regex_program();
  Regex_program(Regex_program &&) noexcept;
  Regex_program &operator=(Regex_program &&) noexcept;
  bool valid() const;
  // True when the code is JIT-compiled (the scan then skips the callout
  // deadline; the match/depth limits still bound it).
  bool jit() const;
  // Capture-group count of the pattern (0 when invalid).
  std::uint32_t group_count() const;

private:
  friend class Regex_program_access; // keeps the code pointer managed here
  pcre2_real_code_8 *code_ = nullptr;
  bool jit_ = false;
};

// Compile `pattern`; on failure the program is invalid() and `error` holds
// the PCRE2 message. Empty patterns produce an invalid program.
//
// `literal` treats the pattern as plain text (PCRE2_LITERAL): the unified
// engine compiles literal queries through the same PCRE2 path as regexes,
// so JIT's first-byte fast-forward replaces a bespoke literal scanner.
// Whole-word is a scan-time boundary filter (scan_regex_window), not a
// compile option: the documented rule is "neither side is an ASCII letter,
// digit, or underscore", which differs from wrapping the pattern in \b.
//
// JIT: the program is JIT-compiled when possible (PCRE2_JIT_COMPLETE). A
// JIT code cannot carry the callout deadline (JIT ignores callouts), so a
// pattern whose JIT compile fails falls back to an interpreter program
// compiled WITH PCRE2_AUTO_CALLOUT, and scan_regex_window arms the
// wall-clock deadline for it.
Regex_program compile_regex(std::string_view pattern, bool case_sensitive,
                            bool literal, std::string &error);

// One window scan (the background engine's unit). Non-overlapping matches,
// the whole-word rule (neither side may be an ASCII letter, digit or
// underscore — literal and regex queries alike), and the boundary flags:
// `bol`/`eol` say whether this window's start/end coincide with the
// document's — ^ and $ anchor to the document, so later windows pass
// PCRE2_NOTBOL and the last one PCRE2_NOTEOL. Matches longer than the
// window are skipped (they straddle both windows' keep-ranges).
struct Regex_window_result {
  std::vector<Search_match> matches;
  std::vector<Regex_captures> captures; // empty for groupless patterns
  bool timed_out = false;
};
Regex_window_result scan_regex_window(const Regex_program &program,
                                      std::string_view text, bool whole_word,
                                      bool bol, bool eol,
                                      std::chrono::milliseconds deadline);

} // namespace otter::editor
