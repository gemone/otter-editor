#include "platform/fonts.h"
#include "platform/path.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <set>

#ifdef _WIN32
#include <windows.h>
#endif

namespace otter::platform {
namespace {

std::vector<std::string> default_roots() {
  std::vector<std::string> roots;
#ifdef _WIN32
  char windows[MAX_PATH] = {};
  if (GetWindowsDirectoryA(windows, MAX_PATH) != 0)
    roots.emplace_back(std::string(windows) + "\\Fonts");
  if (char *local = std::getenv("LOCALAPPDATA"); local != nullptr)
    roots.emplace_back(std::string(local) + "\\Microsoft\\Windows\\Fonts");
#elif defined(__APPLE__)
  roots = {"/System/Library/Fonts", "/Library/Fonts", "/Network/Library/Fonts"};
#else
  roots = {"/usr/share/fonts", "/usr/local/share/fonts", "/usr/X11R6/lib/X11/fonts"};
#endif
  // The user's own fonts on every platform.
  if (const char *home = std::getenv("HOME"); home != nullptr) {
#ifdef _WIN32
    roots.emplace_back(std::string(home) + "\\Fonts");
#else
    roots.emplace_back(std::string(home) + "/.fonts");
    roots.emplace_back(std::string(home) + "/.local/share/fonts");
    roots.emplace_back(std::string(home) + "/Library/Fonts");
#endif
  }
  return roots;
}

std::string stem_of(const std::string &path) {
  return platform::path_to_utf8(platform::path_from_utf8(path).stem());
}

std::string lower(std::string s) {
  for (char &c : s)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

} // namespace

bool looks_like_font_file(const std::string &path) {
  std::ifstream in(platform::path_from_utf8(path), std::ios::binary);
  if (!in)
    return false; // missing, unreadable, or a directory
  unsigned char magic[4] = {};
  in.read(reinterpret_cast<char *>(magic), sizeof magic);
  if (in.gcount() != static_cast<std::streamsize>(sizeof magic))
    return false;
  const auto matches = [&](const char *signature) {
    return std::equal(magic, magic + 4,
                      reinterpret_cast<const unsigned char *>(signature));
  };
  // 0x00010000 is TrueType/OpenType; "true"/"typ1" Apple, "ttcf" collections,
  // "OTTO" OpenType CFF, "wOFF"/"wOF2" web fonts. SDL_ttf opens all of them.
  return matches("\x00\x01\x00\x00") || matches("true") || matches("typ1") ||
         matches("ttcf") || matches("OTTO") || matches("wOFF") ||
         matches("wOF2");
}

std::vector<std::string> font_files(const std::vector<std::string> &roots) {
  const std::vector<std::string> use = roots.empty() ? default_roots() : roots;
  std::set<std::string> found;
  std::error_code ec;
  for (const std::string &root : use) {
    if (!std::filesystem::exists(root, ec) || ec)
      continue;
    for (std::filesystem::recursive_directory_iterator it(root, ec), end;
         it != end; it.increment(ec)) {
      if (ec) {
        ec.clear();
        continue; // an unreadable subtree: skip, keep walking elsewhere
      }
      const auto &entry = *it;
      if (!entry.is_regular_file(ec) || ec)
        continue;
      const std::string path = platform::path_to_utf8(entry.path());
      if (looks_like_font_file(path))
        found.insert(path);
    }
  }
  return {found.begin(), found.end()};
}

std::optional<std::string> font_file_for(const std::string &family,
                                         const std::vector<std::string> &files) {
  const std::string want = lower(family);
  const std::optional<std::string> exact = [&]() -> std::optional<std::string> {
    for (const std::string &f : files)
      if (lower(stem_of(f)) == want)
        return f;
    return std::nullopt;
  }();
  if (exact)
    return exact;
  // Prefix matches; prefer a "Regular" spelling so the picked face opens
  // the upright weight first (a bold-only prefix hit is still a hit).
  const std::optional<std::string> prefixed =
      [&]() -> std::optional<std::string> {
        const std::string *best = nullptr;
        bool best_regular = false;
        for (const std::string &f : files) {
          const std::string stem = lower(stem_of(f));
          if (!stem.starts_with(want))
            continue;
          const bool regular = stem.find("regular") != std::string::npos;
          if (best == nullptr || (regular && !best_regular)) {
            best = &f;
            best_regular = regular;
          }
        }
        return best == nullptr ? std::optional<std::string>{} : *best;
      }();
  return prefixed;
}

} // namespace otter::platform
