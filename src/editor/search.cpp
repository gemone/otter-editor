#include "editor/search.h"

#include <cstring>

namespace otter::editor {

namespace {

char folded(char c) {
  return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
}

// Next position >= `from` whose byte matches the query's first byte (either
// case when folding). CRT memchr is the vectorized base on all three
// platforms; case folding runs it twice and keeps the nearer hit.
std::size_t next_candidate(std::string_view text, std::size_t from,
                           char first, bool fold) {
  if (from >= text.size())
    return std::string_view::npos;
  const void *hit = std::memchr(text.data() + from, first, text.size() - from);
  if (fold) {
    const char twin = first >= 'a' && first <= 'z'
                          ? static_cast<char>(first - ('a' - 'A'))
                          : (first >= 'A' && first <= 'Z'
                                 ? static_cast<char>(first + ('a' - 'A'))
                                 : first);
    if (const void *hit2 =
            std::memchr(text.data() + from, twin, text.size() - from)) {
      const std::size_t p2 = static_cast<std::size_t>(static_cast<const char *>(
                                      hit2) - text.data());
      if (hit == nullptr ||
          p2 < static_cast<std::size_t>(static_cast<const char *>(hit) -
                                        text.data()))
        return p2;
    }
  }
  if (hit == nullptr)
    return std::string_view::npos;
  return static_cast<std::size_t>(static_cast<const char *>(hit) - text.data());
}

bool word_byte(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_';
}

bool equal_at(std::string_view text, std::size_t at, std::string_view query,
              bool case_sensitive) {
  for (std::size_t i = 0; i < query.size(); ++i) {
    const char a = text[at + i];
    const char b = query[i];
    if (case_sensitive ? a != b : folded(a) != folded(b))
      return false;
  }
  return true;
}

} // namespace

std::vector<Search_match> find_all(std::string_view text,
                                   std::string_view query, bool case_sensitive,
                                   bool whole_word) {
  std::vector<Search_match> matches;
  if (query.empty() || text.size() < query.size())
    return matches;
  std::size_t at = 0;
  const std::size_t last = text.size() - query.size();
  while (at <= last) {
    const std::size_t candidate = next_candidate(
        text, at, query[0], /*fold=*/!case_sensitive);
    if (candidate == std::string_view::npos || candidate > last)
      return matches;
    at = candidate;
    if (equal_at(text, at, query, case_sensitive)) {
      const std::size_t end = at + query.size();
      const bool left_ok = at == 0 || !whole_word || !word_byte(text[at - 1]);
      const bool right_ok =
          end == text.size() || !whole_word || !word_byte(text[end]);
      if (left_ok && right_ok) {
        matches.push_back({at, end});
        at = end; // non-overlapping
        continue;
      }
    }
    ++at;
  }
  return matches;
}

bool chars_equal(char text, char query, bool case_sensitive) {
  return case_sensitive ? text == query : folded(text) == folded(query);
}

bool has_upper_ascii(std::string_view query) {
  for (const char c : query)
    if (c >= 'A' && c <= 'Z')
      return true;
  return false;
}

std::optional<std::size_t>
next_match_index(const std::vector<Search_match> &matches, std::size_t from,
                 bool forward) {
  if (matches.empty())
    return std::nullopt;
  if (forward) {
    for (std::size_t i = 0; i < matches.size(); ++i) {
      if (matches[i].start >= from)
        return i;
    }
    return 0; // wrap
  }
  for (std::size_t i = matches.size(); i-- > 0;) {
    if (matches[i].end <= from)
      return i;
  }
  return matches.size() - 1; // wrap
}

std::optional<std::size_t>
current_match_index(const std::vector<Search_match> &matches, std::size_t first,
                    std::size_t second) {
  if (matches.empty())
    return std::nullopt;
  for (std::size_t i = 0; i < matches.size(); ++i) {
    if (matches[i].start <= first && matches[i].end >= second &&
        (matches[i].start != matches[i].end))
      return i;
  }
  return next_match_index(matches, first, /*forward=*/true);
}

} // namespace otter::editor
