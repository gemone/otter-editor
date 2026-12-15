#include "ui/plugin_view.h"

#include <utility>

#include "render/theme.h"
#include "ui/bind_defaults.h"
#include "ui/list_view.h"
#include "ui/metrics.h"
#include "ui/text_fit.h"

namespace otter::ui {

namespace {

render::Color dim_color(const render::StyleTable *styles) {
  return resolve_color(styles, "line.number", {120, 120, 120, 255});
}

} // namespace

Plugin_view::Plugin_view(std::string id) : id_(std::move(id)) {}

void Plugin_view::set_title(std::string title, std::string footer) {
  title_ = std::move(title);
  footer_ = std::move(footer);
}

void Plugin_view::set_rows(std::vector<Row> rows) {
  rows_ = std::move(rows);
  selected_ = 0;
  first_ = 0;
  clamp_selection();
}

void Plugin_view::clamp_selection() {
  if (rows_.empty()) {
    selected_ = 0;
    return;
  }
  if (selected_ >= rows_.size())
    selected_ = rows_.size() - 1;
  if (rows_[selected_].action < 0)
    list_next();
}

const Plugin_view::Row *Plugin_view::selected_row() const {
  if (selected_ >= rows_.size())
    return nullptr;
  const Row &row = rows_[selected_];
  return row.action >= 0 ? &row : nullptr;
}

void Plugin_view::list_next() {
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

void Plugin_view::list_prev() {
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

void Plugin_view::list_activate() {
  if (const Row *row = selected_row())
    if (activate_)
      activate_(*row);
}

bool Plugin_view::select_id(std::string_view id) {
  for (std::size_t i = 0; i < rows_.size(); ++i) {
    if (rows_[i].action >= 0 && rows_[i].id == id) {
      selected_ = i;
      return true;
    }
  }
  return false;
}

void Plugin_view::bind_default_keys(const command::CommandRegistry &commands) {
  static constexpr Binding kDefaults[] = {
      {"<down>", "plugin_next"},   {"j", "plugin_next"},
      {"<up>", "plugin_prev"},     {"k", "plugin_prev"},
      {"<ret>", "plugin_activate"}, {"r", "plugin_reload"},
      {"i", "plugin_install"},     {"d", "plugin_remove"},
      {"q", "plugin_manager_close"},
      {"<esc>", "plugin_manager_close"},
      {"<wheel-down>", "plugin_next"},
      {"<wheel-up>", "plugin_prev"},
  };
  bind_defaults(keymap_, commands, kDefaults);
}

bool Plugin_view::on_mouse_press(float local_x, float local_y,
                                 unsigned /*clicks*/, std::uint8_t /*mods*/) {
  (void)local_x;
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

void Plugin_view::render(render::Backend &backend, const Rect &rect,
                         const Chrome &chrome) {
  const render::Color bg = chrome_color(chrome.styles, "panel", "plugins",
                                        "background", kPanelBg);
  backend.draw_rect(rect.x, rect.y, rect.w, rect.h, bg);
  const render::Color sel = chrome_color(chrome.styles, "panel", "plugins",
                                         "selection", kCurrentLineBg);
  const float line_h = backend.line_height();
  if (line_h <= 0.0f)
    return;
  const float pad = 12.0f;
  const float x = rect.x + pad;
  // Stored RECT-LOCAL: the press hit-test receives a local y (App subtracts
  // the panel rect origin), so rows_top_/viewport_rows_ use local metrics
  // and the draw calls add rect.y back.
  const float footer_y = rect.h - line_h - 6.0f;
  float top = 6.0f;
  backend.draw_text(x, rect.y + top, title_, kLineNoCurFg);
  top += line_h * 2;
  rows_top_ = top;
  line_h_ = line_h;
  viewport_rows_ = footer_y > rows_top_
                       ? static_cast<std::size_t>((footer_y - rows_top_) / line_h)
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
    const float y = rect.y + rows_top_ + static_cast<float>(i) * line_h;
    const bool header = row.action < 0;
    if (index == selected_ && !header)
      backend.draw_rect(rect.x, y, rect.w, line_h, sel);
    const render::Color color =
        header ? dim_color(chrome.styles)
               : chrome_color(chrome.styles, "panel", "plugins", "text",
                              kLineNoCurFg);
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
    backend.draw_text(x, rect.y + footer_y, footer_, dim_color(chrome.styles));
}

} // namespace otter::ui
