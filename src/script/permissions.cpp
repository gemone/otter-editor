#include "script/permissions.h"

#include <array>
#include <string>

namespace otter::script {

namespace {

// Indexed by Permission. The order is the enum order and the display order.
constexpr std::array<std::string_view, kPermissionCount> kPermissionNames = {
    "filesystem_read",  "filesystem_write", "document_write",
    "editor_control",   "ui_control",       "workspace_control",
    "clipboard_write",  "process_spawn",    "git_read",
    "git_write",        "git_network",      "session_write",
};

std::string_view trim(std::string_view text) {
  const auto is_space = [](char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
  };
  while (!text.empty() && is_space(text.front()))
    text.remove_prefix(1);
  while (!text.empty() && is_space(text.back()))
    text.remove_suffix(1);
  return text;
}

} // namespace

std::string_view permission_name(Permission permission) {
  const auto index = static_cast<std::size_t>(permission);
  return index < kPermissionNames.size() ? kPermissionNames[index]
                                         : std::string_view{};
}

std::optional<Permission> permission_from_name(std::string_view name) {
  // Case-insensitive: manifest/directive authors write "UI_Control" as
  // often as the canonical lowercase spelling; the vocabulary is ASCII.
  std::string slug(name);
  for (char &c : slug)
    if (c >= 'A' && c <= 'Z')
      c = static_cast<char>(c - 'A' + 'a');
  for (std::size_t i = 0; i < kPermissionNames.size(); ++i)
    if (kPermissionNames[i] == slug)
      return static_cast<Permission>(i);
  return std::nullopt;
}

bool Permission_set::has(Permission permission) const {
  if (has_direct(permission))
    return true;
  switch (permission) {
  // A write grant also answers the corresponding read.
  case Permission::filesystem_read:
    return has_direct(Permission::filesystem_write);
  case Permission::git_read:
    return has_direct(Permission::git_write) ||
           has_direct(Permission::git_network);
  default:
    return false;
  }
}

std::vector<std::string> Permission_set::names() const {
  std::vector<std::string> out;
  for (std::size_t i = 0; i < kPermissionNames.size(); ++i)
    if (has_direct(static_cast<Permission>(i)))
      out.emplace_back(kPermissionNames[i]);
  return out;
}

Permission_set all_permissions() {
  Permission_set out;
  for (std::size_t i = 0; i < kPermissionNames.size(); ++i)
    out.add(static_cast<Permission>(i));
  return out;
}

bool parse_permission_list(std::string_view text, Permission_set &out,
                           std::string &error) {
  error.clear();
  while (!text.empty()) {
    const std::size_t comma = text.find(',');
    const std::string_view item =
        trim(text.substr(0, comma == std::string_view::npos ? text.size()
                                                            : comma));
    if (!item.empty()) {
      const std::optional<Permission> permission = permission_from_name(item);
      if (!permission) {
        error = "unknown permission '" + std::string(item) + "'";
        return false;
      }
      out.add(*permission);
    }
    if (comma == std::string_view::npos)
      break;
    text.remove_prefix(comma + 1);
  }
  return true;
}

bool parse_permission_directive(std::string_view source, Permission_set &out,
                                std::string &error) {
  error.clear();
  // A UTF-8 BOM is legal at the start of a Lua file and must not hide the
  // first comment line.
  if (source.starts_with("\xEF\xBB\xBF"))
    source.remove_prefix(3);

  std::size_t pos = 0;
  while (pos <= source.size()) {
    const std::size_t newline = source.find('\n', pos);
    std::string_view line =
        source.substr(pos, newline == std::string_view::npos
                                ? std::string_view::npos
                                : newline - pos);
    pos = newline == std::string_view::npos ? source.size() + 1 : newline + 1;
    line = trim(line);
    if (line.empty())
      continue;
    if (line.starts_with("#!"))
      continue; // a shebang is part of the header block
    if (line.starts_with("--["))
      return false; // a block comment ends the scan: no directive
    if (!line.starts_with("--"))
      return false; // first executable line
    line.remove_prefix(2);
    line = trim(line);
    if (!line.starts_with("@permissions:"))
      continue; // an ordinary header comment
    line.remove_prefix(std::string_view("@permissions:").size());
    (void)parse_permission_list(trim(line), out, error);
    return true;
  }
  return false;
}

} // namespace otter::script
