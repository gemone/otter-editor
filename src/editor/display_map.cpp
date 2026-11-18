#include "editor/display_map.h"

#include <algorithm>

namespace otter::editor {

Display_map::Display_map(Viewport &viewport) : viewport_(viewport) {}

void Display_map::set_rows(std::size_t rows) { rows_ = rows == 0 ? 1 : rows; }

void Display_map::set_rules(Wrap_rules rules) {
  // Preserve the anchor by byte, not by segment: a resize re-wraps lines,
  // and the segment number the old rules produced is meaningless afterwards.
  const std::uint32_t byte = line_exists(anchor_line_)
                                 ? segment_begin(anchor_line_, anchor_segment_)
                                 : 0;
  rules_ = rules;
  if (rules_.enabled)
    left_column_ = 0;
  wraps_.clear();
  anchor_segment_ = line_exists(anchor_line_)
                        ? segment_of(anchor_line_, byte).value_or(0)
                        : 0;
  clamp_anchor();
}

void Display_map::set_anchor(std::size_t line, std::uint32_t segment) {
  anchor_line_ = line;
  anchor_segment_ = segment;
  clamp_anchor();
}

Visual_row Display_map::anchor() const {
  Visual_row row;
  row.line = anchor_line_;
  row.segment = anchor_segment_;
  return row;
}

const Display_map::Line_wrap &Display_map::wrap_of(std::size_t line) {
  if (const auto it = wraps_.find(line); it != wraps_.end())
    return it->second;
  if (wraps_.size() >= kMaxCachedLines)
    wraps_.clear(); // crude bound: the cache is a scrolling aid, not a store
  Line_wrap wrap;
  if (line_exists(line))
    wrap.starts = wrap_line(viewport_.line_text(line), rules_);
  else
    wrap.starts.push_back(0);
  return wraps_.emplace(line, std::move(wrap)).first->second;
}

std::size_t Display_map::segment_count(std::size_t line) {
  return wrap_of(line).starts.size();
}

const std::vector<std::uint32_t> &Display_map::wrap_starts(std::size_t line) {
  return wrap_of(line).starts;
}

std::uint32_t Display_map::segment_begin(std::size_t line,
                                         std::uint32_t segment) {
  const std::vector<std::uint32_t> &starts = wrap_of(line).starts;
  return segment < starts.size() ? starts[segment] : 0;
}

std::uint32_t Display_map::segment_end(std::size_t line,
                                       std::uint32_t segment) {
  const std::vector<std::uint32_t> &starts = wrap_of(line).starts;
  if (segment + 1 < starts.size())
    return starts[segment + 1];
  if (!line_exists(line))
    return 0;
  const std::string_view text = viewport_.line_text(line);
  return static_cast<std::uint32_t>(
      std::min<std::size_t>(text.size(), rules_.max_bytes));
}

void Display_map::fill(std::size_t count, std::vector<Visual_row> &out) {
  out.clear();
  out.reserve(std::min<std::size_t>(count, 256));
  if (!line_exists(anchor_line_))
    return;
  std::size_t line = anchor_line_;
  std::uint32_t segment = anchor_segment_;
  for (std::size_t i = 0; i < count; ++i) {
    const std::size_t segments = segment_count(line);
    if (segment >= segments)
      break;
    Visual_row row;
    row.line = line;
    row.segment = segment;
    row.byte_begin = segment_begin(line, segment);
    row.byte_end = segment_end(line, segment);
    out.push_back(row);
    if (segment + 1 < segments) {
      ++segment;
    } else if (line_exists(line + 1)) {
      ++line;
      segment = 0;
    } else {
      break;
    }
  }
}

bool Display_map::advance() {
  if (anchor_segment_ + 1 < segment_count(anchor_line_)) {
    ++anchor_segment_;
    return true;
  }
  if (!line_exists(anchor_line_ + 1))
    return false;
  ++anchor_line_;
  anchor_segment_ = 0;
  return true;
}

bool Display_map::retreat() {
  if (anchor_segment_ > 0) {
    --anchor_segment_;
    return true;
  }
  if (anchor_line_ == 0)
    return false;
  --anchor_line_;
  anchor_segment_ = static_cast<std::uint32_t>(segment_count(anchor_line_) - 1);
  return true;
}

void Display_map::scroll_rows(int delta) {
  for (int i = 0; i < delta; ++i) {
    if (!advance())
      break;
  }
  for (int i = 0; i < -delta; ++i) {
    if (!retreat())
      break;
  }
  clamp_anchor();
}

void Display_map::scroll_columns(int delta) {
  if (rules_.enabled)
    return; // wrapped rows have no horizontal offset
  const std::int64_t target = static_cast<std::int64_t>(left_column_) +
                              static_cast<std::int64_t>(delta);
  left_column_ = target <= 0 ? 0 : static_cast<std::uint32_t>(target);
}

void Display_map::scroll_columns_to(std::int32_t column) {
  if (rules_.enabled)
    return;
  left_column_ = column <= 0 ? 0 : static_cast<std::uint32_t>(column);
}

void Display_map::ensure_caret_visible(std::size_t line,
                                       std::size_t byte_in_line) {
  if (!line_exists(line))
    return;
  const std::uint32_t segment = segment_of(line, byte_in_line).value_or(0);
  const auto before = [](std::size_t al, std::uint32_t as, std::size_t bl,
                         std::uint32_t bs) {
    return al < bl || (al == bl && as < bs);
  };
  const auto after = [](std::size_t al, std::uint32_t as, std::size_t bl,
                        std::uint32_t bs) {
    return al > bl || (al == bl && as > bs);
  };
  if (before(line, segment, anchor_line_, anchor_segment_)) {
    anchor_line_ = line;
    anchor_segment_ = segment;
    return;
  }
  // Walk a scratch cursor to the window's last row; the caret is inside
  // when it is not after it. Far carets take the direct path below (O(rows)
  // retreat instead of one advance per row).
  std::size_t last_line = anchor_line_;
  std::uint32_t last_segment = anchor_segment_;
  for (std::size_t i = 1; i < rows_; ++i) {
    if (last_segment + 1 < segment_count(last_line)) {
      ++last_segment;
    } else if (line_exists(last_line + 1)) {
      ++last_line;
      last_segment = 0;
    } else {
      break;
    }
  }
  if (!after(line, segment, last_line, last_segment))
    return;
  anchor_line_ = line;
  anchor_segment_ = segment;
  for (std::size_t i = 1; i < rows_; ++i) {
    if (!retreat())
      break;
  }
}

std::optional<std::uint32_t> Display_map::segment_of(std::size_t line,
                                                     std::size_t byte_in_line) {
  if (!line_exists(line))
    return std::nullopt;
  const std::vector<std::uint32_t> &starts = wrap_of(line).starts;
  // Compare in size_t: a >4 GiB line's offset must not be truncated to the
  // 32-bit break-offset element type.
  const auto it = std::upper_bound(
      starts.begin(), starts.end(), byte_in_line,
      [](std::size_t value, std::uint32_t start) { return value < start; });
  if (it == starts.begin())
    return 0;
  return static_cast<std::uint32_t>((it - starts.begin()) - 1);
}

std::optional<int> Display_map::row_of(std::size_t line,
                                       std::uint32_t segment) {
  if (!line_exists(line) || segment >= segment_count(line))
    return std::nullopt;
  if (line < anchor_line_ ||
      (line == anchor_line_ && segment < anchor_segment_))
    return std::nullopt;
  if (line == anchor_line_)
    return static_cast<int>(segment - anchor_segment_);
  // Rows left on the anchor line, then every wrapped row of the lines in
  // between, then the segment inside `line` itself.
  int row = static_cast<int>(segment_count(anchor_line_) - anchor_segment_);
  for (std::size_t l = anchor_line_ + 1; l < line; ++l) {
    if (!line_exists(l))
      return std::nullopt;
    row += static_cast<int>(segment_count(l));
  }
  return row + static_cast<int>(segment);
}

void Display_map::clamp_anchor() {
  if (!line_exists(anchor_line_)) {
    // The document shrank under the view: step back to the last real line.
    while (anchor_line_ > 0 && !line_exists(anchor_line_))
      --anchor_line_;
    anchor_segment_ = 0;
  }
  const std::size_t segments = segment_count(anchor_line_);
  if (anchor_segment_ >= segments)
    anchor_segment_ = static_cast<std::uint32_t>(segments - 1);
}

void Display_map::on_document_change(const document::Change &change) {
  // Same invalidation rule as Viewport: line numbers at and after the
  // first affected line no longer describe the same content.
  for (auto it = wraps_.begin(); it != wraps_.end();) {
    if (it->first >= change.first_line)
      it = wraps_.erase(it);
    else
      ++it;
  }
  clamp_anchor();
}

void Display_map::drop_all() {
  wraps_.clear();
  anchor_line_ = 0;
  anchor_segment_ = 0;
  left_column_ = 0;
}

} // namespace otter::editor
