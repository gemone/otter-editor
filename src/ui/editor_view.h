// The editor body: gutter, current-line band, wrapped visual rows, text,
// selection backgrounds, IME preedit and carets. The body borrows the
// active tab's Document/Editor but OWNS its viewport (line cache, scroll
// mirror, visible-row geometry), so a second body can hold an independent
// view over the same buffer. Change fan-out to more than one body and the
// rest of the pane wiring remain stage-16 work.
//
// Vertical scrolling is a visual-row concern now: Display_map owns the
// anchor, the view mirrors it onto Viewport::first_line so the rest of the
// App (and its tests) still observe the same first line.

#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "editor/display_map.h"
#include "render/render.h"
#include "ui/metrics.h"
#include "ui/scrollbar.h"
#include "ui/widget.h"

namespace otter::document {
class PropertyIntervalTree;
}

namespace otter::render {
class Backend;
} // namespace otter::render

namespace otter::editor {
class Editor;
struct Visual_row;
} // namespace otter::editor

namespace otter::ui {

// Blank space around the editor text: vertical insets bound the content
// band (row count), the left inset sits between the gutter and the text, and
// the right inset narrows the wrap column. Defaults are the pre-configuration
// pixels (otter.editor.configure can change them).
struct Editor_padding {
  // The tab strip already separates the body from the chrome above, so the
  // text needs only a small breathing space (the old 40 px kMargin left a
  // conspicuous blank band). Themes can override every edge through
  // panel.editor.padding / panel.editor.padding.<edge>.
  float top = 8.0f;
  float bottom = 4.0f;
  float left = kMargin;
  float right = 0.0f;
};

class Editor_view final : public Widget {
public:
  // Persistent per-frame inputs App owns: IME composition and modal routing.
  // The style table and property tree are borrowed for a single render call
  // instead (see the four-argument render overload).
  struct Frame {
    bool echo_mode = false;          // redirect state owns the keyboard
    std::string_view preedit;        // emptied when no IME composition
    std::size_t preedit_cursor = 0;  // byte offset into preedit
    std::size_t preedit_sel_end = 0; // byte end of the composed selection
  };

  // How the caret is painted. It is a view setting, configured from Lua
  // (otter.editor.set_caret) — modal configs flip it to "block" from their
  // own on_enter hooks, the view does not inspect states.
  enum class Caret_style : std::uint8_t { bar, block, underline };

  void set_caret_style(Caret_style style) { caret_style_ = style; }
  // The window's keyboard focus: an unfocused view draws its primary
  // caret hollow (a block outlines its cell; the line shapes dim).
  void set_window_focused(bool focused) { window_focused_ = focused; }
  bool window_focused() const { return window_focused_; }
  Caret_style caret_style() const { return caret_style_; }

  // Whitespace markers, modeled on vim 'listchars' and emacs
  // 'whitespace-style'. Off by default: tabs render as blanks up to their tab
  // stop (a raw '\t' has no glyph in the mono font). Each configured marker
  // must occupy one display cell; an empty marker keeps that run blank.
  struct Whitespace {
    std::string tab;   // first cell of a tab run, then spaces to the stop
    std::string trail; // trailing spaces at the end of a line
    std::string eol;   // one cell after the line's last character
    std::string space; // every non-trailing space
    bool off() const {
      return tab.empty() && trail.empty() && eol.empty() && space.empty();
    }
  };
  // Search match ranges (document bytes) painted under the text with the
  // solid `search.match` style; the current match is also the editor
  // selection, so it keeps the selection look. App refreshes per frame —
  // match computation is memoized, so this is a cache read.
  struct Search_range {
    std::size_t first = 0;
    std::size_t second = 0;
  };
  void set_search_highlights(std::vector<Search_range> ranges);
  const std::vector<Search_range> &search_highlights() const {
    return search_highlights_;
  }

  void set_whitespace(Whitespace whitespace);
  const Whitespace &whitespace() const { return whitespace_; }
  // Columns per tab stop (vim 'tabstop' / emacs 'tab-width'), 1..32.
  void set_tab_width(std::uint32_t width);
  std::uint32_t tab_width() const { return tab_width_; }

  Editor_view(const document::Document &doc, const editor::Editor &editor,
              std::size_t view_slot = 0);

  // Rebind the body to another tab's buffer: the pointers move and every
  // per-buffer cache (wrap, caret geometry, drag state) resets, the same
  // state a fresh view over that buffer would have — except the scroll
  // anchor, which comes back as `scroll` (the top row when this buffer was
  // last shown; a replaced buffer passes a fresh one). Padding and wrap
  // rules are view configuration and survive.
  void attach(const document::Document &doc, const editor::Editor &editor,
              std::size_t view_slot, editor::Visual_row scroll = {});

  // True when this view is already attached to exactly this (doc, editor,
  // slot). Safe as an "already bound" skip key because every Tab owns its
  // own Document/Editor pair — a shared buffer is the SAME Tab* in several
  // panes, so pointer equality identifies the buffer view.
  bool is_bound_to(const document::Document &doc, const editor::Editor &editor,
                   std::size_t view_slot) const {
    return doc_ == &doc && editor_ == &editor && view_slot_ == view_slot;
  }

  Widget_kind kind() const override { return Widget_kind::editor; }
  void render(render::Backend &backend, const Rect &rect,
              const Chrome &chrome) override;
  // App's render path: the theme's style table and the property tree are
  // App-owned per-frame inputs, valid only for the duration of this call.
  void render(render::Backend &backend, const Rect &rect, const Chrome &chrome,
              const document::PropertyIntervalTree *properties);

  // Repaint only the overlay scrollbars. App calls this once after the panel
  // seams so a 1px seam on the editor's leading pixel cannot clip the bar's
  // corner. Requires render() to have run against the same frame first.
  void render_overlay(render::Backend &backend);

  // Geometry pass, called by App::update_geometry after the container placed
  // the rectangle and before events. Computes the gutter width, row count and
  // wrap columns and pushes both to Viewport and Display_map.
  void update_metrics(render::Backend &backend, const Rect &rect);

  // -- scrolling (visual rows; the only vertical scroll authority) --------
  void scroll_rows(int delta);    // clamps to the last full page
  void center_on_caret();         // vim zz semantics
  void ensure_caret_visible();    // primary caret
  std::size_t first_line() const; // document line of the anchor row
  // Document line of the last drawn visual row (== first_line() when the
  // window is empty). Wrapping makes this smaller than the row count: a
  // page of rows may span fewer document lines.
  std::size_t last_visible_line();
  std::size_t visible_rows() const; // rows_ (visual rows in window)

  // Pixel -> absolute byte. Uses the same fill as the last render.
  std::size_t byte_at(float x, float y);

  // Rectangular (block) selection corners: (anchor_line, anchor_col) is the
  // pressed corner as line + absolute display column, (x, y) the moving
  // pointer corner mapped through byte_at (so the rect stays clamped to the
  // visible rows, exactly like a click). Returns per-line byte ranges
  // [start, finish), ascending, excluding '\n'; empty when the rect
  // materializes nothing (zero-width, or every line ends at/before the
  // rect's left column).
  std::vector<std::pair<std::size_t, std::size_t>>
  block_ranges(std::size_t anchor_line, std::uint32_t anchor_col, float x,
               float y);

  void on_document_change(const document::Change &change); // wrap cache only
  // The top row shown now: what a tab switch hands back to attach().
  editor::Visual_row scroll_anchor() const { return display_.anchor(); }
  // Mirror an anchor onto this body (ViewportGroup synchronized scrolling).
  void set_scroll_anchor(editor::Visual_row anchor);

  void set_frame(Frame frame) { frame_ = frame; }
  // This body's line cache (the App reads first_line/line_text through it).
  editor::Viewport &viewport() { return viewport_; }
  // Primary caret bar after the last render; nullopt when not drawn
  // (scrolled out of view, or an echo line owns the keyboard).
  const std::optional<Rect> &caret_rect() const { return caret_rect_; }
  // Prefix width inside the caret's visual row, EXCLUDING IME preedit
  // (the LSP popup anchors here exactly as before).
  float caret_width() const { return caret_width_; }
  // True when the primary caret's (line, absolute byte) changed during the
  // last render — App queues the mergeable on_cursor_move hook on this
  // edge.
  bool caret_moved() const { return caret_moved_; }

  // -- geometry outputs (App's overlays align with the body) ----------------
  float text_left() const { return text_left_; }
  // Text insets (otter.editor.configure); a change takes effect on the next
  // metrics pass.
  void set_padding(const Editor_padding &padding) { padding_ = padding; }
  const Editor_padding &padding() const { return padding_; }

  // -- overlay scrollbars ---------------------------------------------------
  // Axis under (x, y), or none when neither bar is visible there.
  Scroll_axis scrollbar_hit(float x, float y);
  // Bar gesture entry points: press jumps the thumb under the pointer, drag
  // follows it, release only clears the highlight. App owns and routes the
  // axis; scrollbar_press pushes the panel's copy so the drag mapping and
  // the thumb highlight stay on it.
  void scrollbar_press(Scroll_axis axis, float x, float y);
  void scrollbar_drag(float x, float y);
  void scrollbar_release();
  // App owns the gesture axis (it also routes motion); this mirrors it here.
  void set_dragging_axis(Scroll_axis axis) { dragging_axis_ = axis; }

  // Horizontal scroll (wrap off only; Display_map clamps at column 0).
  void scroll_columns(int delta);
  void scroll_columns_to(std::int32_t column);
  // The horizontal bar exists only while wrapping is off.
  void set_wrap_enabled(bool on) { wrap_enabled_ = on; }
  bool wrap_enabled() const { return wrap_enabled_; }

private:
  void sync_viewport();
  void clamp_last_page();
  // Absolute document byte -> offset inside `line` (0 when it precedes it).
  // The caret/segment mapping uses this in four places.
  std::size_t byte_in_line(std::size_t line, std::size_t absolute_byte);
  // A visual row's clamped text slice plus its document-relative bounds.
  // Wrapping never splits a code point; the clamp only guards a line whose
  // cached prefix is shorter than the wrap cache remembers.
  struct Row_span {
    std::string_view text;
    std::size_t begin = 0;
    std::size_t end = 0;
    // Display column text[0] sits at: 0 for a wrapped row, the scrolled-to
    // column for a horizontally scrolled one. Tab stops expand from here.
    std::uint32_t column = 0;
  };
  Row_span row_span(const editor::Visual_row &row) const;
  // Widest visible row in columns (the horizontal bar's content width; a
  // documented approximation — Viewport caps line text, so a pathological
  // line measures only its drawn prefix).
  std::uint32_t horizontal_content();
  // Bars plus the metrics that produced them, so drag need not recompute the
  // geometry. `refresh` false reuses the rows_scratch_ the caller just filled
  // (render) instead of filling it again.
  struct Bar_state {
    Scrollbar_input input;
    Scrollbar_geometry geo;
  };
  Bar_state bar_state(bool refresh = true);
  // Shared by render() and render_overlay(): paints both overlay bars from the
  // metrics and chrome colors the last render pass cached.
  void paint_scrollbars(render::Backend &backend);
  // Metrics here are BYTE proportions over the document (vertical) and
  // left_column/content (horizontal, wrap off only).
  Scrollbar_input scrollbar_input(bool refresh);
  Scrollbar_geometry scrollbar_geometry();

  static constexpr std::size_t kNoCaret = static_cast<std::size_t>(-1);

  // The rectangle the last geometry/render pass drew against. Content-owned:
  // the scrollbar math reads it between frames, while the Panel keeps its own
  // copy for slot queries.
  Rect rect_;
  // Pointers, not references: one body serves every tab; attach() rebinds
  // them on a tab switch (the wrap/anchor caches belong to the old buffer
  // and are dropped there).
  const document::Document *doc_ = nullptr;
  const editor::Editor *editor_ = nullptr;
  // The body OWNS its viewport (stage-16 foundation): the line-text cache,
  // the first_line mirror and the visible-row geometry are per-view state,
  // not per-buffer. Declared before display_ (the map borrows it). mutable:
  // const row queries fill the lazy line cache, exactly like the old
  // pointer member allowed through a const Editor_view.
  mutable editor::Viewport viewport_;
  // Which of the editor's per-view cursor slots this body paints. The
  // stage-16 pane model gives every pane its own slot; the single body
  // uses slot 0.
  std::size_t view_slot_ = 0;
  editor::Display_map display_;                  // owns the anchor + wrap cache
  std::vector<editor::Visual_row> rows_scratch_; // reused per frame

  std::size_t rows_ = 1;
  std::vector<Search_range> search_highlights_;
  // Gutter digit capacity: grows with the buffer, never shrinks (no width
  // jitter while typing); attach() starts the next buffer back at 9.
  std::size_t gutter_capacity_ = 9;
  float gutter_width_ = 0.0f;
  float content_top_ = 0.0f;
  float content_bottom_ = 0.0f;
  float text_left_ = 0.0f;
  Editor_padding padding_;
  float line_h_ = 1.0f;
  // Borrowed for pixel measurement only; App owns the backend for the whole
  // session. Refreshed on every geometry pass and render.
  render::Backend *backend_ = nullptr;
  // Scrollbar chrome resolved in render(), reused by render_overlay() so the
  // second bar pass never queries the theme again.
  render::Color scrollbar_track_{0, 0, 0, 0};
  render::Color scrollbar_thumb_{0, 0, 0, 0};

  Frame frame_;
  std::optional<Rect> caret_rect_;
  float caret_width_ = 0.0f;
  bool caret_moved_ = false;
  Caret_style caret_style_ = Caret_style::bar;
  bool window_focused_ = true;
  Whitespace whitespace_;
  std::uint32_t tab_width_ = 4;
  // Soft wrap is on by default; the horizontal bar is unreachable while it
  // is on (Display_map also clamps left_column to 0 in set_rules).
  bool wrap_enabled_ = true;
  Scroll_axis dragging_axis_ = Scroll_axis::none;
  // Content width (columns) cached by the last scrollbar_input, so a
  // horizontal drag step does not sweep every visible line again.
  std::uint32_t scrollbar_content_columns_ = 0;
  // Primary-caret prefix cache: same (line, absolute byte) key as App used,
  // plus the horizontal offset (scrolling changes the drawn prefix even when
  // the caret byte is unchanged).
  std::size_t caret_line_ = kNoCaret;
  std::size_t caret_byte_ = 0;
  std::uint32_t caret_left_column_ = 0;
};

} // namespace otter::ui
