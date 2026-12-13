// Path helpers that must not pretend the platforms are the same.
//
// long_path: Windows refuses paths past MAX_PATH unless they carry the
// \\?\ prefix (or the process is long-path aware); every DIRECT Win32 call
// site runs its path through this first. std::filesystem's own functions
// already handle long paths, so they do not. POSIX is the identity.
//
// normalize_for_comparison: the key form for deduplication (recent files,
// workspace lists). It resolves symlinks and, on Windows, folds case —
// there the same file has many spellings. It costs system calls, so it
// belongs on open/record paths, never in a per-frame cache lookup (that one
// uses lexically_normal plus case folding only).

#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace otter::platform {

std::filesystem::path long_path(const std::filesystem::path &path);
std::filesystem::path normalize_for_comparison(const std::filesystem::path &path);

// The internal narrow encoding is UTF-8 on every platform. path::string()
// uses the ANSI code page on Windows (and throws for a name outside it)
// while every other layer — the file API, the git kernel, LSP URIs, the Lua
// bindings, the fuzzy index — already speaks UTF-8, so a path that crossed
// the app once came back as different bytes. These two helpers are the only
// sanctioned meeting point; the Win32 boundary below them converts UTF-8 to
// UTF-16 (see utf8_to_utf16).
inline std::string path_to_utf8(const std::filesystem::path &path) {
  const std::u8string bytes = path.u8string();
  return std::string(reinterpret_cast<const char *>(bytes.data()),
                     bytes.size());
}

inline std::filesystem::path path_from_utf8(std::string_view text) {
  const auto *bytes = reinterpret_cast<const char8_t *>(text.data());
  return std::filesystem::path(std::u8string(bytes, bytes + text.size()));
}

} // namespace otter::platform
