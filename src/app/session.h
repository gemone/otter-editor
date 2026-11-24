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
// Untitled tabs are not emitted (no path, nothing to re-open); a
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

// The whole session.
struct Session_data {
  int version = 2;
  std::string workspace_root;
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
// "tabs" array, or a version other than 2 (no v1 writer ever shipped — the
// gate blocks a mistaken or hand-made file rather than parsing it as
// session data) all mean "start fresh". Structurally sound entries with a
// bad field keep that field's default (an empty-path row restores as a
// fresh untitled tab), so one hand-edited row cannot sink the whole
// session.
std::optional<Session_data> parse_session(std::string_view bytes);

} // namespace otter::app
