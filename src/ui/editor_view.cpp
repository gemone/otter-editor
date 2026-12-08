#include <cstdio>

#include "ui/editor_view.h"

#include "render/theme.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <vector>

#include "document/property.h"
#include "editor/editor.h"
#include "editor/viewport.h"
#include "editor/whitespace.h"
#include "editor/wrap.h"
#include "render/render.h"
#include "render/segment.h"
#include "ui/metrics.h"

namespace otter::ui {

namespace {

// Inline composition: a cool tint with a hairline underline, distinct from
// document text but not as loud as syntax colors.
constexpr render::Color kPreeditFg{200, 220, 255, 255};
constexpr render::Color kPreeditUnderline{235, 235, 120, 255};
constexpr render::Color kCaretPrimary{235, 235, 120, 255};
constexpr render::Color kCaretSecondary{210, 210, 210, 140};

// A style table is always supplied by App; the fallback keeps a defensive
// default for the headless construction path.
const render::Style kFallbackStyle{};

struct Highlight {
  std::size_t first;
  std::size_t second;
  bool linewise;
};

} // namespace

Editor_view::Editor_view(const document::Document &doc,
                         const editor::Editor &editor, std::size_t view_slot)
    : doc_(&doc), editor_(&editor), viewport_(doc), view_slot_(view_slot),
      display_(viewport_) {}

void Editor_view::attach(const document::Document &doc,
                         const editor::Editor &editor, std::size_t view_slot,
                         editor::Visual_row scroll) {
  doc_ = &doc;
  editor_ = &editor;
  view_slot_ = view_slot;
  // The line cache and the anchor belong to the outgoing buffer; rebinding
  // drops them (the incoming anchor re-seats the window below).
  viewport_.rebind(doc);
  // The wrap cache and the per-buffer caches belong to the old buffer; the
  // anchor is the incoming buffer's own top row (a fresh one for a replaced
  // buffer).
  display_.rebind(viewport_, scroll);
  caret_line_ = kNoCaret;
  caret_byte_ = 0;
  caret_left_column_ = 0;
  caret_width_ = 0.0f;
  caret_rect_.reset();
  caret_moved_ = false;
  scrollbar_content_columns_ = 0;
  dragging_axis_ = Scroll_axis::none;
  gutter_capacity_ = 9;
  // The viewport's first_line mirror follows the anchor.
  sync_viewport();
}

void Editor_view::update_metrics(render::Backend &backend, const Rect &rect) {
  rect_ = rect;
  backend_ = &backend;
  line_h_ = backend.line_height();
  // The gutter tracks the line count's digit count and only ever grows:
  // crossing 9->10 or 99->100 widens it once, never back. Known lines only:
  // a streamed document discovers lines on demand.
  while (doc_->known_line_count() > gutter_capacity_)
    gutter_capacity_ *= 10;
  std::size_t digits = 1;
  for (std::size_t cap = gutter_capacity_; cap >= 10; cap /= 10)
    ++digits;
  // One measurement serves both the gutter's digit width and the wrap
  // column model below.
  const float zero = backend.measure_text("0");
  gutter_width_ = static_cast<float>(digits) * zero + kGutterPad + 4.0f;
  content_top_ = rect_.y + padding_.top;
  content_bottom_ = rect_.y + rect_.h - padding_.bottom;
  text_left_ = rect_.x + gutter_width_ + padding_.left;

  const auto rows = static_cast<std::size_t>(
      std::max(0.0f, (content_bottom_ - content_top_) / line_h_));
  rows_ = std::max<std::size_t>(1, rows);
  display_.set_rows(rows_);

  // Soft wrap, on by default: the column model measures the font's "0" once
  // per geometry pass. Re-wrapping every frame would clear the wrap cache
  // and re-anchor, so the rules are pushed only when they changed.
  editor::Wrap_rules rules;
  rules.enabled = wrap_enabled_;
  rules.columns = zero > 0.0f
                      ? static_cast<std::uint32_t>(
                            std::max(0.0f, rect_.x + rect_.w - padding_.right -
                                               text_left_) /
                            zero)
                      : 0;
  rules.tab_width = static_cast<std::uint8_t>(std::clamp(tab_width_, 1u, 32u));
  rules.max_bytes = editor::kMaxWrapBytes;
  rules.max_segments = 1024;
  if (!(rules == display_.rules())) {
    display_.set_rules(rules);
    // The caret prefix width depends on the row it sits in; a re-wrap can
    // move it to another segment.
    caret_line_ = kNoCaret;
    clamp_last_page();
    sync_viewport();
  }

  // Viewport clamps its line window against EOF with this count, so it must
  // be a document-line count: with wrap on, a page of `rows_` visual rows
  // spans fewer document lines, and the visual count would pull the first
  // line back past the last full page near EOF.
  display_.fill(rows_, rows_scratch_);
  const std::size_t doc_lines =
      rows_scratch_.empty()
          ? 1
          : rows_scratch_.back().line - rows_scratch_.front().line + 1;
  viewport_.set_geometry(doc_lines);
}

void Editor_view::render(render::Backend &backend, const Rect &rect,
                         const Chrome &chrome) {
  render(backend, rect, chrome, nullptr);
}

void Editor_view::render(render::Backend &backend, const Rect &rect,
                         const Chrome &chrome,
                         const document::PropertyIntervalTree *properties) {
  const render::StyleTable *styles = chrome.styles;
  backend_ = &backend;
  // Share ONE rect with the scrollbar pass: on the frame a resize is handled
  // (geometry runs before the event batch, draw after) the member could
  // otherwise lag the rect the text is drawn against.
  rect_ = rect;
  // Wrap-off rows can be longer than the panel: clip the whole pass to the
  // editor rect so the overflow never paints into the neighbour.
  backend.set_clip(rect.x, rect.y, rect.w, rect.h);
  const float line_h = line_h_;
  const editor::Cursor &cur = editor_->cursor(view_slot_);
  const auto selections = editor_->selections(view_slot_);
  const std::size_t caret_line = cur.line(*doc_);
  const std::size_t caret_byte = cur.byte();
  const std::size_t caret_in_line = byte_in_line(caret_line, caret_byte);
  const std::uint32_t caret_segment =
      display_.segment_of(caret_line, caret_in_line).value_or(0);

  caret_rect_.reset();
  caret_moved_ = false;
  display_.fill(rows_, rows_scratch_);

  const float win_right = rect.x + rect.w;

  // Chrome colors resolved once per frame: gutter numbers dim, the caret's
  // line brighter, and every 1px seam in the frame shares panel.separator.
  // The scrollbar colors are cached for render_overlay's repaint, so the
  // second bar pass never queries the theme again.
  const render::Color line_number_fg =
      resolve_color(styles, "line.number", kLineNoFg);
  const render::Color line_number_current_fg =
      resolve_color(styles, "line.number.current", kLineNoCurFg);
  const render::Color separator_fg =
      chrome_color(styles, "panel", "editor", "gutter.border",
                   resolve_color(styles, "panel.separator", kSeparator));
  const render::Color gutter_bg =
      chrome_color(styles, "panel", "editor", "gutter.background", kPanelBg);
  const render::Color search_bg =
      resolve_color(styles, "search.match", kSearchMatchBg);
  // Text selection: keyed like tree.selection/terminal.selection so a theme
  // restyles every selection wash together.
  const render::Color selection_bg =
      resolve_color(styles, "editor.selection", kSelectionBg);
  scrollbar_track_ = resolve_color(styles, "scrollbar.track", separator_fg);
  scrollbar_thumb_ = resolve_color(styles, "scrollbar.thumb", kLineNoFg);

  backend.draw_rect(rect.x, rect.y, gutter_width_, rect.h, gutter_bg);
  backend.draw_rect(rect.x + gutter_width_, rect.y, 1.0f, rect.h, separator_fg);

  // the caret line's band on every visual row it occupies (text area only —
  // the gutter keeps its own background)
  for (std::size_t i = 0; i < rows_scratch_.size(); ++i) {
    if (rows_scratch_[i].line != caret_line)
      continue;
    const float y = content_top_ + static_cast<float>(i) * line_h;
    backend.draw_rect(text_left_, y, win_right - text_left_, line_h,
                      resolve_color(styles, "line.current", kCurrentLineBg));
  }

  // Every selection paints its own range; the caret bar below may be
  // scrolled out of view while a selection is not. Ranges are computed
  // once per frame, not once per visual row.
  std::vector<Highlight> highlights;
  highlights.reserve(selections.size());
  for (const editor::Selection &sel : selections) {
    const auto [first, second] = sel.range(*doc_);
    if (second > first)
      highlights.push_back({first, second, sel.linewise});
  }

  std::vector<document::PropertySpan> props;
  // Markers are frame-constant; each row only needs the expansion itself.
  const editor::Whitespace_markers markers{whitespace_.tab, whitespace_.trail,
                                           whitespace_.eol, whitespace_.space};
  for (std::size_t i = 0; i < rows_scratch_.size(); ++i) {
    const editor::Visual_row &row = rows_scratch_[i];
    const float y = content_top_ + static_cast<float>(i) * line_h;
    const std::size_t ls = viewport_.line_offset(row.line);
    const Row_span span = row_span(row);
    const std::string_view text = span.text;
    const std::size_t begin = span.begin;
    const std::size_t row_ls = ls + begin;
    const std::size_t row_le = ls + span.end;
    const bool line_end = span.end >= viewport_.line_text(row.line).size();
    // Tabs never reach the font stack: the display text expands them to their
    // tab stops (blank by default, markers when configured). `lookup` maps
    // every source byte boundary to the drawn text, so selections, the caret
    // and hit testing all keep using document bytes.
    const editor::Expanded_row expanded = editor::expand_whitespace(
        text, line_end, span.column, tab_width_, markers);
    const auto drawn = [&](std::size_t from, std::size_t to) {
      const std::size_t f = expanded.lookup[from];
      const std::size_t t = expanded.lookup[to];
      return std::string_view(expanded.text).substr(f, t - f);
    };

    // line number, right-aligned in the gutter, only on the first segment;
    // the caret's line is brighter so the gutter and the current-line band
    // echo each other
    if (!row.continuation()) {
      // 24 bytes hold any decimal size_t; no heap allocation per row.
      char number_buf[24];
      const auto number_end = std::to_chars(
          number_buf, number_buf + sizeof(number_buf), row.line + 1);
      const std::string_view number(
          number_buf, static_cast<std::size_t>(number_end.ptr - number_buf));
      const float number_w = backend.measure_text(number);
      backend.draw_text(
          rect.x + gutter_width_ - kGutterPad - number_w, y, number,
          row.line == caret_line ? line_number_current_fg : line_number_fg);
    }

    // Search matches first (solid mark style): the current match is also
    // the selection, which paints over it and stays visually distinct.
    for (const Search_range &match : search_highlights_) {
      if (match.second <= row_ls || match.first >= row_le)
        continue;
      const std::size_t cs = std::max(match.first, row_ls) - row_ls;
      const std::size_t ce = std::min(match.second, row_le) - row_ls;
      const float x0 = text_left_ + backend.measure_text(drawn(0, cs));
      const float x1 = x0 + backend.measure_text(drawn(cs, ce));
      backend.draw_rect(x0, y, x1 - x0, line_h, search_bg);
    }

    // selection background under the text; the trailing '\n' of a full-line
    // selection is deliberately not painted, but a line mark reaches the
    // window edge so empty lines are visible too
    for (const Highlight &sel : highlights) {
      if (sel.linewise) {
        if (sel.second > row_ls && sel.first <= row_le)
          backend.draw_rect(text_left_, y, win_right - text_left_, line_h,
                            selection_bg);
        continue;
      }
      if (sel.second > row_ls && sel.first < row_le) {
        const std::size_t cs = std::max(sel.first, row_ls) - row_ls;
        const std::size_t ce = std::min(sel.second, row_le) - row_ls;
        const float x0 = text_left_ + backend.measure_text(drawn(0, cs));
        const float x1 = x0 + backend.measure_text(drawn(cs, ce));
        backend.draw_rect(x0, y, x1 - x0, line_h, selection_bg);
      }
    }

    // absolute doc bytes keep Segment::doc_offset absolute, so one draw
    // routine works for every visual row
    if (properties != nullptr)
      props = properties->query(row_ls, row_le);
    else
      props.clear();
    const auto segments = render::build_segments(text, row_ls, props, styles);

    // With an IME composition on the primary caret's visual row the preedit
    // is drawn inline at the caret and the tail shifts right by its width.
    const bool preedit_row = !frame_.preedit.empty() &&
                             row.line == caret_line &&
                             row.segment == caret_segment;
    std::size_t caret_in_row = 0;
    if (preedit_row)
      caret_in_row = caret_in_line <= begin
                         ? 0
                         : std::min(caret_in_line, span.end) - begin;
    float x = text_left_;
    auto draw_range = [&](std::size_t from, std::size_t to) {
      for (const render::Segment &segment : segments) {
        const std::size_t seg_start = segment.doc_offset;
        const std::size_t seg_end = seg_start + segment.text.size();
        const std::size_t start = std::max(seg_start, from);
        const std::size_t stop = std::min(seg_end, to);
        if (stop <= start)
          continue;
        const std::string_view part = drawn(start - row_ls, stop - row_ls);
        const render::Style &style =
            styles != nullptr ? styles->get(segment.style_id) : kFallbackStyle;
        const render::Color color{style.r, style.g, style.b, style.a};
        const float part_w = backend.measure_text(part);
        backend.draw_text(x, y, part, color);
        if (style.underline)
          backend.draw_rect(x, y + line_h - 2.0f, part_w, 1.0f, color);
        x += part_w;
      }
    };
    if (preedit_row) {
      draw_range(row_ls, row_ls + caret_in_row);
      const float pre_x = x;
      const float sel_x =
          pre_x +
          backend.measure_text(frame_.preedit.substr(0, frame_.preedit_cursor));
      const float sel_w = backend.measure_text(frame_.preedit.substr(
          frame_.preedit_cursor,
          frame_.preedit_sel_end - frame_.preedit_cursor));
      if (frame_.preedit_sel_end > frame_.preedit_cursor)
        backend.draw_rect(sel_x, y, sel_w, line_h, selection_bg);
      backend.draw_text(pre_x, y, frame_.preedit, kPreeditFg);
      const float pre_w = backend.measure_text(frame_.preedit);
      backend.draw_rect(pre_x, y + line_h - 2.0f, pre_w, 1.0f,
                        kPreeditUnderline);
      x += pre_w;
      draw_range(row_ls + caret_in_row, row_le);
    } else {
      draw_range(row_ls, row_le);
    }
    if (expanded.body < expanded.text.size()) {
      // The line-end marker follows everything drawn for the row (an IME
      // preedit at EOL shifts it right with the text).
      backend.draw_text(x, y,
                        std::string_view(expanded.text).substr(expanded.body),
                        line_number_fg);
    }
  }

  // caret: 2px bar at the cursor's visual row and column. Skipped while
  // scrolled out of view (wheel browsing past the caret) and while a
  // redirect state (M-x) owns the keyboard: the echo line draws its own
  // caret and takes the IME anchor with it.
  if (!frame_.echo_mode) {
    for (const editor::Selection &sel : selections) {
      const editor::Cursor &caret = sel.caret;
      const std::size_t line = caret.line(*doc_);
      const std::size_t cb = caret.byte();
      const bool is_primary = &sel == &selections.front();
      // The primary caret's segment was already computed for the preedit row
      // above; only secondary carets need their own byte_in_line/segment_of.
      const std::size_t in_line =
          is_primary ? caret_in_line : byte_in_line(line, cb);
      const std::uint32_t segment =
          is_primary ? caret_segment
                     : display_.segment_of(line, in_line).value_or(0);
      const auto it =
          std::find_if(rows_scratch_.begin(), rows_scratch_.end(),
                       [&](const editor::Visual_row &r) {
                         return r.line == line && r.segment == segment;
                       });
      if (it == rows_scratch_.end())
        continue;
      const std::size_t index =
          static_cast<std::size_t>(it - rows_scratch_.begin());
      const editor::Visual_row &row = *it;
      const Row_span span = row_span(row);
      const std::string_view row_text = span.text;
      const std::size_t caret_in_row =
          in_line <= span.begin
              ? 0
              : std::min(in_line - span.begin, row_text.size());
      // The caret is placed against the DRAWN text: a tab occupies its whole
      // stop (or its marker cell plus filler), not one glyph.
      const bool caret_line_end =
          span.end >= viewport_.line_text(row.line).size();
      const editor::Expanded_row expanded = editor::expand_whitespace(
          row_text, caret_line_end, span.column, tab_width_, markers);
      const auto drawn_slice = [&](std::size_t from, std::size_t to) {
        const std::size_t f = expanded.lookup[from];
        const std::size_t t = expanded.lookup[to];
        return std::string_view(expanded.text).substr(f, t - f);
      };
      float width = 0.0f;
      if (is_primary) {
        // caret prefix width: cached while (line, byte) is unchanged. A
        // horizontal scroll also invalidates it (the drawn prefix starts at a
        // later byte) but must NOT fire the cursor-move hook: the caret byte
        // did not move.
        const std::uint32_t left = display_.left_column();
        const bool caret_changed = caret_line_ != line || caret_byte_ != cb;
        const bool left_changed = caret_left_column_ != left;
        if (caret_changed || left_changed) {
          caret_line_ = line;
          caret_byte_ = cb;
          caret_left_column_ = left;
          if (caret_changed) {
            // The mergeable cursor hook (ruling 4) rides the cache edge: the
            // primary caret moved since the last frame.
            caret_moved_ = true;
          }
          caret_width_ = backend.measure_text(drawn_slice(0, caret_in_row));
        }
        width = caret_width_;
        // the preedit is drawn before the caret block: keep the bar at the
        // IME cursor inside the composition
        if (!frame_.preedit.empty())
          width += backend.measure_text(
              frame_.preedit.substr(0, frame_.preedit_cursor));
      } else {
        width = backend.measure_text(drawn_slice(0, caret_in_row));
      }
      const float caret_x = text_left_ + width;
      const float caret_y = content_top_ + static_cast<float>(index) * line_h;
      // Bar by default; block/underline are view settings configured from
      // Lua (otter.editor.set_caret). A block covers one character cell, so
      // it measures the glyph under the caret (or one mono cell at EOL) and
      // stays translucent enough to keep the glyph readable.
      // An unfocused primary caret draws as its character cell's outline
      // (the hollow rule below), so the cell width is measured for every
      // style, not just block.
      const bool hollow = !window_focused_ && is_primary;
      float caret_w = 2.0f;
      if (caret_style_ != Caret_style::bar || hollow) {
        std::size_t end = caret_in_row;
        if (end < row_text.size()) {
          ++end;
          while (end < row_text.size() &&
                 (static_cast<unsigned char>(row_text[end]) & 0xC0) == 0x80)
            ++end;
        }
        const float glyph =
            end > caret_in_row
                ? backend.measure_text(drawn_slice(caret_in_row, end))
                : 0.0f;
        caret_w = glyph > 0.0f ? glyph : backend.measure_text("M");
        if (caret_w <= 0.0f)
          caret_w = 2.0f;
      }
      if (hollow) {
        // The window holds no keyboard: the primary caret reads as its
        // character cell's outline whatever the configured style -- it
        // still says where the caret is without claiming focus.
        const render::Color edge{kCaretPrimary.r, kCaretPrimary.g,
                                 kCaretPrimary.b, 170};
        backend.draw_rect(caret_x, caret_y, caret_w, 1.0f, edge);
        backend.draw_rect(caret_x, caret_y + line_h - 1.0f, caret_w, 1.0f,
                          edge);
        backend.draw_rect(caret_x, caret_y, 1.0f, line_h, edge);
        backend.draw_rect(caret_x + caret_w - 1.0f, caret_y, 1.0f, line_h,
                          edge);
      } else {
        render::Color caret_color =
            is_primary ? kCaretPrimary : kCaretSecondary;
        if (caret_style_ == Caret_style::block)
          caret_color.a = is_primary ? 120 : 90;
        if (caret_style_ == Caret_style::underline) {
          backend.draw_rect(caret_x, caret_y + line_h - 2.0f, caret_w, 2.0f,
                            caret_color);
        } else {
          backend.draw_rect(caret_x, caret_y, caret_w, line_h, caret_color);
        }
      }

      if (is_primary)
        caret_rect_ = Rect{caret_x, caret_y, caret_w, line_h};
    }
  }

  // Overlay scrollbars paint last so they sit above text and caret (the
  // rightmost/bottom 10 px are theirs). App repaints them once more after the
  // panel seams (render_overlay), so a seam on the editor's leading pixel
  // cannot clip the bar's own corner.
  paint_scrollbars(backend);
  backend.clear_clip();
}

void Editor_view::paint_scrollbars(render::Backend &backend) {
  // rows_scratch_ holds the window the render pass just filled, so the bar
  // metrics reuse it (no second Display_map sweep).
  const Bar_state bars = bar_state(/*refresh=*/false);
  const auto lighten = [](render::Color c) -> render::Color {
    const auto up = [](std::uint8_t v) {
      return static_cast<std::uint8_t>(v + (255 - v) * 35 / 100);
    };
    return render::Color{up(c.r), up(c.g), up(c.b), c.a};
  };
  const auto paint_bar = [&](const Scrollbar_bar &bar, Scroll_axis axis) {
    if (!bar.visible)
      return;
    backend.draw_rect(bar.track.x, bar.track.y, bar.track.w, bar.track.h,
                      scrollbar_track_);
    const render::Color thumb =
        dragging_axis_ == axis ? lighten(scrollbar_thumb_) : scrollbar_thumb_;
    backend.draw_rect(bar.thumb.x, bar.thumb.y, bar.thumb.w, bar.thumb.h,
                      thumb);
  };
  paint_bar(bars.geo.vertical, Scroll_axis::vertical);
  paint_bar(bars.geo.horizontal, Scroll_axis::horizontal);
}

void Editor_view::render_overlay(render::Backend &backend) {
  // Chrome seams paint after every panel; repainting the bars on top keeps the
  // editor's scrollbar corner intact where a seam touches its leading pixel.
  // The colors were resolved by render() this frame.
  paint_scrollbars(backend);
}

Editor_view::Row_span
Editor_view::row_span(const editor::Visual_row &row) const {
  const std::string_view line = viewport_.line_text(row.line);
  std::size_t begin = std::min<std::size_t>(row.byte_begin, line.size());
  const std::size_t end = std::min<std::size_t>(row.byte_end, line.size());
  // Horizontal scroll (wrap off only): skip the first left_column columns
  // of the row. `begin` stays an absolute offset into the line, so the
  // selection/property/caret byte maths below is unchanged.
  const std::uint32_t left = display_.left_column();
  if (!display_.rules().enabled && left > 0 && begin == 0) {
    const std::uint32_t tab_width = std::clamp(tab_width_, 1u, 32u);
    std::size_t pos = 0;
    std::uint32_t col = 0;
    while (pos < end && col < left) {
      const char32_t cp = editor::next_code_point(line.substr(0, end), pos);
      // A tab expands to the next stop from the CURRENT column, exactly as
      // editor::line_columns measures it (keep the two in step).
      col += cp == U'\t' ? tab_width - (col % tab_width)
                         : editor::column_width(cp);
    }
    begin = std::min(pos, end);
    return {line.substr(begin, end - begin), begin, end, col};
  }
  return {line.substr(begin, end - begin), begin, end, 0};
}

void Editor_view::scroll_rows(int delta) {
  display_.scroll_rows(delta);
  clamp_last_page();
  sync_viewport();
}

void Editor_view::center_on_caret() {
  const editor::Cursor &caret = editor_->cursor(view_slot_);
  const std::size_t line = caret.line(*doc_);
  const std::size_t in_line = byte_in_line(line, caret.byte());
  display_.set_anchor(line, display_.segment_of(line, in_line).value_or(0));
  display_.scroll_rows(-static_cast<int>(rows_ / 2));
  clamp_last_page();
  sync_viewport();
}

void Editor_view::ensure_caret_visible() {
  const editor::Cursor &caret = editor_->cursor(view_slot_);
  const std::size_t line = caret.line(*doc_);
  const std::size_t in_line = byte_in_line(line, caret.byte());
  display_.ensure_caret_visible(line, in_line);
  sync_viewport();
}

void Editor_view::set_scroll_anchor(editor::Visual_row anchor) {
  display_.set_anchor(anchor.line, anchor.segment);
  clamp_last_page();
  sync_viewport();
}

std::size_t Editor_view::first_line() const { return display_.anchor().line; }

std::size_t Editor_view::last_visible_line() {
  display_.fill(rows_, rows_scratch_);
  if (rows_scratch_.empty())
    return display_.anchor().line;
  return rows_scratch_.back().line;
}

std::size_t Editor_view::byte_in_line(std::size_t line,
                                      std::size_t absolute_byte) {
  const std::size_t line_start = viewport_.line_offset(line);
  return absolute_byte >= line_start ? absolute_byte - line_start : 0;
}

std::size_t Editor_view::visible_rows() const { return rows_; }

std::size_t Editor_view::byte_at(float x, float y) {
  display_.fill(rows_, rows_scratch_);
  if (rows_scratch_.empty())
    return 0;
  // pixel -> visual row: rows are line_h tall under the top margin
  // (truncation is fine: negative rows clamp to 0); rows past the content
  // clamp onto the last drawn row, so bottom-margin clicks land there
  const auto row = static_cast<std::ptrdiff_t>((y - content_top_) / line_h_);
  const auto max_row = static_cast<std::ptrdiff_t>(rows_scratch_.size() - 1);
  const std::size_t index =
      static_cast<std::size_t>(std::clamp<std::ptrdiff_t>(row, 0, max_row));
  const editor::Visual_row &vr = rows_scratch_[index];
  const Row_span span = row_span(vr);
  const std::string_view text = span.text;
  const bool line_end = span.end >= viewport_.line_text(vr.line).size();
  const editor::Whitespace_markers markers{whitespace_.tab, whitespace_.trail,
                                           whitespace_.eol, whitespace_.space};
  const editor::Expanded_row expanded = editor::expand_whitespace(
      text, line_end, span.column, tab_width_, markers);

  // pixel -> byte column: walk UTF-8 characters (continuation bytes stay
  // with their lead byte); the caret goes on the left edge of the glyph
  // whose left half was clicked, past the end it sits at end-of-line. A tab
  // measures its whole expanded run, so a click inside the blanks lands on
  // one of its two boundaries.
  float px = x - text_left_;
  std::size_t byte = 0;
  while (px > 0.0f && byte < text.size()) {
    std::size_t next = byte + 1;
    while (next < text.size() &&
           (static_cast<unsigned char>(text[next]) & 0xC0) == 0x80)
      ++next;
    const std::size_t from = expanded.lookup[byte];
    const std::size_t to = expanded.lookup[next];
    const std::string_view glyph =
        std::string_view(expanded.text).substr(from, to - from);
    const float w = backend_ != nullptr ? backend_->measure_text(glyph) : 1.0f;
    if (px < w / 2.0f)
      break; // left half of the glyph: caret before it
    px -= w;
    byte = next;
  }
  return viewport_.line_offset(vr.line) + span.begin + byte;
}

std::vector<std::pair<std::size_t, std::size_t>>
Editor_view::block_ranges(std::size_t anchor_line, std::uint32_t anchor_col,
                          float x, float y) {
  // The moving corner rides byte_at, so it is clamped to the visible rows
  // exactly like a click (block v1 is window-clamped; no autoscroll).
  const std::size_t moving = byte_at(x, y);
  const auto [moving_line, moving_in_line] = doc_->offset_to_line_col(moving);
  const std::uint8_t tab =
      static_cast<std::uint8_t>(std::clamp(tab_width_, 1u, 32u));
  const std::string_view moving_text = viewport_.line_text(moving_line);
  // The corner byte's display column, from absolute column 0 (a wrapped
  // row's segment offset needs no left-column adjustment here).
  const std::uint32_t moving_col = editor::column_at_byte(
      moving_text, std::min(moving_in_line, moving_text.size()), tab);

  const std::size_t lo = std::min(anchor_line, moving_line);
  const std::size_t hi = std::max(anchor_line, moving_line);
  const std::uint32_t left = std::min(anchor_col, moving_col);
  const std::uint32_t right = std::max(anchor_col, moving_col);

  std::vector<std::pair<std::size_t, std::size_t>> ranges;
  for (std::size_t line = lo; line <= hi; ++line) {
    // Streamed documents discover lines on demand: the rect never runs
    // past EOF, so an absent line ends the walk (the range below, lo..hi,
    // can only exceed it near the streamed frontier).
    if (!viewport_.line_exists(line))
      break;
    const std::string_view text = viewport_.line_text(line);
    const std::uint32_t eol_col =
        editor::column_at_byte(text, text.size(), tab);
    // A line ending at/before the rect's left edge contributes nothing.
    if (eol_col <= left)
      continue;
    const std::size_t line_start = viewport_.line_offset(line);
    const std::size_t s = editor::byte_at_column(text, left, tab).value_or(0);
    // The right edge at/past the line's end (a short line, or the wrap
    // point inside the rect) selects to the line's end; the '\n' stays
    // out — line_text excludes it.
    const std::size_t e =
        editor::byte_at_column(text, right, tab).value_or(text.size());
    if (e <= s)
      continue; // zero-width row (right == left): nothing to materialize
    ranges.emplace_back(line_start + s, line_start + e);
  }
  return ranges;
}

void Editor_view::on_document_change(const document::Change &change) {
  // This body owns the line cache over the same document: both caches see
  // the edit before anything queries line text again.
  viewport_.on_change(change);
  display_.on_document_change(change);
  sync_viewport();
}

void Editor_view::set_search_highlights(std::vector<Search_range> ranges) {
  search_highlights_ = std::move(ranges);
}

void Editor_view::set_whitespace(Whitespace whitespace) {
  whitespace_ = std::move(whitespace);
  // The cached caret prefix/glyph width was measured with the old expansion;
  // the next render re-measures it.
  caret_line_ = kNoCaret;
}

void Editor_view::set_tab_width(std::uint32_t width) {
  tab_width_ = std::clamp(width, 1u, 32u);
  // A rules change re-wraps on the next geometry pass; the caret cache must
  // not survive the old column model in the meantime.
  caret_line_ = kNoCaret;
}

void Editor_view::sync_viewport() {
  // Display_map owns the anchor; Viewport::first_line stays the observable
  // mirror the rest of the App (and its tests) read.
  viewport_.set_first_line(display_.anchor().line);
}

void Editor_view::clamp_last_page() {
  // A page that ran past EOF is pulled back so the last page is full,
  // reproducing Viewport::scroll_by's clamp.
  display_.fill(rows_, rows_scratch_);
  if (rows_scratch_.size() < rows_)
    display_.scroll_rows(-static_cast<int>(rows_ - rows_scratch_.size()));
}

// -- overlay scrollbars -----------------------------------------------------

Scrollbar_input Editor_view::scrollbar_input(bool refresh) {
  Scrollbar_input in;
  in.panel = rect_;
  // One fill serves both axes' visible-span math. render() already filled
  // rows_scratch_ for its draw pass, so it passes refresh=false.
  if (refresh)
    display_.fill(rows_, rows_scratch_);

  const std::size_t total = doc_->byte_length();
  const std::size_t first_line = display_.anchor().line;
  const std::size_t first_byte = viewport_.line_offset(first_line);
  std::size_t last_byte = first_byte;
  if (!rows_scratch_.empty()) {
    const editor::Visual_row &last_row = rows_scratch_.back();
    // The span ends at the last VISIBLE visual row's byte_end, not the whole
    // line: with wrap on and a window ending mid-line, the rest of that line
    // is still below the fold, so counting the line's full length would
    // overstate the page (a long single line could look fully-visible and
    // hide the bar).
    last_byte = viewport_.line_offset(last_row.line) + last_row.byte_end;
    // A next line exists only after a terminator; line_exists is the cheap
    // proof, and byte_offset_of_line(last + 1) would scan to EOF (or throw)
    // on a streamed document.
    const std::size_t line_len = viewport_.line_text(last_row.line).size();
    if (last_row.byte_end >= line_len &&
        viewport_.line_exists(last_row.line + 1))
      ++last_byte;
  }
  const std::size_t span = last_byte > first_byte ? last_byte - first_byte : 0;
  // Vertical position/page are BYTE proportions, never visual-row counts:
  // wrapping must not change where a given byte sits on the bar.
  in.vertical_allowed = total > 0;
  in.vertical.position =
      total > 0 ? static_cast<float>(first_byte) / static_cast<float>(total)
                : 0.0f;
  in.vertical.page =
      total > 0 ? static_cast<float>(span) / static_cast<float>(total) : 1.0f;

  // Horizontal exists only with wrap off AND a measurable content width.
  const editor::Wrap_rules &rules = display_.rules();
  const bool nowrap = !rules.enabled && rules.columns > 0;
  in.horizontal_allowed = nowrap;
  in.horizontal.page = 1.0f; // hidden unless the content overflows the view
  scrollbar_content_columns_ = 0;
  if (nowrap) {
    const std::uint32_t content = horizontal_content();
    scrollbar_content_columns_ = content;
    if (content > 0) {
      in.horizontal.position = static_cast<float>(display_.left_column()) /
                               static_cast<float>(content);
      in.horizontal.page =
          static_cast<float>(rules.columns) / static_cast<float>(content);
    }
  }
  return in;
}

// Requires rows_scratch_ to hold the current window (scrollbar_input fills).
std::uint32_t Editor_view::horizontal_content() {
  const editor::Wrap_rules &rules = display_.rules();
  std::uint32_t content = 0;
  for (const editor::Visual_row &row : rows_scratch_)
    content = std::max(
        content, editor::line_columns(viewport_.line_text(row.line), rules));
  return content;
}

Editor_view::Bar_state Editor_view::bar_state(bool refresh) {
  Bar_state state;
  state.input = scrollbar_input(refresh);
  state.geo = compute_scrollbars(state.input);
  return state;
}

Scrollbar_geometry Editor_view::scrollbar_geometry() { return bar_state().geo; }

Scroll_axis Editor_view::scrollbar_hit(float x, float y) {
  return otter::ui::scrollbar_hit(scrollbar_geometry(), x, y);
}

void Editor_view::scrollbar_press(Scroll_axis axis, float x, float y) {
  if (axis == Scroll_axis::none)
    return;
  // A press behaves like the first drag step: the thumb jumps so its
  // centre sits under the pointer, then follows.
  dragging_axis_ = axis;
  scrollbar_drag(x, y);
}

void Editor_view::scrollbar_drag(float x, float y) {
  if (dragging_axis_ == Scroll_axis::none)
    return;
  const Bar_state state = bar_state();
  const Scrollbar_bar &bar = dragging_axis_ == Scroll_axis::vertical
                                 ? state.geo.vertical
                                 : state.geo.horizontal;
  if (!bar.visible)
    return;
  // A visually full thumb has no travel; mapping a pointer to it would land
  // on fraction 0 and snap the view to the top, so treat it as a no-op.
  if (scrollbar_travel(bar, dragging_axis_) <= 0.0f)
    return;
  const float pointer = dragging_axis_ == Scroll_axis::vertical ? y : x;
  const float frac =
      otter::ui::scrollbar_fraction(bar, dragging_axis_, pointer);

  if (dragging_axis_ == Scroll_axis::vertical) {
    // Fraction -> byte over the FREE byte range (everything but the final
    // page), then byte -> line -> anchor. Segment 0: a bar drag is a
    // document-level jump, not a wrap-segment one.
    const std::size_t total = doc_->byte_length();
    const float page = std::clamp(state.input.vertical.page, 0.0f, 1.0f);
    const double byte = static_cast<double>(frac) *
                        static_cast<double>(1.0f - page) *
                        static_cast<double>(total);
    const auto target =
        std::min<std::size_t>(static_cast<std::size_t>(byte), total);
    const std::size_t line = doc_->offset_to_line_col(target).first;
    display_.set_anchor(line, 0);
  } else {
    // Content width was cached by bar_state()'s scrollbar_input sweep.
    const std::uint32_t content = scrollbar_content_columns_;
    const std::uint32_t view = display_.rules().columns;
    const std::uint32_t max_left = content > view ? content - view : 0;
    const auto target = static_cast<std::int32_t>(
        std::lround(static_cast<float>(frac) * static_cast<float>(max_left)));
    display_.scroll_columns_to(target);
  }
  clamp_last_page();
  sync_viewport();
}

void Editor_view::scrollbar_release() { dragging_axis_ = Scroll_axis::none; }

void Editor_view::scroll_columns(int delta) { display_.scroll_columns(delta); }

void Editor_view::scroll_columns_to(std::int32_t column) {
  display_.scroll_columns_to(column);
}

} // namespace otter::ui
