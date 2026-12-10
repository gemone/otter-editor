// The git panel's content (phase 18, V2a): a tab strip and the Status tab's
// grouped rows. Presentation only — rows and their meaning come from App
// through set_rows/set_activate. The list plumbing mirrors File_tree_view:
// a widget-local key layer, rect-local hit-testing and the shared row-window
// arithmetic (ui/list_view.h).
//
// V2a shipped the Status material; V2b appended the Branches/Remotes/History/
// Stash/Worktrees tabs and G18-EXT1 the Tags tab. The strip is data, so a
// later slice only changes the names the App pushes.

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "command/command.h"
#include "keymap/keymap.h"
#include "render/render.h"
#include "ui/widget.h"

namespace otter::ui {

class Git_view final : public Widget {
public:
  // One line: a group header (dim, never selected) or a file row.
  struct Row {
    bool header = false;
    std::string text; // "XY path" (plus " <- orig" for a rename/copy)
    std::string path; // the file row's path; empty on headers
    // The ref-list identity: a branch's short name (no marker or upstream
    // suffix) on the Branches tab, a tag's or a remote's name on theirs;
    // empty on status rows.
    std::string name;
    // The stable identity the history/stash/worktrees tabs carry when they
    // have no path or name: the commit oid (History), the stash ref (Stash)
    // or the worktree path string (Worktrees); a tag row carries its short
    // oid beside its name. Selection preservation keys path, else name, else
    // id, else text.
    std::string id;
    // Structured payload for panel_selection (the data tabs): the History
    // commit subject, the Stash %gs message, and the Worktrees branch plus
    // its state flags. Empty/false on the other tabs.
    std::string subject;
    std::string message;
    std::string branch;
    bool current = false;
    bool dirty = false;
    bool locked = false;
    char index = ' '; // porcelain letters, for the row colour
    char worktree = ' ';
    // True for an unmerged row: it paints as a conflict ('U') whichever
    // letters its porcelain code carries (AA, DD, AU...).
    bool unmerged = false;
  };

  explicit Git_view(std::string id);

  Widget_kind kind() const override { return Widget_kind::git; }
  void render(render::Backend &backend, const Rect &rect,
              const Chrome &chrome) override;
  keymap::Keymap *key_layer() override { return &keymap_; }
  bool on_mouse_press(float local_x, float local_y, unsigned clicks,
                      std::uint8_t mods) override;

  // The visible row under a panel-local y: the same window on_mouse_press
  // hit-tests (the last paint's metrics). No row above the strip, below the
  // painted rows or before the first paint.
  std::optional<std::size_t> row_under(float local_y) const;
  // Select a valid non-header row without activating it (the context menu's
  // pointer-row gesture). A header or an out-of-range index changes nothing.
  bool select_row(std::size_t index);
  // The active tab's contract name, lowercased ("status", "branches", ...);
  // empty when the strip has no such tab.
  std::string active_tab_name() const;

  void set_tabs(std::vector<std::string> tabs);
  // How many leading bytes of a row carry the porcelain XY pair (2 for the
  // Status tab, 0 for the ref lists: their first bytes are text, possibly
  // mid-codepoint).
  void set_prefix_bytes(std::size_t bytes) { prefix_bytes_ = bytes; }
  std::size_t prefix_bytes() const { return prefix_bytes_; }
  // The index whose label paints with the active wash. The App owns the
  // material (one tab's rows at a time) and moves this beside set_rows.
  void set_active_tab(std::size_t index);
  // Replaces the material. The selected path survives the rebuild when it is
  // still present; otherwise the first file row is selected. The ref-list
  // rows carry no path, so their refresh (and any switch onto their tab)
  // lands on the first row.
  void set_rows(std::vector<Row> rows);
  void set_empty_text(std::string text) { empty_text_ = std::move(text); }
  void set_activate(std::function<void(const Row &)> activate) {
    activate_ = std::move(activate);
  }
  void bind_default_keys(const command::CommandRegistry &commands);

  void list_next();
  void list_prev();
  void list_activate();
  // Viewport scrolling without moving the selection (the wheel commands).
  void scroll_up();
  void scroll_down();
  // True when the painted window already reaches the last row (the History
  // tab appends its next page from here). A press before any paint has no
  // viewport height, so only the very last row counts as the bottom.
  bool at_bottom() const {
    if (rows_.empty())
      return true;
    const std::size_t visible = viewport_rows_ > 0 ? viewport_rows_ : 1;
    return first_ + visible >= rows_.size();
  }

  // Test seams.
  const std::vector<Row> &rows() const { return rows_; }
  const std::vector<std::string> &tabs() const { return tabs_; }
  std::size_t active_tab() const { return active_tab_; }
  std::size_t selected() const { return selected_; }
  const std::string &empty_text() const { return empty_text_; }
  std::size_t first_row() const { return first_; }
  // Test seam: fires the activate callback as a click of `clicks` would
  // (0 = keyboard, 1 = single, 2 = double).
  void activate_for_test(unsigned clicks) {
    struct Clicks_reset {
      unsigned &value;
      ~Clicks_reset() { value = 0; }
    } reset{activate_clicks_};
    activate_clicks_ = clicks;
    list_activate();
  }
  // The click count that last triggered the activate callback (0 for the
  // keyboard seam): a single click must not run a mutating action.
  unsigned activate_clicks() const { return activate_clicks_; }
  // A tab switch replaces the material wholesale: the viewport belonged to
  // the previous tab, so start at the top and let the next paint reveal.
  void reset_scroll() {
    first_ = 0;
    painted_selected_ = static_cast<std::size_t>(-1);
  }

private:
  void clamp_selection();
  [[nodiscard]] const Row *selected_row() const;

  std::string id_;
  std::vector<std::string> tabs_;
  std::size_t active_tab_ = 0;
  std::vector<Row> rows_;
  std::string empty_text_;
  std::size_t selected_ = 0;
  std::size_t first_ = 0;
  std::size_t prefix_bytes_ = 2;
  // Render-time metrics reused by the press hit-test (there is no backend at
  // press time): the rows band's top RELATIVE to the panel rect and the row
  // pitch.
  float rows_top_ = 0.0f;
  float line_h_ = 0.0f;
  std::size_t viewport_rows_ = 0;
  // The selection the last paint revealed: only a CHANGED selection scrolls
  // the window to itself, so wheel/viewport scrolling past it survives the
  // next frame.
  std::size_t painted_selected_ = static_cast<std::size_t>(-1);
  unsigned activate_clicks_ = 0;
  keymap::Keymap keymap_;
  std::function<void(const Row &)> activate_;
};

} // namespace otter::ui
