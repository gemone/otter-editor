#include "history/linear_history.h"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <vector>

#include <nlohmann/json.hpp>

#include "file/file.h"
#include "platform/config.h"

namespace otter::history {

namespace {

bool write_file(const std::string &path, std::string_view content) {
  if (path.empty())
    return false;
  const std::filesystem::path parent =
      std::filesystem::path(path).parent_path();
  if (!parent.empty() && !platform::ensure_dir(parent))
    return false;
  return static_cast<bool>(file::write_atomic(path, content));
}

std::string data_path(const char *name) {
  const std::filesystem::path dir = platform::data_dir();
  return dir.empty() ? std::string{} : (dir / name).string();
}

// A malformed value is skipped, not trusted: the file may be hand-edited
// or written by an older version.
std::optional<std::uint32_t> read_u32(const nlohmann::json &value) {
  if (!value.is_number_integer())
    return std::nullopt;
  const long long number = value.get<long long>();
  if (number < 0)
    return std::nullopt;
  return static_cast<std::uint32_t>(std::min<long long>(number, UINT32_MAX));
}

std::optional<std::int64_t> read_i64(const nlohmann::json &value) {
  if (!value.is_number_integer())
    return std::nullopt;
  return value.get<std::int64_t>();
}

} // namespace

std::string navigation_path() { return data_path("navigation.json"); }
std::string recent_path() { return data_path("recent.json"); }
std::string command_path() { return data_path("command_history"); }
std::string search_path() { return data_path("search_history"); }
std::string replace_path() { return data_path("replace_history"); }

bool load_navigation(NavigableTimeline<NavEntry> &timeline,
                     const std::string &path) {
  if (path.empty())
    return false;
  auto text = file::read_all(path);
  if (!text || text->empty())
    return false;
  const nlohmann::json root =
      nlohmann::json::parse(*text, nullptr, /*allow_exceptions=*/false);
  if (!root.is_object())
    return false;
  const auto entries = root.find("entries");
  if (entries == root.end() || !entries->is_array())
    return false;

  std::vector<NavEntry> items;
  items.reserve(entries->size());
  for (const nlohmann::json &row : *entries) {
    if (!row.is_object())
      continue;
    const auto path_it = row.find("path");
    const auto line_it = row.find("line");
    const auto char_it = row.find("character");
    if (path_it == row.end() || !path_it->is_string() ||
        path_it->get<std::string>().empty())
      continue;
    const std::optional<std::uint32_t> line =
        line_it == row.end() ? std::nullopt : read_u32(*line_it);
    const std::optional<std::uint32_t> character =
        char_it == row.end() ? std::nullopt : read_u32(*char_it);
    if (!line || !character)
      continue;
    items.push_back(NavEntry{path_it->get<std::string>(), *line, *character});
  }

  std::size_t cursor = items.empty() ? 0 : items.size() - 1;
  if (const auto found = root.find("cursor");
      found != root.end() && found->is_number_integer()) {
    const long long value = found->get<long long>();
    if (value >= 0)
      cursor = static_cast<std::size_t>(value);
  }
  timeline.restore(std::move(items), cursor);
  return true;
}

bool save_navigation(const NavigableTimeline<NavEntry> &timeline,
                     const std::string &path) {
  if (path.empty())
    return false;
  nlohmann::json root;
  root["version"] = 1;
  root["cursor"] = timeline.cursor();
  root["entries"] = nlohmann::json::array();
  for (const NavEntry &entry : timeline.items()) {
    root["entries"].push_back({{"path", entry.path},
                               {"line", entry.line},
                               {"character", entry.character}});
  }
  return write_file(path, root.dump(2));
}

bool load_recent(RecencyLog<RecentFile> &log, const std::string &path) {
  if (path.empty())
    return false;
  auto text = file::read_all(path);
  if (!text || text->empty())
    return false;
  const nlohmann::json root =
      nlohmann::json::parse(*text, nullptr, /*allow_exceptions=*/false);
  if (!root.is_object())
    return false;
  const auto files = root.find("files");
  if (files == root.end() || !files->is_array())
    return false;

  std::vector<RecentFile> items;
  items.reserve(files->size());
  for (const nlohmann::json &row : *files) {
    if (!row.is_object())
      continue;
    const auto path_it = row.find("path");
    if (path_it == row.end() || !path_it->is_string() ||
        path_it->get<std::string>().empty())
      continue;
    std::int64_t stamp = 0;
    if (const auto found = row.find("last_opened_unix"); found != row.end()) {
      if (const std::optional<std::int64_t> value = read_i64(*found))
        stamp = *value;
    }
    items.push_back(RecentFile{path_it->get<std::string>(), stamp});
  }
  log.restore(std::move(items));
  return true;
}

bool save_recent(const RecencyLog<RecentFile> &log, const std::string &path) {
  if (path.empty())
    return false;
  nlohmann::json root;
  root["version"] = 1;
  root["files"] = nlohmann::json::array();
  for (const RecentFile &file : log.items()) {
    root["files"].push_back(
        {{"path", file.path}, {"last_opened_unix", file.last_opened_unix}});
  }
  return write_file(path, root.dump(2));
}

bool load_commands(RecencyLog<std::string> &log, const std::string &path) {
  if (path.empty())
    return false;
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return false;
  std::vector<std::string> items;
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    if (!line.empty())
      items.push_back(std::move(line));
  }
  log.restore(std::move(items));
  return true;
}

bool save_commands(const RecencyLog<std::string> &log,
                   const std::string &path) {
  if (path.empty())
    return false;
  std::string text;
  for (const std::string &name : log.items()) {
    text += name;
    text += '\n';
  }
  return write_file(path, text);
}

bool load_recency(RecencyLog<RecentFile> &log, const std::string &path) {
  return load_recent(log, path);
}

bool load_recency(RecencyLog<std::string> &log, const std::string &path) {
  return load_commands(log, path);
}

bool load_recency(RecencyLog<ReplacePair> &log, const std::string &path) {
  return load_replace(log, path);
}

bool save_recency(const RecencyLog<RecentFile> &log, const std::string &path) {
  return save_recent(log, path);
}

bool save_recency(const RecencyLog<std::string> &log, const std::string &path) {
  return save_commands(log, path);
}

bool save_recency(const RecencyLog<ReplacePair> &log, const std::string &path) {
  return save_replace(log, path);
}

bool load_search(RecencyLog<std::string> &log, const std::string &path) {
  return load_commands(log, path);
}

bool save_search(const RecencyLog<std::string> &log, const std::string &path) {
  return save_commands(log, path);
}

namespace {

std::string escape_field(std::string_view value) {
  std::string out;
  out.reserve(value.size());
  for (const char c : value) {
    switch (c) {
    case '\\':
      out += "\\\\";
      break;
    case '\t':
      out += "\\t";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    default:
      out += c;
    }
  }
  return out;
}

std::string unescape_field(std::string_view value) {
  std::string out;
  out.reserve(value.size());
  for (std::size_t i = 0; i < value.size(); ++i) {
    if (value[i] != '\\' || i + 1 >= value.size()) {
      out += value[i];
      continue;
    }
    switch (value[++i]) {
    case '\\':
      out += '\\';
      break;
    case 't':
      out += '\t';
      break;
    case 'n':
      out += '\n';
      break;
    case 'r':
      out += '\r';
      break;
    default:
      out += value[i];
    }
  }
  return out;
}

} // namespace

bool load_replace(RecencyLog<ReplacePair> &log, const std::string &path) {
  if (path.empty())
    return false;
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return false;
  std::vector<ReplacePair> items;
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    if (line.empty())
      continue;
    const std::size_t tab = line.find('\t');
    if (tab == std::string::npos)
      continue;
    items.push_back(ReplacePair{unescape_field(line.substr(0, tab)),
                                unescape_field(line.substr(tab + 1))});
  }
  log.restore(std::move(items));
  return true;
}

bool save_replace(const RecencyLog<ReplacePair> &log, const std::string &path) {
  if (path.empty())
    return false;
  std::string text;
  for (const ReplacePair &pair : log.items()) {
    text += escape_field(pair.find);
    text += '\t';
    text += escape_field(pair.replace);
    text += '\n';
  }
  return write_file(path, text);
}

} // namespace otter::history
