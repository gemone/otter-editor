// A panel is a slab of screen: an id, a rect, visibility, and the content
// widget it hosts. It knows nothing about trees, logs or documents — those are
// the widget's concern. Paint, key layers and pointer presses are forwarded to
// the content; the App's dispatch chain still decides what a key means.

#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "ui/layout.h"
#include "ui/widget.h"

namespace otter::render {
class Backend;
}

namespace otter::ui {

class Panel {
public:
  // `content` must be non-null: every forwarder dereferences it.
  Panel(std::string id, std::unique_ptr<Widget> content);
  // Out of line: unique_ptr<Widget> needs the complete type at destruction.
  ~Panel();
  Panel(const Panel &) = delete;
  Panel &operator=(const Panel &) = delete;

  std::string_view id() const { return id_; }

  // The content, typed on read: a panel-kind command needs its view's own
  // vocabulary (the file-tree commands resolve their view through
  // focused_file_tree(); the dashboard commands resolve the same way).
  // Null when the kind does not match.
  template <typename T> T *content_as() {
    return dynamic_cast<T *>(content_.get());
  }

  // Content forwarded: the panel is the slot the widget occupies.
  Widget_kind kind() const;
  void render(render::Backend &backend, const Rect &rect, const Chrome &chrome);
  keymap::Keymap *key_layer();

  // Keyboard/text/pointer extensions. The App addresses the focused
  // PANEL, never its content: a widget's raw-input hooks stay private to
  // the ui layer (the terminal is the only current consumer).
  Key_result on_key(const key::Key &key);
  bool on_text_input(std::string_view text);
  bool wants_text_input() const;
  bool on_mouse_press(float local_x, float local_y, unsigned clicks,
                      std::uint8_t mods);
  bool on_mouse_drag(float local_x, float local_y);
  bool on_mouse_release(float local_x, float local_y);
  void on_focus_changed(bool focused);

  // Visibility is a container concern: the widget hears about the change so
  // it can drop stale per-frame caches.
  void set_visible(bool visible);
  bool visible() const { return visible_; }
  void set_rect(const Rect &rect) { rect_ = rect; }
  const Rect &rect() const { return rect_; }

private:
  std::string id_;
  std::unique_ptr<Widget> content_;
  Rect rect_;
  bool visible_ = true;
};

} // namespace otter::ui
