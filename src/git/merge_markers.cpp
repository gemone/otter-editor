#include "git/merge_markers.h"

#include <algorithm>
#include <string_view>

namespace otter::git {
namespace {

enum class Marker : std::uint8_t { none, ours, base, separator, theirs };

struct Line {
  std::size_t start = 0;
  std::size_t content_end = 0; // before '\n' (and '\r' when CRLF)
  std::size_t next = 0;        // after '\n', or text.size() at EOF
};

Line line_at(std::string_view text, std::size_t start) {
  const std::size_t newline = text.find('\n', start);
  Line line;
  line.start = start;
  line.content_end = newline == std::string_view::npos ? text.size() : newline;
  line.next =
      newline == std::string_view::npos ? text.size() : newline + 1;
  return line;
}

bool has_prefix(std::string_view text, std::size_t start,
                std::string_view prefix) {
  return start <= text.size() && prefix.size() <= text.size() - start &&
         text.substr(start, prefix.size()) == prefix;
}

// True when the 8th character repeats the marker character: eight '<' (or
// eight '=') is ordinary text, never a 7-character marker.
bool repeated_eighth(std::string_view text, const Line &line, char marker) {
  return line.content_end > line.start + 7 && text[line.start + 7] == marker;
}

Marker marker_at(std::string_view text, const Line &line) {
  if (line.content_end - line.start < 7)
    return Marker::none;
  if (has_prefix(text, line.start, "<<<<<<<") &&
      !repeated_eighth(text, line, '<'))
    return Marker::ours;
  if (has_prefix(text, line.start, "|||||||") &&
      !repeated_eighth(text, line, '|'))
    return Marker::base;
  if (has_prefix(text, line.start, "=======") &&
      !repeated_eighth(text, line, '='))
    return Marker::separator;
  if (has_prefix(text, line.start, ">>>>>>>") &&
      !repeated_eighth(text, line, '>'))
    return Marker::theirs;
  return Marker::none;
}

// The label after the 7-byte prefix. Git writes a separator space before it;
// a marker line with no label (a bare '<<<<<<<') yields empty text.
std::string marker_label(std::string_view text, const Line &line) {
  std::size_t start = line.start + 7;
  std::size_t end = line.content_end;
  if (end > start && text[end - 1] == '\r')
    --end;
  if (start < end && text[start] == ' ')
    ++start;
  return std::string(text.substr(start, end - start));
}

std::size_t after_line(std::string_view text, std::size_t line_start) {
  const std::size_t newline = text.find('\n', line_start);
  return newline == std::string_view::npos ? text.size() : newline + 1;
}

// Start of the line that ends at `end` (an end-marker line's newline or EOF).
std::size_t line_start_before(std::string_view text, std::size_t end) {
  std::size_t pos = std::min(end, text.size());
  if (pos > 0 && text[pos - 1] == '\n')
    --pos;
  while (pos > 0 && text[pos - 1] != '\n')
    --pos;
  return pos;
}

std::string slice(std::string_view text, std::size_t begin, std::size_t end) {
  begin = std::min(begin, text.size());
  end = std::min(std::max(end, begin), text.size());
  return std::string(text.substr(begin, end - begin));
}

} // namespace

std::vector<Conflict_region> find_conflict_regions(std::string_view text) {
  std::vector<Conflict_region> regions;
  std::size_t pos = 0;
  while (pos < text.size()) {
    const Line first = line_at(text, pos);
    if (marker_at(text, first) != Marker::ours) {
      pos = first.next;
      continue;
    }

    // The ours section runs to the separator; a diff3 base marker inside it
    // ends the ours bytes and starts the base bytes.
    std::size_t base_start = std::string_view::npos;
    std::size_t separator_start = std::string_view::npos;
    bool malformed = false;
    for (std::size_t q = first.next; q < text.size();) {
      const Line line = line_at(text, q);
      const Marker marker = marker_at(text, line);
      if (marker == Marker::separator) {
        separator_start = line.start;
        break;
      }
      if (marker == Marker::ours || marker == Marker::theirs) {
        malformed = true; // out of order before the separator
        break;
      }
      if (marker == Marker::base && base_start == std::string_view::npos)
        base_start = line.start;
      q = line.next;
    }
    if (malformed || separator_start == std::string_view::npos) {
      pos = first.next; // never a partial region
      continue;
    }

    const Line separator_line = line_at(text, separator_start);
    std::size_t end = std::string_view::npos;
    Line end_line;
    for (std::size_t q = separator_line.next; q < text.size();) {
      const Line line = line_at(text, q);
      if (marker_at(text, line) == Marker::theirs) {
        end_line = line;
        end = line.next;
        break;
      }
      q = line.next;
    }
    if (end == std::string_view::npos) {
      pos = first.next; // unclosed
      continue;
    }

    Conflict_region region;
    region.begin = first.start;
    region.ours_end = base_start != std::string_view::npos ? base_start
                                                           : separator_start;
    region.separator = separator_start;
    region.end = end;
    region.ours_label = marker_label(text, first);
    region.theirs_label = marker_label(text, end_line);
    regions.push_back(std::move(region));
    pos = end;
  }
  return regions;
}

bool has_conflict_markers(std::string_view text) {
  return !find_conflict_regions(text).empty();
}

std::string accept_replacement(std::string_view text,
                               const Conflict_region &region,
                               Accept_side side) {
  std::string ours;
  std::string theirs;
  if (side == Accept_side::ours || side == Accept_side::both) {
    const std::size_t from = after_line(text, region.begin);
    ours = slice(text, from, region.ours_end);
  }
  if (side == Accept_side::theirs || side == Accept_side::both) {
    const std::size_t from = after_line(text, region.separator);
    const std::size_t to = line_start_before(text, region.end);
    theirs = slice(text, from, to);
  }
  if (side == Accept_side::ours)
    return ours;
  if (side == Accept_side::theirs)
    return theirs;
  return ours + theirs;
}

} // namespace otter::git
