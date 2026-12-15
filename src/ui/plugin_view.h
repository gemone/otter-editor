// The plugin manager's content (phase 20, WP6): a sectioned list of the
// catalog's units — builtin assets, builtin/user/workspace plugins and
// init.lua — with their root, state, declared permissions and errors.
// Presentation only: rows and their meaning come from App through
// set_rows/set_activate. The list plumbing mirrors Dashboard_view: a
// widget-local key layer, rect-local hit-testing and the shared row-window
// arithmetic (ui/list_view.h).
#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "command/command.h"
#include "keymap/keymap.h"
#include "render/render.h"
#include "ui/widget.h"

namespace otter::ui {

class Plugin_view final : public Widget {
public:
  // One line. action < 0 marks a section header (painted dim, never
  // selected, never activated). action 0 = a plugin row (Enter toggles it
  // when the root is toggleable); action 1 = the synthetic "trust this
  // workspace" row.
  struct Row {
    std::string label;
    std::string detail;
    std::string id; // plugin owner id; empty on headers and the trust row
    int action = -1;
    bool enabled = true;
    bool loaded = false;
    bool stale = false;
    std::string error;
  };

  explicit Plugin_view(std::string id);

  Widget_kind kind() const override { return Widget_kind::plugins; }
  void render(render::Backend &backend, const Rect &rect,
              const Chrome &chrome) override;
  keymap::Keymap *key_layer() override { return &keymap_; }
  bool on_mouse_press(float local_x, float local_y, unsigned clicks,
                      std::uint8_t mods) override;

  void set_title(std::string title, std::string footer);
  void set_rows(std::vector<Row> rows);
  const std::vector<Row> &rows() const { return rows_; }
  std::size_t selected() const { return selected_; }
  // The highlighted row, or null when nothing is selectable.
  [[nodiscard]] const Row *selected_row() const;
  // Test/programmatic seam: select the first selectable row with this id.
  bool select_id(std::string_view id);
  void
  set_activate(std::function<void(const Row &)> activate) {
    activate_ = std::move(activate);
  }

  void list_next();
  void list_prev();
  void list_activate();
  void bind_default_keys(const command::CommandRegistry &commands);

private:
  void clamp_selection();

  std::string id_;
  std::string title_;
  std::string footer_;
  std::vector<Row> rows_;
  std::size_t selected_ = 0;
  std::size_t first_ = 0;
  // Render-time metrics reused by the press hit-test (there is no backend
  // at press time): the rows band's top within the panel and the row pitch.
  float rows_top_ = 0.0f;
  float line_h_ = 0.0f;
  std::size_t viewport_rows_ = 0;
  keymap::Keymap keymap_;
  std::function<void(const Row &)> activate_;
};

} // namespace otter::ui
