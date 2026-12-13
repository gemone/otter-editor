#include "git/merge_markers.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <optional>
#include <string_view>

namespace otter::git {
namespace {

enum class Marker : std::uint8_t { none, ours, base, separator, theirs };

struct Line {
  std::size_t start = 0;
  std::size_t content_end = 0; // before '\n'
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

// Classifies a line from its first bytes alone: `head` holds up to eight raw
// bytes of the line (newline excluded), `content_len` its length saturated at
// eight. Exactly the 7-character prefixes; an eighth character repeating the
// marker character makes the line ordinary text (eight '<' is a divider).
Marker marker_from_head(std::string_view head, std::size_t content_len) {
  if (content_len < 7 || head.size() < 7)
    return Marker::none;
  const auto repeated = [&](char marker) {
    return content_len > 7 && head.size() > 7 && head[7] == marker;
  };
  if (head.starts_with("<<<<<<<") && !repeated('<'))
    return Marker::ours;
  if (head.starts_with("|||||||") && !repeated('|'))
    return Marker::base;
  if (head.starts_with("=======") && !repeated('='))
    return Marker::separator;
  if (head.starts_with(">>>>>>>") && !repeated('>'))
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

void Conflict_scan::feed(std::size_t offset, std::string_view chunk) {
  if (finished_ || chunk.empty())
    return;
  // The caller's chunks must tile the buffer: a gap would silently drop
  // marker lines between them.
  if (offset != next_offset_) {
    assert(offset == next_offset_ &&
           "Conflict_scan::feed offsets must be contiguous");
    return;
  }
  const char *const base = chunk.data();
  const std::size_t size = chunk.size();
  std::size_t i = 0;
  while (i < size) {
    if (line_len_ < 8) {
      // Still inside the line head: capture it byte by byte.
      const char c = base[i];
      if (c == '\n') {
        ++i;
        finalize(offset + i);
        line_start_ = offset + i;
        line_len_ = 0;
        head_len_ = 0;
        continue;
      }
      head_[head_len_++] = c;
      ++line_len_;
      ++i;
      continue;
    }
    // The head is full: only the newline matters for the rest of the line.
    const std::size_t newline = chunk.find('\n', i);
    if (newline == std::string_view::npos) {
      i = size;
      break;
    }
    i = newline + 1;
    finalize(offset + i);
    line_start_ = offset + i;
    line_len_ = 0;
    head_len_ = 0;
  }
  next_offset_ = offset + size;
}

void Conflict_scan::finalize(std::size_t line_next) {
  const Marker marker =
      marker_from_head(std::string_view(head_, head_len_), line_len_);
  switch (marker) {
  case Marker::ours:
    open_ = Candidate{};
    open_->begin = line_start_;
    break;
  case Marker::base:
    if (open_) {
      if (open_->separator != kNo_offset)
        open_.reset(); // misordered: base belongs before the separator
      else if (open_->base_start == kNo_offset)
        open_->base_start = line_start_;
    }
    break;
  case Marker::separator:
    if (open_) {
      if (open_->separator != kNo_offset)
        open_.reset(); // a second separator: never a partial region
      else
        open_->separator = line_start_;
    }
    break;
  case Marker::theirs:
    if (open_ && open_->separator != kNo_offset) {
      Conflict_region region;
      region.begin = open_->begin;
      region.ours_end = open_->base_start != kNo_offset ? open_->base_start
                                                        : open_->separator;
      region.separator = open_->separator;
      region.end = line_next;
      region.theirs_begin = line_start_;
      closed_.push_back(std::move(region));
    }
    open_.reset();
    break;
  case Marker::none:
    break;
  }
}

std::vector<Conflict_region> Conflict_scan::take() {
  std::vector<Conflict_region> out;
  out.swap(closed_);
  return out;
}

void Conflict_scan::finish() {
  if (finished_)
    return;
  finished_ = true;
  if (line_len_ == 0)
    return;
  // The trailing line has no newline: its `next` is EOF, exactly what
  // line_at reports at the end of a buffer.
  finalize(next_offset_);
  line_len_ = 0;
  head_len_ = 0;
}

std::vector<Conflict_region> find_conflict_regions(std::string_view text) {
  // One streaming pass feeds the whole buffer; labels (which the streaming
  // path deliberately never buffers) come from the text afterwards.
  Conflict_scan scan;
  scan.feed(0, text);
  scan.finish();
  std::vector<Conflict_region> regions = scan.take();
  for (Conflict_region &region : regions) {
    region.ours_label = marker_label(text, line_at(text, region.begin));
    region.theirs_label =
        marker_label(text, line_at(text, region.theirs_begin));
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
