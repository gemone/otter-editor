// Plugin capabilities (phase 20). The permission names are the manifest's
// public vocabulary and the `-- @permissions:` directive's vocabulary; keep
// `permission_name`/`permission_from_name` in one table so the two cannot
// drift.
//
// A Permission_set records only what was DECLARED (the raw bits). `has()`
// applies the implication table, so a plugin granted `filesystem_write`
// also passes a `filesystem_read` check without listing both.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace otter::script {

enum class Permission : std::uint8_t {
  filesystem_read,
  filesystem_write,
  document_write,
  editor_control,
  ui_control,
  workspace_control,
  clipboard_write,
  process_spawn,
  git_read,
  git_write,
  git_network,
  session_write,
};

inline constexpr std::size_t kPermissionCount =
    static_cast<std::size_t>(Permission::session_write) + 1;

// The stable manifest spelling ("filesystem_read", ...).
std::string_view permission_name(Permission permission);
std::optional<Permission> permission_from_name(std::string_view name);

class Permission_set {
public:
  constexpr void add(Permission permission) { bits_ |= bit(permission); }

  [[nodiscard]] constexpr bool has_direct(Permission permission) const {
    return (bits_ & bit(permission)) != 0;
  }

  // Direct or implied by the table in permissions.cpp.
  [[nodiscard]] bool has(Permission permission) const;

  [[nodiscard]] constexpr bool empty() const { return bits_ == 0; }
  [[nodiscard]] constexpr std::uint32_t bits() const { return bits_; }

  // Directly declared names, enum order (implied names are not listed).
  [[nodiscard]] std::vector<std::string> names() const;

  friend bool operator==(const Permission_set &, const Permission_set &) =
      default;

private:
  static constexpr std::uint32_t bit(Permission permission) {
    return 1u << static_cast<unsigned>(permission);
  }

  std::uint32_t bits_ = 0;
};

// Every permission; the builtin trust shortcut and tests use it.
Permission_set all_permissions();

// Parse a comma-separated list ("a, b"); empty items are ignored. An unknown
// name fills `error` and returns false (the caller turns that into a
// manifest/directive load error rather than a silent grant).
bool parse_permission_list(std::string_view text, Permission_set &out,
                           std::string &error);

// Parse the leading `-- @permissions: a, b` directive from Lua source.
// Returns true when a directive was found. The scan stops at the first
// executable line and at a block comment; a shebang and blank/comment lines
// before the directive are skipped. `error` reports unknown names.
bool parse_permission_directive(std::string_view source, Permission_set &out,
                                std::string &error);

} // namespace otter::script
