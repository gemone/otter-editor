#include "app/session.h"

#include <optional>

#include <nlohmann/json.hpp>

#include "core/json_reader.h"
#include "history/paths.h"
#include "platform/config.h"

namespace otter::app {

std::string session_file_for_root(const std::string &root) {
  // history::hashed_key_path is the same formula undo_dir_for uses, so both
  // stores keep short, stable, collision-free file names from one source.
  return history::hashed_key_path(platform::config_dir(), "workspaces", root,
                                  ".json");
}

std::string serialize_session(const Session_data &data) {
  nlohmann::json root;
  root["version"] = data.version;
  // Human inspection only (see session.h): restore keys the file by the
  // root's hash in the filename, never by this field.
  root["workspace_root"] = data.workspace_root;
  root["last_active_tab"] = data.last_active_tab;
  root["tabs"] = nlohmann::json::array();
  for (const Session_tab &entry : data.tabs) {
    nlohmann::json row;
    row["path"] = entry.path;
    row["cursor"] = {{"byte_offset", entry.cursor.byte_offset},
                     {"line", entry.cursor.line},
                     {"char_col", entry.cursor.char_col}};
    row["selection"] = {{"start_byte", entry.sel_start},
                        {"end_byte", entry.sel_end},
                        {"active", entry.has_selection}};
    row["scroll_line"] = entry.scroll_line;
    root["tabs"].push_back(std::move(row));
  }
  // Indented, newline-terminated: hand-editable, diff-able, and the same
  // presentation the undo manifest ships.
  return root.dump(2) + "\n";
}

std::optional<Session_data> parse_session(std::string_view bytes) {
  const nlohmann::json root =
      nlohmann::json::parse(bytes, nullptr, /*allow_exceptions=*/false);
  if (root.is_discarded() || !root.is_object())
    return std::nullopt;
  // No v1 writer ever shipped: a file whose version is missing or is not
  // the writer's own is hand-made or a future-writer bug, and parsing it
  // as session data would guess at field semantics we never defined.
  if (const auto version = core::read_u32(root, "version");
      !version || *version != 2)
    return std::nullopt;
  const auto tabs = root.find("tabs");
  if (tabs == root.end() || !tabs->is_array())
    return std::nullopt;

  Session_data data;
  core::read_into(root, "last_active_tab", data.last_active_tab);

  data.tabs.reserve(tabs->size());
  for (const nlohmann::json &row : *tabs) {
    // A non-object row (or an empty path) stays in the list as an
    // empty-path entry: restore appends a fresh untitled tab for it and
    // the stored-index remap needs the count preserved.
    if (!row.is_object()) {
      data.tabs.push_back(Session_tab{});
      continue;
    }
    Session_tab entry;
    core::read_into(row, "path", entry.path);
    if (const auto cursor = row.find("cursor");
        cursor != row.end() && cursor->is_object()) {
      core::read_into(*cursor, "byte_offset", entry.cursor.byte_offset);
    }
    if (const auto selection = row.find("selection");
        selection != row.end() && selection->is_object()) {
      core::read_into(*selection, "start_byte", entry.sel_start);
      core::read_into(*selection, "end_byte", entry.sel_end);
      core::read_into(*selection, "active", entry.has_selection);
    }
    core::read_into(row, "scroll_line", entry.scroll_line);
    data.tabs.push_back(std::move(entry));
  }
  return data;
}

} // namespace otter::app
