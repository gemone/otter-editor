#include "app/session.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>

#include <nlohmann/json.hpp>

#include "core/json_reader.h"
#include "log/log.h"
#include "history/paths.h"
#include "platform/config.h"
#include "platform/path.h"

namespace otter::app {

namespace {

const otter::log::Logger log_ = {};

nlohmann::json tab_json(const Session_tab &entry) {
  nlohmann::json row;
  row["path"] = entry.path;
  row["cursor"] = {{"byte_offset", entry.cursor.byte_offset},
                   {"line", entry.cursor.line},
                   {"char_col", entry.cursor.char_col}};
  row["selection"] = {{"start_byte", entry.sel_start},
                      {"end_byte", entry.sel_end},
                      {"active", entry.has_selection}};
  row["scroll_line"] = entry.scroll_line;
  return row;
}

nlohmann::json layout_json(const Session_layout &node) {
  nlohmann::json out;
  out["weight"] = node.weight;
  if (node.kind == Session_layout::Kind::leaf) {
    out["type"] = "leaf";
    out["panel"] = node.panel_id;
    return out;
  }
  out["type"] = "split";
  out["dir"] = node.direction;
  out["children"] = nlohmann::json::array();
  for (const Session_layout &child : node.children)
    out["children"].push_back(layout_json(child));
  return out;
}

Session_tab parse_tab(const nlohmann::json &row) {
  Session_tab entry;
  if (!row.is_object())
    return entry;
  core::read_into(row, "path", entry.path);
  if (const auto cursor = row.find("cursor");
      cursor != row.end() && cursor->is_object())
    core::read_into(*cursor, "byte_offset", entry.cursor.byte_offset);
  if (const auto selection = row.find("selection");
      selection != row.end() && selection->is_object()) {
    core::read_into(*selection, "start_byte", entry.sel_start);
    core::read_into(*selection, "end_byte", entry.sel_end);
    core::read_into(*selection, "active", entry.has_selection);
  }
  core::read_into(row, "scroll_line", entry.scroll_line);
  return entry;
}

Session_layout parse_layout(const nlohmann::json &node, int depth = 0) {
  Session_layout out;
  if (!node.is_object())
    return out;
  core::read_into(node, "weight", out.weight);
  std::string type;
  core::read_into(node, "type", type);
  if (type == "split" && depth < 32) {
    // Depth cap: a hand-edited file with a deep children chain must not
    // overflow the stack; deeper split nodes degrade to invalid leaves and
    // the restore side falls back to the default layout.
    out.kind = Session_layout::Kind::split;
    core::read_into(node, "dir", out.direction);
    if (out.direction != "row" && out.direction != "column")
      out.direction = "row";
    if (const auto children = node.find("children");
        children != node.end() && children->is_array())
      for (const nlohmann::json &child : *children)
        out.children.push_back(parse_layout(child, depth + 1));
    if (out.children.size() < 2) {
      // A split without two children cannot be laid out: degrade to a leaf
      // (the caller falls back to the default layout when the id is empty).
      out.kind = Session_layout::Kind::leaf;
      out.panel_id.clear();
      out.children.clear();
    }
    return out;
  }
  out.kind = Session_layout::Kind::leaf;
  core::read_into(node, "panel", out.panel_id);
  return out;
}

} // namespace

// MSVC's file_time_type clock (std::filesystem::_File_time_clock) has no
// to_sys; converting through the two clocks' now() pair compiles and is exact
// on every standard library. Newest-first ordering only needs a stable,
// comparable key, so the call-pair skew is harmless.
std::chrono::system_clock::time_point to_system_time(
    std::filesystem::file_time_type ft) {
  return std::chrono::time_point_cast<std::chrono::system_clock::duration>(
      ft - std::filesystem::file_time_type::clock::now() +
      std::chrono::system_clock::now());
}

std::string session_file_for_root(const std::string &root) {
  // history::hashed_key_path is the same formula undo_dir_for uses, so both
  // stores keep short, stable, collision-free file names from one source.
  return history::hashed_key_path(platform::config_dir(), "workspaces", root,
                                  ".json");
}

std::string serialize_session(const Session_data &data) {
  nlohmann::json root;
  root["version"] = 3;
  // Human inspection only (see session.h): restore keys the file by the
  // root's hash in the filename, never by this field.
  root["workspace_root"] = data.workspace_root;
  root["focused_pane"] = data.focused_pane;
  root["layout"] = layout_json(data.layout);
  root["panes"] = nlohmann::json::array();
  for (const Session_pane &pane : data.panes) {
    nlohmann::json row;
    row["id"] = pane.id;
    row["active_tab"] = pane.active_tab;
    row["tabs"] = nlohmann::json::array();
    for (const Session_tab &tab : pane.tabs)
      row["tabs"].push_back(tab_json(tab));
    root["panes"].push_back(std::move(row));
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
  // No v1 writer ever shipped: a file whose version is missing or is not a
  // known writer's own is hand-made or a future-writer bug, and parsing it
  // as session data would guess at field semantics we never defined.
  const auto version = core::read_u32(root, "version");
  if (!version || (*version != 2 && *version != 3))
    return std::nullopt;

  Session_data data;
  data.version = static_cast<int>(*version);
  core::read_into(root, "workspace_root", data.workspace_root);

  if (*version == 2) {
    const auto tabs = root.find("tabs");
    if (tabs == root.end() || !tabs->is_array())
      return std::nullopt;
    core::read_into(root, "last_active_tab", data.last_active_tab);
    data.tabs.reserve(tabs->size());
    for (const nlohmann::json &row : *tabs)
      data.tabs.push_back(parse_tab(row));
    return data;
  }

  // Version 3: pane layout + tab lists.
  const auto layout = root.find("layout");
  const auto panes = root.find("panes");
  if (layout == root.end() || !layout->is_object() || panes == root.end() ||
      !panes->is_array())
    return std::nullopt;
  data.layout = parse_layout(*layout);
  core::read_into(root, "focused_pane", data.focused_pane);
  data.panes.reserve(panes->size());
  for (const nlohmann::json &row : *panes) {
    Session_pane pane;
    if (!row.is_object()) {
      data.panes.push_back(std::move(pane));
      continue;
    }
    core::read_into(row, "id", pane.id);
    core::read_into(row, "active_tab", pane.active_tab);
    if (const auto tabs = row.find("tabs");
        tabs != row.end() && tabs->is_array())
      for (const nlohmann::json &tab : *tabs)
        pane.tabs.push_back(parse_tab(tab));
    data.panes.push_back(std::move(pane));
  }
  if (data.panes.empty())
    return std::nullopt;
  return data;
}

// The dashboard's resume list: every readable v3 session file, newest
// first. Pure unit: the App layer decides what a picked entry means.
std::vector<Workspace_session_entry> enumerate_workspace_sessions() {
  std::vector<Workspace_session_entry> out;
  std::error_code ec;
  const std::filesystem::path dir =
      platform::config_dir() / "workspaces";
  if (!std::filesystem::is_directory(dir, ec))
    return out;
  for (std::filesystem::directory_iterator it(dir, ec), end; it != end;
       it.increment(ec)) {
    if (ec)
      break;
    const std::filesystem::path path = it->path();
    if (path.extension() != ".json")
      continue;
    std::ifstream in(path, std::ios::binary);
    if (!in)
      continue;
    std::string bytes((std::istreambuf_iterator<char>(in)),
                      std::istreambuf_iterator<char>());
    const auto data = parse_session(bytes);
    if (!data || data->version != 3 || data->workspace_root.empty()) {
      log_.warning("session: enumerate skips {}",
                   platform::path_to_utf8(path.filename()));
      continue;
    }
    const auto ftime = std::filesystem::last_write_time(path, ec);
    if (ec)
      continue;
    Workspace_session_entry entry;
    entry.path = platform::path_to_utf8(path);
    entry.root = data->workspace_root;
    for (const Session_pane &pane : data->panes)
      entry.tab_count += pane.tabs.size();
    entry.mtime_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            to_system_time(ftime).time_since_epoch())
            .count());
    out.push_back(std::move(entry));
  }
  std::stable_sort(out.begin(), out.end(),
                   [](const Workspace_session_entry &a,
                      const Workspace_session_entry &b) {
                     if (a.mtime_ms != b.mtime_ms)
                       return a.mtime_ms > b.mtime_ms;
                     return a.path < b.path;
                   });
  return out;
}

} // namespace otter::app

