// A stand-in content widget for focus routing: it paints a filled rect with a
// centered label and owns an empty keymap, so the dispatcher's non-editor path
// (panel key layer, then base) and text-input gating are exercisable before the
// file tree lands. No document, no SDL: the render backend is the only
// dependency.

#pragma once

#include <string>

#include "keymap/keymap.h"
#include "ui/widget.h"

namespace otter::ui {

class Placeholder_view final : public Widget {
public:
  // `label` is the text drawn until the widget has content of its own.
  explicit Placeholder_view(std::string label);

  Widget_kind kind() const override { return Widget_kind::placeholder; }
  void render(render::Backend &backend, const Rect &rect,
              const Chrome &chrome) override;

  // A widget-local layer: a command bound only here runs only while this
  // panel is focused. Empty by default.
  keymap::Keymap *key_layer() override { return &keymap_; }

private:
  std::string label_;
  keymap::Keymap keymap_;
};

} // namespace otter::ui
