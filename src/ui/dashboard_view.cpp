#include "ui/dashboard_view.h"

#include <algorithm>
#include <utility>

#include "ui/bind_defaults.h"
#include "ui/list_view.h"
#include "ui/text_fit.h"
#include "ui/metrics.h"
#include "render/theme.h"

namespace otter::ui {

namespace {

// Section headers and the title share one dim colour; the theme can
// override both through the panel.dashboard.* keys.
render::Color dim_color(const render::StyleTable *styles) {
  return resolve_color(styles, "line.number", {120, 120, 120, 255});
}

} // namespace

Dashboard_view::Dashboard_view(std::string id) : id_(std::move(id)) {}

constexpr std::string_view kTagline = "the otter editor";

void Dashboard_view::set_title(std::string title, std::string footer) {
  title_ = std::move(title);
  footer_ = std::move(footer);
}

void Dashboard_view::set_rows(std::vector<Row> rows) {
  rows_ = std::move(rows);
  selected_ = 0;
  first_ = 0;
  clamp_selection();
}

void Dashboard_view::clamp_selection() {
  if (rows_.empty()) {
    selected_ = 0;
    return;
  }
  if (selected_ >= rows_.size())
    selected_ = rows_.size() - 1;
  // A rebuild parks the selection past the section header.
  if (rows_[selected_].action < 0)
    list_next();
}

const Dashboard_view::Row *Dashboard_view::selected_row() const {
  if (selected_ >= rows_.size())
    return nullptr;
  const Row &row = rows_[selected_];
  return row.action >= 0 ? &row : nullptr;
}

void Dashboard_view::list_next() {
  if (rows_.empty())
    return;
  for (std::size_t step = 1; step <= rows_.size(); ++step) {
    const std::size_t at = (selected_ + step) % rows_.size();
    if (rows_[at].action >= 0) {
      selected_ = at;
      return;
    }
  }
}

void Dashboard_view::list_prev() {
  if (rows_.empty())
    return;
  for (std::size_t step = 1; step <= rows_.size(); ++step) {
    const std::size_t at = (selected_ + rows_.size() - step) % rows_.size();
    if (rows_[at].action >= 0) {
      selected_ = at;
      return;
    }
  }
}

void Dashboard_view::list_activate() {
  if (const Row *row = selected_row())
    if (activate_)
      activate_(*row);
}

void Dashboard_view::bind_default_keys(
    const command::CommandRegistry &commands) {
  static constexpr Binding kDefaults[] = {
      {"<down>", "dashboard_next"},  {"j", "dashboard_next"},
      {"<up>", "dashboard_prev"},    {"k", "dashboard_prev"},
      {"<ret>", "dashboard_activate"},
      {"<wheel-down>", "dashboard_next"},
      {"<wheel-up>", "dashboard_prev"},
  };
  bind_defaults(keymap_, commands, kDefaults);
}

bool Dashboard_view::on_mouse_press(float local_x, float local_y,
                                    unsigned /*clicks*/, std::uint8_t /*mods*/) {
  if (line_h_ <= 0.0f || viewport_rows_ == 0)
    return false;
  const auto hit = list_view::row_at(local_y - rows_top_, line_h_, first_,
                                     rows_.size());
  if (!hit)
    return false;
  if (rows_[*hit].action < 0)
    return false; // headers select nothing
  selected_ = *hit;
  list_activate();
  return true;
}

void Dashboard_view::render(render::Backend &backend, const Rect &rect,
                            const Chrome &chrome) {
  const render::Color bg =
      chrome_color(chrome.styles, "panel", "dashboard", "background",
                   kPanelBg);
  backend.draw_rect(rect.x, rect.y, rect.w, rect.h, bg);
  // The selection band follows the theme (panel.dashboard.selection) so a
  // light theme can pick a wash that actually reads on its background.
  const render::Color sel =
      chrome_color(chrome.styles, "panel", "dashboard", "selection",
                   kCurrentLineBg);
  const float line_h = backend.line_height();
  if (line_h <= 0.0f)
    return;
  const float pad = 12.0f;
  const float x = rect.x + pad;
  const float footer_y = rect.y + rect.h - line_h - 6.0f;
  // The logo (an SVG rasterized through render::rasterize_svg) centers at
  // the top under the tagline when the panel is tall enough and the
  // backend has image textures; a short panel or an image-less backend
  // falls back to the compact title so the rows always fit.
  float top = rect.y + 6.0f;
  bool drew_logo = false;
  if (rect.h >= line_h * 10 && !logo_.pixels.empty()) {
    if (logo_id_ == 0)
      logo_id_ = backend.create_image(logo_.pixels.data(), logo_.width,
                                      logo_.height);
    if (logo_id_ != 0) {
      const float target_h = std::min(line_h * 7.0f, rect.h * 0.22f);
      const float target_w =
          logo_.height > 0
              ? target_h * static_cast<float>(logo_.width) / logo_.height
              : target_h;
      backend.draw_image(logo_id_, rect.x + (rect.w - target_w) * 0.5f, top,
                         target_w, target_h);
      top += target_h;
      const float tag_w = backend.measure_text(kTagline);
      backend.draw_text(rect.x + (rect.w - tag_w) * 0.5f, top + line_h * 0.25f,
                        kTagline, dim_color(chrome.styles));
      top += line_h * 2;
      drew_logo = true;
    }
  }
  if (!drew_logo) {
    backend.draw_text(x, top, title_, kLineNoCurFg);
    top += line_h * 2;
  }
  const float rows_top_screen = top;
  rows_top_ = rows_top_screen - rect.y; // press hit-test is rect-local
  line_h_ = line_h;
  viewport_rows_ = footer_y > rows_top_screen
                       ? static_cast<std::size_t>((footer_y - rows_top_screen) /
                                                  line_h)
                       : 0;
  const std::size_t count = rows_.size();
  first_ = list_view::clamp_first_row(first_, count, viewport_rows_);
  if (viewport_rows_ > 0 && selected_ < first_)
    first_ = selected_;
  if (viewport_rows_ > 0 && selected_ >= first_ + viewport_rows_)
    first_ = selected_ - viewport_rows_ + 1;
  const float dots_w = backend.measure_text("\xe2\x80\xa6");
  for (std::size_t i = 0; i < viewport_rows_ && first_ + i < count; ++i) {
    const std::size_t index = first_ + i;
    const Row &row = rows_[index];
    const float y = rows_top_screen + static_cast<float>(i) * line_h;
    const bool header = row.action < 0;
    if (index == selected_ && !header)
      backend.draw_rect(rect.x, y, rect.w, line_h, sel);
    const render::Color color =
        header ? dim_color(chrome.styles)
               : chrome_color(chrome.styles, "panel", "dashboard", "text",
                              kLineNoCurFg);
    // The detail column wins the right edge; the label truncates on a
    // code-point boundary with an ellipsis instead of overlapping it.
    const float detail_w =
        row.detail.empty() ? 0.0f : backend.measure_text(row.detail);
    std::string label = row.label;
    if (detail_w > 0.0f) {
      const float room = rect.w - pad * 2 - detail_w - 24.0f;
      const auto fitted =
          text_fit::fit_prefix(label, room, dots_w,
                     [&backend](std::string_view text) {
                       return backend.measure_text(text);
                     });
      if (fitted.size() < label.size())
        label = std::string(fitted) + "\xe2\x80\xa6";
    }
    backend.draw_text(x, y, label, color);
    if (detail_w > 0.0f)
      backend.draw_text(rect.x + rect.w - detail_w - pad, y, row.detail,
                        dim_color(chrome.styles));
  }
    if (!footer_.empty())
    backend.draw_text(x, footer_y, footer_, dim_color(chrome.styles));
}

} // namespace otter::ui
