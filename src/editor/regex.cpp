#include "editor/regex.h"

#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <utility>

namespace otter::editor {

// The header friends this class by name; it must live at namespace scope.
class Regex_program_access {
public:
  static pcre2_code *get(const Regex_program &p) { return p.code_; }
  static void set(Regex_program &p, pcre2_code *code, bool jit) {
    p.code_ = code;
    p.jit_ = jit;
  }
};

namespace {

bool word_byte(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_';
}

struct Callout_clock {
  std::chrono::steady_clock::time_point deadline;
  bool timed_out = false;
};

// Returning > 0 from a PCRE2 callout aborts the match. With
// PCRE2_AUTO_CALLOUT one callout runs per pattern item, which is what makes
// the wall-clock check effective during catastrophic backtracking.
int deadline_callout(pcre2_callout_block *, void *data) {
  auto *clock = static_cast<Callout_clock *>(data);
  if (std::chrono::steady_clock::now() >= clock->deadline) {
    clock->timed_out = true;
    return 1;
  }
  return 0;
}

} // namespace

Regex_program::~Regex_program() {
  if (code_ != nullptr)
    pcre2_code_free(code_);
}
Regex_program::Regex_program(Regex_program &&other) noexcept
    : code_(std::exchange(other.code_, nullptr)),
      jit_(std::exchange(other.jit_, false)) {}
Regex_program &Regex_program::operator=(Regex_program &&other) noexcept {
  if (this != &other) {
    if (code_ != nullptr)
      pcre2_code_free(code_);
    code_ = std::exchange(other.code_, nullptr);
    jit_ = std::exchange(other.jit_, false);
  }
  return *this;
}
bool Regex_program::valid() const { return code_ != nullptr; }
bool Regex_program::jit() const { return jit_; }
std::uint32_t Regex_program::group_count() const {
  std::uint32_t groups = 0;
  if (code_ != nullptr)
    pcre2_pattern_info(code_, PCRE2_INFO_CAPTURECOUNT, &groups);
  return groups;
}

Regex_program compile_regex(std::string_view pattern, bool case_sensitive,
                            bool literal, bool whole_word,
                            std::string &error) {
  Regex_program program;
  if (pattern.empty())
    return program; // invalid: the engine rejects empty queries up front
  error.clear();
  std::uint32_t flags = 0;
  if (literal)
    flags |= PCRE2_LITERAL;
  if (!case_sensitive)
    flags |= PCRE2_CASELESS;
  const auto compile_once = [&](std::uint32_t compile_flags,
                                pcre2_code **code_out) {
    pcre2_compile_context *context = nullptr;
    if (whole_word) {
      context = pcre2_compile_context_create(nullptr);
      if (context == nullptr)
        return static_cast<int>(PCRE2_ERROR_NOMEMORY);
      pcre2_set_compile_extra_options(context, PCRE2_EXTRA_MATCH_WORD);
    }
    int error_code = 0;
    PCRE2_SIZE error_offset = 0;
    pcre2_code *code = pcre2_compile(
        reinterpret_cast<PCRE2_SPTR>(pattern.data()), pattern.size(),
        compile_flags, &error_code, &error_offset, context);
    if (context != nullptr)
      pcre2_compile_context_free(context);
    *code_out = code;
    return error_code;
  };
  pcre2_code *code = nullptr;
  const int error_code = compile_once(flags, &code);
  if (code == nullptr) {
    PCRE2_UCHAR message[256];
    pcre2_get_error_message(error_code, message, sizeof(message));
    error = "Invalid regex: " +
            std::string(reinterpret_cast<const char *>(message));
    return program;
  }
  // JIT first: its first-byte fast-forward is the literal search engine.
  bool jit = pcre2_jit_compile(code, PCRE2_JIT_COMPLETE) == 0;
  if (!jit) {
    // Interpreter fallback compiled WITH the callout so the wall-clock
    // deadline (armed in scan_regex_window) still bounds a catastrophic
    // pattern — JIT cannot carry callouts.
    pcre2_code_free(code);
    code = nullptr;
    static_cast<void>(
        compile_once(flags | PCRE2_AUTO_CALLOUT | PCRE2_NO_JIT, &code));
    if (code == nullptr) {
      // PCRE2_LITERAL cannot carry callouts: keep the interpreter without
      // the deadline (a literal pattern cannot backtrack catastrophically;
      // the match/depth limits still bound it).
      static_cast<void>(compile_once(flags | PCRE2_NO_JIT, &code));
    }
    if (code == nullptr) {
      error = "Regex engine unavailable";
      return program;
    }
  }
  Regex_program_access::set(program, code, jit);
  return program;
}

Regex_window_result
scan_regex_window(const Regex_program &program, std::string_view text,
                  bool whole_word, bool bol, bool eol,
                  std::chrono::milliseconds deadline) {
  Regex_window_result out;
  const pcre2_code *code = Regex_program_access::get(program);
  if (code == nullptr || text.empty())
    return out;
  pcre2_match_context *context = pcre2_match_context_create(nullptr);
  if (context == nullptr)
    return out;
  using Context_ptr =
      std::unique_ptr<pcre2_match_context, decltype(&pcre2_match_context_free)>;
  const Context_ptr context_guard{context, &pcre2_match_context_free};

  Callout_clock clock{std::chrono::steady_clock::now() + deadline, false};
  if (!program.jit())
    pcre2_set_callout(context, deadline_callout, &clock);
  // Secondary guards for interpreters/builds where callouts are sparse.
  pcre2_set_match_limit(context, 10'000'000);
  pcre2_set_depth_limit(context, 10'000);

  // One match_data per window call: a PCRE2 code is safe to match from
  // several threads at once, each with its own ovector. (Caching it by
  // code pointer is WRONG — a freed program's address can be reused by a
  // different pattern, and the stale ovector then reports old captures.)
  const std::unique_ptr<pcre2_match_data, decltype(&pcre2_match_data_free)>
      match_data{pcre2_match_data_create_from_pattern(code, nullptr),
                 &pcre2_match_data_free};
  if (match_data == nullptr)
    return out; // allocation failed; the window reports no matches

  // Replacement backreferences address slots \0..\9; groups beyond 9 stay
  // out of reach of the replacement language. With no groups at all the
  // capture vector stays empty (a groupless pattern pays nothing).
  const std::uint32_t group_count = program.group_count();
  const std::uint32_t slots = std::min<std::uint32_t>(group_count, 9);

  const PCRE2_SIZE length = static_cast<PCRE2_SIZE>(text.size());
  PCRE2_SIZE offset = 0;
  std::uint32_t window_flags = 0;
  if (!bol)
    window_flags |= PCRE2_NOTBOL;
  if (!eol)
    window_flags |= PCRE2_NOTEOL;
  while (offset <= length) {
    const int rc = pcre2_match(code, reinterpret_cast<PCRE2_SPTR>(text.data()),
                               length, offset, window_flags, match_data.get(),
                               context);
    if (rc == PCRE2_ERROR_NOMATCH)
      break;
    if (rc == PCRE2_ERROR_CALLOUT || rc == PCRE2_ERROR_MATCHLIMIT ||
        rc == PCRE2_ERROR_DEPTHLIMIT) {
      out.timed_out = true;
      break;
    }
    if (rc < 0)
      break; // malformed input or an engine error: stop, keep what we have
    const PCRE2_SIZE *ovector = pcre2_get_ovector_pointer(match_data.get());
    const std::size_t start = ovector[0];
    const std::size_t end = ovector[1];
    const bool left_ok = start == 0 || !whole_word || !word_byte(text[start - 1]);
    const bool right_ok = end == text.size() || !whole_word || !word_byte(text[end]);
    if (left_ok && right_ok) {
      out.matches.push_back({start, end});
      if (slots > 0) {
        Regex_captures captures;
        captures.span[0] = {start, end};
        for (std::uint32_t group = 1; group <= slots; ++group)
          captures.span[group] = {ovector[2 * group], ovector[2 * group + 1]};
        out.captures.push_back(captures);
      }
    }
    // An empty match would repeat forever at the same offset.
    offset = end == start ? end + 1 : end;
  }
  out.timed_out = clock.timed_out || out.timed_out;
  return out;
}

Regex_result find_all_regex(std::string_view text, std::string_view pattern,
                            bool case_sensitive, bool whole_word,
                            std::chrono::milliseconds timeout) {
  Regex_result result;
  if (pattern.empty())
    return result;
  std::string error;
  Regex_program program =
      compile_regex(pattern, case_sensitive, /*literal=*/false, whole_word,
                    error);
  if (!program.valid()) {
    result.error = std::move(error);
    return result;
  }
  // Whole-word is compiled in (PCRE2_EXTRA_MATCH_WORD); the scalar check
  // would double-filter and is off here.
  Regex_window_result window =
      scan_regex_window(program, text, /*whole_word=*/false, /*bol=*/true,
                        /*eol=*/true, timeout);
  result.matches = std::move(window.matches);
  result.captures = std::move(window.captures);
  result.timed_out = window.timed_out;
  return result;
}

} // namespace otter::editor
