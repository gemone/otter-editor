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

#include "key/key.h"
#include "ui/layout.h"

namespace otter::render {
class Backend;
class StyleTable;
struct Applied_theme;
} // namespace otter::render

namespace otter::keymap {
class Keymap;
}

namespace otter::ui {

// Content kinds the C++ side provides. A Lua layout names a kind per panel
// instance; the instance id is Lua's to choose.
enum class Widget_kind : std::uint8_t {
  editor,
  filetree,
  output,
  placeholder,
  dashboard,
  terminal,
  git,
  plugins,
};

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
  case Widget_kind::dashboard:
    return "dashboard";
  case Widget_kind::terminal:
    return "terminal";
  case Widget_kind::git:
    return "git";
  case Widget_kind::plugins:
    return "plugins";
  }
  return "";
}

// Per-render style inputs App owns. Lives in widget.h (not panel.h) because a
// Panel owns a Widget: putting it with the container would force a cycle.
struct Chrome {
  const render::StyleTable *styles = nullptr;
  // The applied theme also carries the numeric chrome knobs (paddings,
  // indents). Null in tests/fakes, where the widgets' built-in defaults
  // apply; a forward-declared pointer keeps this header dependency-free.
  const render::Applied_theme *theme = nullptr;
};

// What a widget did with a key its panel's key layer did not match. Only
// content that consumes raw input (the terminal) needs this; every other
// widget leaves the default and the App's usual chain runs.
enum class Key_result : std::uint8_t {
  not_consumed,       // fall through to the App's guards and base layer
  consumed,           // handled; the key's paired text event (if any) dies
  consumed_with_text, // handled, and the paired text event belongs to us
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

  // A key the panel layer above did not match. The terminal uses this to
  // feed its key encoder; everything else declines and the App's guards
  // (edit chords, wheel, base) keep working exactly as before.
  virtual Key_result on_key(const key::Key &) { return Key_result::not_consumed; }

  // Committed text while the panel owns the keyboard. The App only routes
  // text here when wants_text_input() is true; returning false lets the
  // App drop it exactly as it did before this hook existed.
  virtual bool on_text_input(std::string_view) { return false; }

  // True when the widget wants SDL text input (IME, composed characters)
  // while focused. This both turns text_input ON and suppresses a panel's
  // usual "printable keys die here" rule so the text event can arrive.
  virtual bool wants_text_input() const { return false; }

  // A left-button press inside the panel's rect, in RECT-LOCAL coordinates,
  // with the click count (1/2/3) and modifier bits. App focuses the clicked
  // panel first, then routes the press here; the default ignores it. True
  // means the widget consumed the press.
  virtual bool on_mouse_press(float /*local_x*/, float /*local_y*/,
                              unsigned /*clicks*/, std::uint8_t /*mods*/) {
    return false;
  }

  // Pointer motion while the button is held, routed only to the focused
  // panel's widget (the editor keeps its own drag model). The terminal
  // extends a selection here; the default declines.
  virtual bool on_mouse_drag(float /*local_x*/, float /*local_y*/) {
    return false;
  }

  // The button release for a press the widget may have captured.
  virtual bool on_mouse_release(float /*local_x*/, float /*local_y*/) {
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
