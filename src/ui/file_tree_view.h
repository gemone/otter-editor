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

// One drawn row the injected decorator asks about (v1 asks about the
// name text ONLY — indent, icon and the selection band stay built-in;
// otter.filetree.set_icons already owns icons). The view stays
// script-agnostic: no sol types, and the fields mirror what the row
// loop already holds. `index` is the row's position in the visible
// list — the same index the press path resolves — so draw and press
// can never disagree about a row. Namespace level like Tab_bar_item,
// so the App-side ask chain can name it.
struct Filetree_row {
  std::size_t index = 0;
  std::string path;
  std::string name;
  bool is_dir = false;
  bool is_symlink = false;
  bool expanded = false;
  bool selected = false;
  std::size_t depth = 0;
};

class File_tree_view final : public Widget {
public:
  // Called for a FILE row activation (directories toggle inside the widget).
  // The callback opens the file and reports success; the widget keeps no
  // knowledge of documents or sessions.
  using Activate = std::function<bool(const std::filesystem::path &)>;

  // The per-pass ask chain, injected like Activate: begin arms the pass —
  // false means "no asks this pass, draw the built-in names" (the
  // no-slot fast path); end disarms; decorate asks one row. Nullopt or an
  // empty string keeps the built-in name; a non-empty answer replaces it
  // (truncation is re-fit from the final text). The App owns the slot
  // walk and the frame-wide budget scope behind these.
  using Filetree_ask_begin = std::function<bool()>;
  using Filetree_ask_end = std::function<void()>;
  using Filetree_decorate =
      std::function<std::optional<std::string>(const Filetree_row &)>;

  // One row's status mark (0 = none): 'U', 'M', 'A', 'D', 'R', 'C', 'T' or
  // '?'. The App's git provider resolves the exact path, so the view stays
  // script- and git-agnostic; `is_dir` lets a provider colour a directory
  // row from its aggregate mark. A null lookup disables the mark column.
  using Mark_lookup = std::function<char(const std::filesystem::path &, bool)>;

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
  // per the confirmed design). A press past the last row changes nothing;
  // clicks after the first are ignored (a double click must not toggle a
  // directory twice or re-open a file).
  bool on_mouse_press(float local_x, float local_y, unsigned clicks,
                      std::uint8_t mods) override;

  // The visible row under a panel-local y: the same window on_mouse_press
  // resolves — min(visible rows, first_row_ + drawn_rows_), so a y over the
  // blank strip below the last painted rows (or above the first) is
  // "no row". Read-only: no selection change, no activation. The context
  // menu reads it at the captured pointer before building the card.
  std::optional<std::size_t> row_under(float local_y) const;

  // The depth the render pass draws for visible row `row` (out of range is
  // depth 0): the shared depth_of computation with the pass's own base —
  // the context menu's info.depth reuses it instead of re-deriving the
  // component arithmetic.
  std::size_t depth_at(std::size_t row) const;

  void set_activate(Activate activate) { activate_ = std::move(activate); }

  // The filetree.render ask chain (set_activate style: inline setters, the
  // view stores std::function members and never learns about Lua).
  void set_ask_begin(Filetree_ask_begin begin) {
    ask_begin_ = std::move(begin);
  }
  void set_ask_end(Filetree_ask_end end) { ask_end_ = std::move(end); }
  void set_decorate(Filetree_decorate decorate) {
    decorate_ = std::move(decorate);
  }
  // The git status marks: installed by the App once a snapshot yields a
  // non-empty table, cleared when it empties. The callback is read per drawn
  // row only, so a live map needs no re-install on every content change.
  void set_marks(Mark_lookup marks) { marks_ = std::move(marks); }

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
  Filetree_ask_begin ask_begin_;
  Filetree_ask_end ask_end_;
  Filetree_decorate decorate_;
  Mark_lookup marks_;
  std::size_t first_row_ = 0;
  // Full rows the last geometry/render pass actually drew. A click in the
  // partial strip below them must not resolve to an undrawn row.
  std::size_t drawn_rows_ = 0;
  std::size_t viewport_rows_ = 1;
  float line_height_ = 1.0f;
  std::optional<std::size_t> revealed_index_;
};

} // namespace otter::ui
