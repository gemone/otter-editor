// A read-only scrolling log (otter.output's target). The model is a capped
// vector of lines plus a scroll window; following the tail is a mode, not a
// separate index, so a resize never has to recompute "was I at the bottom?".
//
// No SDL or theme header: the render backend is a per-call dependency, the
// same arrangement as the file-tree view.

#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "keymap/keymap.h"
#include "ui/list_view.h"
#include "ui/widget.h"

namespace otter::command {
class CommandRegistry;
}

namespace otter::render {
class Backend;
}

namespace otter::ui {

class Output_view final : public Widget {
public:
  static constexpr std::size_t kDefaultCap = 10000;

  explicit Output_view(std::size_t cap = kDefaultCap);

  Widget_kind kind() const override { return Widget_kind::output; }
  void render(render::Backend &backend, const Rect &rect,
              const Chrome &chrome) override;
  keymap::Keymap *key_layer() override { return &keymap_; }

  // Panel key layer defaults (j/k, arrows, the wheel, g g, G, Esc). Bound in
  // C++ once App has registered the commands; otter.panel.bind overrides them
  // later, so this is called from the end of App::setup_keymap.
  void bind_default_keys(const command::CommandRegistry &commands);

  // Geometry pass: derive the row count from the rect and keep the window
  // coherent (a follower stays on the last line; a scrolled-away view stays
  // clamped). A resize must not silently re-attach following.
  void update_metrics(render::Backend &backend, const Rect &rect);

  // -- content ------------------------------------------------------------
  void append(std::string line);
  void clear();

  // -- view ---------------------------------------------------------------
  // A negative delta detaches following; a positive one that reaches the
  // bottom re-attaches it.
  void scroll_rows(int delta);
  void scroll_to_top();
  void scroll_to_bottom();

  // Observable state (tests; otter.output).
  const std::vector<std::string> &lines() const { return lines_; }
  std::size_t first_row() const { return first_row_; }
  std::size_t viewport_rows() const { return viewport_rows_; }
  bool following() const { return follow_; }
  std::size_t cap() const { return cap_; }

private:
  using Measure = list_view::Row_window;
  Measure measure(const Rect &area, float line_height);
  // Move the window to the tail using the last-known viewport height.
  void follow_tail();

  std::vector<std::string> lines_;
  std::size_t cap_;
  keymap::Keymap keymap_;
  std::size_t first_row_ = 0;
  std::size_t viewport_rows_ = 1;
  bool follow_ = true;
};

} // namespace otter::ui
