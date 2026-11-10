#include "ui/panel.h"

#include <utility>

namespace otter::ui {

Panel::Panel(std::string id, std::unique_ptr<Widget> content)
    : id_(std::move(id)), content_(std::move(content)) {}

// Defined here, after widget.h made Widget complete, so the owning unique_ptr
// can destroy the content.
Panel::~Panel() = default;

Widget_kind Panel::kind() const { return content_->kind(); }

void Panel::render(render::Backend &backend, const Rect &rect,
                   const Chrome &chrome) {
  content_->render(backend, rect, chrome);
}

keymap::Keymap *Panel::key_layer() { return content_->key_layer(); }

bool Panel::on_mouse_press(float local_x, float local_y) {
  return content_->on_mouse_press(local_x, local_y);
}

void Panel::on_focus_changed(bool focused) {
  content_->on_focus_changed(focused);
}

void Panel::set_visible(bool visible) {
  // A no-op toggle must not fire a spurious content notification.
  if (visible_ == visible)
    return;
  visible_ = visible;
  content_->on_visibility_changed(visible);
}

} // namespace otter::ui
