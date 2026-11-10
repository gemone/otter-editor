#include "ui/placeholder_view.h"

#include "render/render.h"
#include "ui/metrics.h"

namespace otter::ui {

Placeholder_view::Placeholder_view(std::string label)
    : label_(std::move(label)) {}

void Placeholder_view::render(render::Backend &backend, const Rect &rect,
                              const Chrome & /*chrome*/) {
  backend.draw_rect(rect.x, rect.y, rect.w, rect.h, kPanelBg);
  const std::string_view text = label_;
  // Center on both axes: the label is the widget's whole identity for now.
  const float w = backend.measure_text(text);
  const float line_h = backend.line_height();
  backend.draw_text(rect.x + (rect.w - w) * 0.5f,
                    rect.y + (rect.h - line_h) * 0.5f, text, kLineNoCurFg);
}

} // namespace otter::ui
