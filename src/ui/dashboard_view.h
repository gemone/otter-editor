// The startup dashboard's content: a titled, sectioned list of action rows
// (workspace sessions to resume, recent files, config) with a hints footer.
// Presentation only - rows and their meaning come from App through
// set_rows/set_activate. The list plumbing mirrors File_tree_view: a
// widget-local key layer, rect-local hit-testing and the shared row-window
// arithmetic (ui/list_view.h).

#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "command/command.h"
#include "keymap/keymap.h"
#include "render/render.h"
#include "render/svg.h"
#include "ui/widget.h"

namespace otter::ui {

class Dashboard_view final : public Widget {
public:
  // One line of the dashboard. action < 0 marks a section header: painted
  // dim, never selected, never activated.
  struct Row {
    std::string label;
    std::string detail;
    int action = -1;
    std::string payload;
  };

  explicit Dashboard_view(std::string id);

  Widget_kind kind() const override { return Widget_kind::dashboard; }
  void render(render::Backend &backend, const Rect &rect,
              const Chrome &chrome) override;
  keymap::Keymap *key_layer() override { return &keymap_; }
  bool on_mouse_press(float local_x, float local_y, unsigned clicks,
                      std::uint8_t mods) override;

  void set_title(std::string title, std::string footer);
  void set_rows(std::vector<Row> rows);
  const std::vector<Row> &rows() const { return rows_; }
  std::size_t selected() const { return selected_; }
  void
  set_activate(std::function<void(const Row &)> activate) {
    activate_ = std::move(activate);
  }
  // The welcome logo (already rasterized; the view uploads it on the first
  // real-backend render). Empty pixels = the plain title fallback.
  void set_logo(render::Raster_image image) { logo_ = std::move(image); }

  void list_next();
  void list_prev();
  void list_activate();
  void bind_default_keys(const command::CommandRegistry &commands);

private:
  void clamp_selection();
  [[nodiscard]] const Row *selected_row() const;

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
  render::Raster_image logo_;
  std::uint64_t logo_id_ = 0; // backend image id (0 = not uploaded yet)
};

} // namespace otter::ui
