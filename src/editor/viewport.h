// Per-view cache of the visible lines' text and start byte offsets. The
// owning view (ui::Editor_view) may rebind it to another document; the
// sliding window and the first_line scroll mirror are view state, never
// buffer state. document::Document::line_at()/byte_offset_of_line() walk
// the rope; this cache invalidates from the first affected line on edits
// (tail invalidation — the 50-line-chunk precision from the design notes
// is a later step).

#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "document/document.h"

namespace otter::editor {

class Viewport {
public:
  // Cached line text cap. A single line can be gigabytes long; the cache
  // keeps only a prefix (byte_start stays exact, and a normal line is far
  // below the cap, so its text is unaffected).
  static constexpr std::size_t kLineTextCap = 16384;

  explicit Viewport(const document::Document &doc);

  // Bind this viewport to another document (a tab switch): the cache and
  // scroll position belong to the old bytes and are dropped.
  void rebind(const document::Document &doc);

  // Fold a document change into the cache: everything from the change's
  // first line on is dropped (line shifts are handled by refetch). Never
  // scrolls: the first line is only clamped into the valid range, never
  // re-anchored.
  void on_change(const document::Change &change);

  // Drop the cache AND reset the scroll position (document replaced).
  void drop_all();

  // -- scrolling -------------------------------------------------------------

  // Visible row count; must be current before scrolling (the app refreshes
  // it each loop iteration, before events are processed).
  void set_geometry(std::size_t visible_rows);

  // Positive = view later content (first line increases). Clamped to
  // [0, line_count - visible_rows].
  void scroll_by(int lines);

  // Mirror the visual-row anchor's document line. Display_map is the scroll
  // authority; this keeps the observable first_line in sync with it.
  void set_first_line(std::size_t line);

  // Pull the view back when a line falls outside it (caret moves, edits).
  // Wheel scrolling must NOT call this: browsing away from the caret is a
  // legitimate state until the next caret move or edit.
  void ensure_cursor_visible(std::size_t line);

  // Keep the caret line in the middle band of the view (vim zz); clamps
  // like everything else, so short documents stay at 0.
  void center_on(std::size_t line);

  std::size_t first_line() const { return first_line_; }
  std::size_t visible_rows() const { return visible_rows_; }

  // Cached text of a line (fetches from the document on miss).
  std::string_view line_text(std::size_t line);

  // Cached start byte of a line (fetches on miss, like line_text).
  std::size_t line_offset(std::size_t line);

  // Lazily probes the document: wrapping needs EOF detection without
  // materializing a total line count.
  bool line_exists(std::size_t line) const;

private:
  struct Entry {
    static constexpr std::size_t npos = static_cast<std::size_t>(-1);
    bool valid = false;
    std::string text;
    std::size_t byte_start = 0;
    // Start byte of the following line, recorded when this entry was
    // fetched; a sequential fetch reuses it instead of walking the rope
    // again. npos = this is the last line.
    std::size_t next_start = npos;
  };

  Entry &fetch(std::size_t line);

  // Re-center the window so `line` is covered; slides (keeping the entry
  // buffers) when the window moved by less than its size.
  void reset_window(std::size_t line);

  // Mark every entry stale without touching the scroll position.
  void invalidate_all();

  // Pull first_line_ back when the window's last row does not exist
  // (edits/scrolls past EOF). Uses line_exists, not the total, so a streamed
  // document never scans more than the window needs.
  void clamp_window_end();

  const document::Document *doc_ = nullptr;
  std::size_t base_ = 0; // line number of entries_[0]
  std::vector<Entry> entries_;
  std::size_t first_line_ = 0;
  std::size_t visible_rows_ = 1;
};

} // namespace otter::editor
