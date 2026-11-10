// The file sidebar content: a one-column list view over file::Tree. It paints
// only the rows currently in view and derives its selection from the tree's
// selected_index(), so selection is never duplicated inside the widget. No
// SDL or theme header: the render backend and style table arrive per call
// through Chrome.

#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "file/tree.h"
#include "keymap/keymap.h"
#include "ui/icons.h"
#include "ui/list_view.h"
#include "ui/widget.h"

namespace otter::command {
class CommandRegistry;
}

namespace otter::render {
class Backend;
} // namespace otter::render

namespace otter::ui {

class File_tree_view final : public Widget {
public:
  // Called for a FILE row activation (directories toggle inside the widget).
  // The callback opens the file and reports success; the widget keeps no
  // knowledge of documents or sessions.
  using Activate = std::function<bool(const std::filesystem::path &)>;

  explicit File_tree_view(file::Tree &tree);

  Widget_kind kind() const override { return Widget_kind::filetree; }
  void render(render::Backend &backend, const Rect &rect,
              const Chrome &chrome) override;

  keymap::Keymap *key_layer() override { return &keymap_; }

  // Panel key layer defaults (j/k/h/l, arrows, Enter, Esc and the wheel).
  // They are bound in C++ but need the commands registered first, so App
  // calls this at the end of setup_keymap; otter.panel.bind overrides them.
  void bind_default_keys(const command::CommandRegistry &commands);

  // Geometry pass: row height plus the number of full rows the rect holds.
  // A resize re-clamps the offset and reveals the selection, so shrinking
  // the panel can never hide the selected row.
  void update_metrics(render::Backend &backend, const Rect &rect);

  // -- list commands (no-ops on an empty tree) -----------------------------
  void list_next();
  void list_prev();
  void list_expand();      // expand the selected directory
  void list_collapse();    // collapse it; select its parent when already closed
  void list_parent();      // select the row's parent directory
  void list_activate();    // toggle a directory, open a file
  void list_scroll_up();   // move the viewport one row up
  void list_scroll_down(); // move the viewport one row down

  // A press selects the row under the pointer and activates it (single click
  // per the confirmed design). A press past the last row changes nothing.
  bool on_mouse_press(float local_x, float local_y) override;

  void set_activate(Activate activate) { activate_ = std::move(activate); }

  // Observable state (tests; the Lua binding).
  std::size_t first_row() const { return first_row_; }
  std::size_t viewport_rows() const { return viewport_rows_; }

  // -- Lua-facing navigation (otter.filetree) ------------------------------
  // These materialize the path first (select_path loads the directories on
  // the way and opens the ancestors), because Tree::expand/collapse only see
  // already-loaded nodes. reveal additionally scrolls the row into view; a
  // collapsed path is not "reachable" until expand() runs.
  bool reveal(const std::filesystem::path &path);
  bool expand_path(const std::filesystem::path &path);
  bool collapse_path(const std::filesystem::path &path);
  // A directory toggles; a file returns false (the caller opens files).
  bool toggle_path(const std::filesystem::path &path);

  // -- icon overrides (otter.filetree.set_icons) ----------------------------
  // One validated override row. `style_given` false means "keep the style the
  // current map resolves for this key" (a glyph-only override).
  struct Icon_override {
    std::string key;
    Icon icon;
    bool style_given = false;
  };

  // Merge overrides atomically: every row is validated and its omitted style
  // resolved BEFORE the map is touched, so one bad row leaves the previous
  // map intact. Keys are exact file names or extension tokens; classification
  // and repeated calls accumulate (there is deliberately no reset). The
  // classification is heuristic: a key that names a known extension is
  // treated as that extension, so use a bare name ("Makefile") for a
  // per-file override.
  bool set_icons(const std::vector<Icon_override> &rows,
                 std::string *error = nullptr);

  // The glyph/style an entry name resolves to — the merge target and the
  // test observation point (no other internal map access).
  const Icon &icon_for(std::string_view name) const {
    return icons_.lookup(name);
  }

private:
  using Measure = list_view::Row_window;
  // Clamps first_row_ into range and reports the geometry. Both the render
  // and the metrics pass call it so they cannot drift on the degenerate rect.
  Measure measure(const Rect &area, float line_height);

  const file::TreeNode *selected_node() const;
  void ensure_selection_visible();
  // Reveal the selection only when it changed since the last reveal. This
  // catches selection moves the list commands did not originate (select_path
  // from Lua or a test, refresh snapping to a new index) while leaving a
  // user's wheel scroll away from the selection alone. The caller passes the
  // already-read index so a render pass scans the visible list only once.
  void reveal_if_selection_changed(std::optional<std::size_t> index);
  // Components below the tree root (root children are depth 0). The base is
  // frame-invariant, so the caller computes it once per render pass.
  std::size_t depth_of(const std::filesystem::path &path,
                       std::size_t base) const;

  file::Tree &tree_;
  // Glyph/style table merged by set_icons from otter.filetree.set_icons.
  Icon_map icons_;
  keymap::Keymap keymap_;
  Activate activate_;
  std::size_t first_row_ = 0;
  // Full rows the last geometry/render pass actually drew. A click in the
  // partial strip below them must not resolve to an undrawn row.
  std::size_t drawn_rows_ = 0;
  std::size_t viewport_rows_ = 1;
  float line_height_ = 1.0f;
  std::optional<std::size_t> revealed_index_;
};

} // namespace otter::ui
