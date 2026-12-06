// System font discovery: the standard font directories per platform,
// walked recursively for files whose magic bytes name a font format. The
// file stems (without extension) are the family names the Lua surface
// exposes; a family resolves back to one file for opening.
#pragma once

#include <optional>
#include <string>
#include <vector>

namespace otter::platform {

// True when the file's first four bytes match a known font container
// signature (TrueType/OpenType, collections, WOFF). A missing or
// unreadable path is false.
bool looks_like_font_file(const std::string &path);

// Every font file under the standard directories (Linux: the system and
// user font dirs; macOS: the Library chains; Windows: the Windows and
// user fonts dirs). Sorted, deduplicated. `roots` replaces the defaults
// for tests.
std::vector<std::string> font_files(
    const std::vector<std::string> &roots = {});

// The file for a family name: an exact stem match first (case-insensitive),
// then a stem that starts with the name, preferring a "Regular" spelling
// when several match. nullopt when nothing matches.
std::optional<std::string> font_file_for(const std::string &family,
                                         const std::vector<std::string> &files);

} // namespace otter::platform
