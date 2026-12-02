#include "ui/output_view.h"

#include "render/theme.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <string_view>
#include <utility>

#include "render/render.h"
#include "ui/bind_defaults.h"
#include "ui/list_view.h"
#include "ui/metrics.h"
#include "ui/text_fit.h"

namespace otter::ui {

namespace {

// The ellipsis is U+2026, encoded explicitly so the source stays ASCII (the
// render backend draws it, not a font-substitution guess).
constexpr std::string_view kEllipsis = "\xe2\x80\xa6";
// Left pad inside the panel: the text should not touch the neighbour's edge.
constexpr float kOutputPad = 4.0f;
// A log line is unbounded (a plugin may print a whole minified file), but only
// the leading bytes can ever be on screen. Truncate the candidate to the same
// budget the editor draws with before fitting, so one pathological line cannot
// turn a frame into an unbounded text-measuring pass.
constexpr std::size_t kMaxRenderBytes = 4096;

bool starts_with_nocase(std::string_view text, std::string_view prefix) {
  if (text.size() < prefix.size())
    return false;
  for (std::size_t i = 0; i < prefix.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(text[i])) !=
        std::tolower(static_cast<unsigned char>(prefix[i])))
      return false;
  }
  return true;
}

// Log lines carry a level tag at the start ("[WARNING] ...", "error: ...").
// Colour the row by it so the output panel reads like a log instead of one
// undifferentiated block; untagged lines keep the plain text colour.
render::Color output_line_color(const render::StyleTable *styles,
                                std::string_view line) {
  if (starts_with_nocase(line, "[error]") || starts_with_nocase(line, "error:"))
    return resolve_color(styles, "diag.error", {224, 108, 117, 255});
  if (starts_with_nocase(line, "[warning]") ||
      starts_with_nocase(line, "warning:"))
    return resolve_color(styles, "diag.warning", {229, 192, 123, 255});
  if (starts_with_nocase(line, "[info]"))
    return resolve_color(styles, "diag.info", {97, 175, 239, 255});
  if (starts_with_nocase(line, "[debug]") ||
      starts_with_nocase(line, "[trace]"))
    return resolve_color(styles, "line.number", {120, 120, 120, 255});
  return chrome_color(styles, "panel", "output", "text", kLineNoCurFg);
}

} // namespace

Output_view::Output_view(std::size_t cap) : cap_(cap) {}

void Output_view::render(render::Backend &backend, const Rect &rect,
                         const Chrome &chrome) {
  // Always paint the background: an empty log is still a panel, and a toggle
  // must not leave whatever was underneath showing through.
  backend.draw_rect(rect.x, rect.y, rect.w, rect.h,
                    chrome_color(chrome.styles, "panel", "output", "background",
                                 kPanelBg));
  const float line_height = backend.line_height();
  const Measure metrics = measure(rect, line_height);
  viewport_rows_ = metrics.viewport_rows;
  if (rect.empty() || line_height <= 0.0f)
    return;

  const auto measure_text = [&backend](std::string_view text) {
    return backend.measure_text(text);
  };
  // Reserve the ellipsis's own advance so a truncated line still fits the
  // panel including the glyph that marks it truncated.
  const float ellipsis_width = backend.measure_text(kEllipsis);
  const float pad =
      chrome_metric(chrome.theme, "panel", "output", "pad", kOutputPad);
  const float x = rect.x + pad;
  const float available = rect.x + rect.w - x;
  if (available <= 0.0f)
    return;
  const std::size_t last = first_row_ + metrics.drawn_rows;
  for (std::size_t i = first_row_; i < last; ++i) {
    const float y = rect.y + static_cast<float>(i - first_row_) * line_height;
    // Bound the candidate first (on a code-point boundary); ellipsize below
    // then only ever walks the first kMaxRenderBytes bytes.
    std::string_view line = lines_[i];
    if (line.size() > kMaxRenderBytes)
      line = line.substr(0, text_fit::utf8_floor(line, kMaxRenderBytes));
    const text_fit::Ellipsized fitted =
        text_fit::ellipsize(line, available, ellipsis_width, measure_text);
    // An empty (or fully-clipped-away) line has nothing to paint.
    if (fitted.prefix.empty() && !fitted.truncated)
      continue;
    const render::Color colour = output_line_color(chrome.styles, lines_[i]);
    backend.draw_text(x, y, fitted.prefix, colour);
    // The ellipsis only fits when it is at least as narrow as the whole slot;
    // otherwise the line is simply clipped to nothing.
    if (fitted.truncated && ellipsis_width <= available)
      backend.draw_text(x + measure_text(fitted.prefix), y, kEllipsis, colour);
  }
}

Output_view::Measure Output_view::measure(const Rect &area, float line_height) {
  // A follower re-anchors to the tail; a scrolled-away view only re-clamps.
  // Resizing toggles the row count, not the follow mode. A degenerate rect has
  // no geometry, so the window is left untouched (the helper still reports a
  // one-row viewport for a follower's pre-layout state).
  if (!area.empty() && line_height > 0.0f) {
    const std::size_t viewport = std::max<std::size_t>(
        1, static_cast<std::size_t>(area.h / line_height));
    first_row_ = follow_ ? list_view::max_first_row(lines_.size(), viewport)
                         : list_view::clamp_first_row(first_row_, lines_.size(),
                                                      viewport);
  }
  return list_view::window(area, line_height, lines_.size(), first_row_);
}

void Output_view::update_metrics(render::Backend &backend, const Rect &rect) {
  const float line_height = backend.line_height();
  const Measure metrics = measure(rect, line_height);
  viewport_rows_ = metrics.viewport_rows;
}

void Output_view::bind_default_keys(const command::CommandRegistry &commands) {
  // The log speaks vim: j/k and the arrows nudge the view, the wheel does the
  // same, g g jumps to the top, G returns to the tail and Esc hands the
  // keyboard back to the editor. g g is a real prefix, so its pending state
  // is owned by this layer.
  static constexpr Binding kDefaults[] = {
      {"j", "output_scroll_down"},
      {"<down>", "output_scroll_down"},
      {"<wheel-down>", "output_scroll_down"},
      {"k", "output_scroll_up"},
      {"<up>", "output_scroll_up"},
      {"<wheel-up>", "output_scroll_up"},
      {"g g", "output_scroll_top"},
      {"G", "output_scroll_bottom"},
      {"<esc>", "focus_editor"},
  };
  bind_defaults(keymap_, commands, kDefaults);
}

void Output_view::append(std::string line) {
  lines_.push_back(std::move(line));
  if (lines_.size() > cap_) {
    // Drop the whole excess at the front once (O(n) but amortized against the
    // append that caused it, not per line). first_row_ tracks the same lines,
    // so shift it by exactly the number removed or the view jumps.
    const std::size_t drop = lines_.size() - cap_;
    lines_.erase(lines_.begin(),
                 lines_.begin() + static_cast<std::ptrdiff_t>(drop));
    first_row_ = first_row_ > drop ? first_row_ - drop : 0;
  }
  if (follow_)
    follow_tail();
  else
    first_row_ =
        list_view::clamp_first_row(first_row_, lines_.size(), viewport_rows_);
}

void Output_view::clear() {
  lines_.clear();
  first_row_ = 0;
  // An empty log is trivially at its tail: a fresh append should show up.
  follow_ = true;
}

void Output_view::scroll_rows(int delta) {
  if (delta < 0) {
    // Any explicit move up detaches from the tail, even if it cannot actually
    // move (already at the top): the user's intent is "stop following".
    follow_ = false;
    // The negation happens in 64-bit: -(INT_MIN) overflows a 32-bit int.
    const std::size_t step =
        static_cast<std::size_t>(-static_cast<long long>(delta));
    first_row_ = first_row_ > step ? first_row_ - step : 0;
    return;
  }
  if (delta > 0) {
    const std::size_t bottom =
        list_view::max_first_row(lines_.size(), viewport_rows_);
    first_row_ =
        list_view::clamp_first_row(first_row_ + static_cast<std::size_t>(delta),
                                   lines_.size(), viewport_rows_);
    // Reaching the bottom re-attaches following, so new output keeps showing.
    if (first_row_ >= bottom) {
      follow_ = true;
      first_row_ = bottom;
    }
  }
}

void Output_view::scroll_to_top() {
  first_row_ = 0;
  // When everything already fits, the top edge IS the tail; keep following so
  // the next append stays visible instead of scrolling the empty region.
  follow_ = lines_.size() <= viewport_rows_;
}

void Output_view::scroll_to_bottom() {
  follow_ = true;
  follow_tail();
}

void Output_view::follow_tail() {
  first_row_ = list_view::max_first_row(lines_.size(), viewport_rows_);
}

} // namespace otter::ui
