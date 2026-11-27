// A widget is the CONTENT a panel hosts: what paints inside a rectangle, what
// key layer it contributes while focused, and what a pointer press means in
// its own coordinates. It never knows its panel id or whether it is on screen;
// the containing Panel owns those slot concerns.
//
// This header stays dependency-free (render and keymap types are forward
// declared), so the render-free "ui" target can include it.

#pragma once

#include <cstdint>
#include <string_view>

#include "ui/layout.h"

namespace otter::render {
class Backend;
class StyleTable;
} // namespace otter::render

namespace otter::keymap {
class Keymap;
}

namespace otter::ui {

// Content kinds the C++ side provides. A Lua layout names a kind per panel
// instance; the instance id is Lua's to choose.
enum class Widget_kind : std::uint8_t { editor, filetree, output, placeholder };

// The Lua-visible name of a widget kind ("" is never returned for a
// registered panel; the enum is exhaustive). Shared with the script
// bindings and the rollback snapshot so the spelling cannot drift.
inline std::string_view kind_name(Widget_kind kind) {
  switch (kind) {
  case Widget_kind::editor:
    return "editor";
  case Widget_kind::filetree:
    return "filetree";
  case Widget_kind::output:
    return "output";
  case Widget_kind::placeholder:
    return "placeholder";
  }
  return "";
}

// Per-render style inputs App owns. Lives in widget.h (not panel.h) because a
// Panel owns a Widget: putting it with the container would force a cycle.
struct Chrome {
  const render::StyleTable *styles = nullptr;
};

class Widget {
public:
  virtual ~Widget() = default;

  virtual Widget_kind kind() const = 0;
  virtual void render(render::Backend &backend, const Rect &rect,
                      const Chrome &chrome) = 0;

  // The widget's key layer, consulted while its panel is focused. The editor
  // returns null: its keys belong to the state/mode chain.
  virtual keymap::Keymap *key_layer() { return nullptr; }

  // A left-button press inside the panel's rect, in RECT-LOCAL coordinates.
  // App focuses the clicked panel first, then routes the press here; the
  // default ignores it. True means the widget consumed the press.
  virtual bool on_mouse_press(float /*local_x*/, float /*local_y*/) {
    return false;
  }

  // The hosting panel gained/lost the keyboard. The default remembers the
  // state so content can paint a focus indicator; overrides should call it.
  virtual void on_focus_changed(bool focused) { focused_ = focused; }
  bool focused() const { return focused_; }

  // The hosting panel became visible or hidden. Content may drop per-frame
  // caches here; the default does nothing.
  virtual void on_visibility_changed(bool /*visible*/) {}

protected:
  bool focused_ = false;
};

} // namespace otter::ui
