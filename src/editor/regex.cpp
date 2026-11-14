#include "editor/regex.h"

#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

#include <algorithm>
#include <chrono>

namespace otter::editor {

namespace {

// Compiled-pattern memo. PCRE2 codes are immutable after compile, and the
// live prompt recompiles the same pattern on every keystroke; the cache is
// capped because patterns come from one prompt at a time (oldest evicted).
// Single-threaded by contract, like the rest of the editor.
struct Compiled_key {
  std::string pattern;
  bool case_sensitive = false;
  bool operator==(const Compiled_key &) const = default;
};

constexpr std::size_t kCodeCacheLimit = 8;
std::vector<std::pair<Compiled_key,
                      std::unique_ptr<pcre2_code, decltype(&pcre2_code_free)>>>
    g_code_cache;

pcre2_code *acquire_code(std::string_view pattern, bool case_sensitive,
                         std::string *error) {
  for (const auto &entry : g_code_cache)
    if (entry.first.case_sensitive == case_sensitive &&
        entry.first.pattern == pattern)
      return entry.second.get();

  std::uint32_t compile_flags = PCRE2_AUTO_CALLOUT;
  if (!case_sensitive)
    compile_flags |= PCRE2_CASELESS;
  int error_code = 0;
  PCRE2_SIZE error_offset = 0;
  pcre2_code *code = pcre2_compile(reinterpret_cast<PCRE2_SPTR>(pattern.data()),
                                   pattern.size(), compile_flags, &error_code,
                                   &error_offset, nullptr);
  if (code == nullptr) {
    PCRE2_UCHAR message[256];
    pcre2_get_error_message(error_code, message, sizeof(message));
    *error = "Invalid regex: " +
             std::string(reinterpret_cast<const char *>(message));
    return nullptr;
  }
  if (g_code_cache.size() >= kCodeCacheLimit)
    g_code_cache.erase(g_code_cache.begin());
  g_code_cache.emplace_back(
      Compiled_key{std::string(pattern), case_sensitive},
      std::unique_ptr<pcre2_code, decltype(&pcre2_code_free)>(code,
                                                              pcre2_code_free));
  return code;
}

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

Regex_result find_all_regex(std::string_view text, std::string_view pattern,
                            bool case_sensitive, bool whole_word,
                            std::chrono::milliseconds timeout) {
  Regex_result result;
  if (pattern.empty())
    return result;

  std::uint32_t compile_flags = PCRE2_AUTO_CALLOUT;
  if (!case_sensitive)
    compile_flags |= PCRE2_CASELESS;

  int error_code = 0;
  PCRE2_SIZE error_offset = 0;
  pcre2_code *code = pcre2_compile(reinterpret_cast<PCRE2_SPTR>(pattern.data()),
                                   pattern.size(), compile_flags, &error_code,
                                   &error_offset, nullptr);
  if (code == nullptr) {
    PCRE2_UCHAR message[256];
    pcre2_get_error_message(error_code, message, sizeof(message));
    result.error = "Invalid regex: " +
                   std::string(reinterpret_cast<const char *>(message));
    return result;
  }

  pcre2_match_context *context = pcre2_match_context_create(nullptr);
  pcre2_match_data *match_data =
      pcre2_match_data_create_from_pattern(code, nullptr);
  if (context == nullptr || match_data == nullptr) {
    if (context != nullptr)
      pcre2_match_context_free(context);
    if (match_data != nullptr)
      pcre2_match_data_free(match_data);
    // `code` lives in the memo cache — never freed here.
    result.error = "Regex engine unavailable";
    return result;
  }

  Callout_clock clock{std::chrono::steady_clock::now() + timeout, false};
  pcre2_set_callout(context, deadline_callout, &clock);
  // Secondary guards for interpreters/builds where callouts are sparse.
  pcre2_set_match_limit(context, 10'000'000);
  pcre2_set_depth_limit(context, 10'000);

  // Replacement backreferences address slots \0..\9; groups beyond 9 stay
  // out of reach of the replacement language. With no groups at all the
  // parallel capture vector stays empty (a groupless pattern pays nothing).
  std::uint32_t group_count = 0;
  pcre2_pattern_info(code, PCRE2_INFO_CAPTURECOUNT, &group_count);
  const std::uint32_t slots = std::min<std::uint32_t>(group_count, 9);
  if (slots > 0)
    result.captures.reserve(result.matches.capacity());

  const PCRE2_SIZE length = static_cast<PCRE2_SIZE>(text.size());
  PCRE2_SIZE offset = 0;
  while (offset <= length) {
    const int rc = pcre2_match(code, reinterpret_cast<PCRE2_SPTR>(text.data()),
                               length, offset, 0, match_data, context);
    if (rc == PCRE2_ERROR_NOMATCH)
      break;
    if (rc == PCRE2_ERROR_CALLOUT || rc == PCRE2_ERROR_MATCHLIMIT ||
        rc == PCRE2_ERROR_DEPTHLIMIT) {
      result.timed_out = true;
      break;
    }
    if (rc < 0)
      break; // malformed input or an engine error: stop, keep what we have
    const PCRE2_SIZE *ovector = pcre2_get_ovector_pointer(match_data);
    const std::size_t start = ovector[0];
    const std::size_t end = ovector[1];
    const bool left_ok =
        start == 0 || !whole_word || !word_byte(text[start - 1]);
    const bool right_ok =
        end == text.size() || !whole_word || !word_byte(text[end]);
    if (left_ok && right_ok) {
      result.matches.push_back({start, end});
      if (slots > 0) {
        Regex_captures captures;
        captures.span[0] = {start, end};
        // PCRE2_UNSET is ~PCRE2_SIZE(0) — exactly k_no_group, and an unset
        // entry then expands to empty text in the replacement template.
        for (std::uint32_t group = 1; group <= slots; ++group)
          captures.span[group] = {ovector[2 * group], ovector[2 * group + 1]};
        result.captures.push_back(captures);
      }
    }
    // An empty match would repeat forever at the same offset.
    offset = end == start ? end + 1 : end;
  }
  // Once the deadline passes, the callout fails the current backtracking
  // branch; PCRE2 then keeps exploring the remaining branches (each dying at
  // the next callout) and reports NOMATCH. The flag, not the return code, is
  // the authoritative "we ran out of time" signal — OR it with the
  // match/depth-limit aborts so either guard keeps the timeout verdict.
  result.timed_out = clock.timed_out || result.timed_out;

  pcre2_match_data_free(match_data);
  pcre2_match_context_free(context);
  // The compiled code stays in the memo cache; it is immutable.
  return result;
}

} // namespace otter::editor
