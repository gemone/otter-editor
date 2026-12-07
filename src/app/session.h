// The v2 session file: JSON under config_dir()/workspaces/<sha256 of the
// canonical workspace root>.json — one file per workspace, so switching
// workspaces never cross-contaminates sessions. This unit owns the JSON
// model and I/O only (no App, no editor, no document dependency): App
// collects the live state and clamps on restore.
//
// Written-but-unread fields, kept for a reason:
// - version: no v1 writer ever shipped, so the field exists only as the
//   forward-compat gate (parse accepts exactly 2) — a hand-made or
//   mistaken file fails the gate instead of parsing as session data.
// - workspace_root: human inspection of a stray session file (the
//   filename hash names nothing).
// - cursor line/char_col: round-trip diagnostics; byte_offset is the
//   restore authority (line/char_col are re-derived from the reopened
//   buffer).
//
// Omissions and deviations, each deliberate:
// - content_hash: hashing the whole buffer on every save is real I/O for
//   zero behavior change — restore re-opens the file from disk anyway.
// - file_size / undo_root_id: they served journal restore, which is
//   separate machinery (the undo journal keys by file identity, not by
//   the session file).
// - language: re-derived from the path's extension at open.
// - last_focused_unix: nothing in the restore reads it.
// - selection mode: selections restore forward-charwise — the writer
//   never produces linewise selections, and reverse-direction restore is
//   out of F4 scope.
// A CLEAN untitled tab is not emitted (no path to reopen, content never
// persisted — its row would resurrect an empty Untitled forever); a dirty
// untitled keeps its row (it restores as a fresh placeholder). A
// hand-edited empty-path row restores as a fresh untitled tab.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace otter::app {

// Informational cursor position. `byte_offset` is the restore authority
// (line/char_col are re-derived from the reopened buffer; they survive the
// round trip only as diagnostics).
struct Session_cursor {
  std::uint64_t byte_offset = 0;
  std::uint32_t line = 0, char_col = 0;
};

// One open tab.
struct Session_tab {
  std::string path;
  Session_cursor cursor;
  bool has_selection = false;
  std::uint64_t sel_start = 0, sel_end = 0;
  std::uint64_t scroll_line = 0;
};

// One node of the saved panel layout (stage 16 persists the PaneLayout tree).
// A leaf names a registered panel id; a split carries a direction ("row" =
// left-to-right, "column" = top-to-bottom) and weighted children.
struct Session_layout {
  enum class Kind : std::uint8_t { leaf, split };
  Kind kind = Kind::leaf;
  std::string panel_id;  // leaf
  std::string direction; // split: "row" | "column"
  float weight = 1.0f;
  std::vector<Session_layout> children;
};

// One editor pane: its id, active tab index and tab list. A buffer path may
// appear in more than one pane (shared Buffer, independent view).
struct Session_pane {
  std::string id;
  std::vector<Session_tab> tabs;
  std::size_t active_tab = 0;
};

// The whole session. Version 3 writes the pane layout; version 2 files (the
// flat `tabs` row) still parse and restore as one pane.
struct Session_data {
  int version = 3;
  std::string workspace_root;
  Session_layout layout;
  std::vector<Session_pane> panes;
  std::string focused_pane;
  // v2 compatibility: populated only when parsing a version-2 file.
  std::size_t last_active_tab = 0;
  std::vector<Session_tab> tabs;
};

// config_dir()/workspaces/<sha256_hex of the canonical root>.json; empty
// when the platform has no usable config dir (the caller then skips
// persisting). Same formula as history::undo_dir_for (canonical absolute
// form, sha256 filename) so both stay short and stable.
std::string session_file_for_root(const std::string &root);

// The exact bytes written to the session file.
std::string serialize_session(const Session_data &data);

// nullopt on any parse error: garbage bytes, a non-object root, a missing
// tab list/layout, or a version other than 2 or 3 (no v1 writer ever shipped
// — the gate blocks a mistaken or hand-made file rather than parsing it as
// session data) all mean "start fresh". Structurally sound entries with a
// bad field keep that field's default (an empty-path row restores as a
// fresh untitled tab), so one hand-edited row cannot sink the whole
// session.
std::optional<Session_data> parse_session(std::string_view bytes);

// One saved workspace, for the dashboard's resume list: the session file's
// path, the workspace root it was saved for, the open-tab count across all
// panes, and the file's mtime in ms since the epoch (the recency key).
struct Workspace_session_entry {
  std::string path, root;
  std::size_t tab_count = 0;
  std::uint64_t mtime_ms = 0;
};

// Every readable v3 session file under config_dir()/workspaces/, newest
// first (mtime ties break by path). Unparsable files, non-v3 files and
// files with an empty workspace_root are skipped with a log line. No App,
// no editor: the same pure unit surface as the rest of this header.
std::vector<Workspace_session_entry> enumerate_workspace_sessions();

} // namespace otter::app
