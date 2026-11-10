// File-tree icons: a pure glyph/style map with no render, SDL or theme
// header. The classification and the override priority are unit-tested
// without a window, and the future otter.filetree.set_icons Lua binding can
// drive the set_* API directly.
//
// An icon carries a theme STYLE NAME, never a colour: the panel resolves the
// name through the applied StyleTable on every frame, so a theme switch
// repaints the tree without rebuilding the map.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>

namespace otter::ui {

// The bucket a file falls into when neither a name nor an extension override
// matches. It decides the default glyph and the theme style of the row.
enum class File_category : std::uint8_t {
  source,
  doc,
  config,
  image,
  binary,
  unknown
};

inline constexpr std::size_t kFileCategoryCount = 6;

struct Icon {
  std::string glyph;
  std::string style; // theme style name ("icon.source"), not a colour

  bool operator==(const Icon &) const = default;
};

class Icon_map {
public:
  Icon_map();

  // A directory glyph carries the node's state: closed ("▸") or open ("▾").
  // The marker IS the icon; directories get no second generic glyph.
  const Icon &dir_icon(bool expanded) const;

  // Exact file name (case-sensitive) -> extension (case-insensitive) ->
  // category -> unknown. The returned reference stays valid until the next
  // set_*. The extension tier keys off the final suffix only, so
  // set_extension("tar.gz") registers ".gz".
  const Icon &lookup(std::string_view name) const;

  // One of the six category glyphs; File_category::unknown is the terminal
  // fallback of lookup().
  const Icon &category_icon(File_category category) const;

  // Extension of `name`, lowercase and dot-prefixed (".gz" for "a.TAR.GZ"),
  // or empty when the name has none. By the filesystem convention a dotfile
  // is not an extension (".gitignore" -> ""), yet lookup() still consults it
  // as a whole-name key so dotfile overrides remain expressible.
  static std::string normalise_extension(std::string_view name);

  // Extension -> category, case-insensitive and dot-optional. It reads only
  // the built-in table: set_extension/set_category overrides do not change
  // classification (an override changes the row's icon, not its bucket).
  static File_category classify(std::string_view extension);

  // Replace (or add) an icon. Keys are normalised here, so the future Lua
  // binding can pass "cpp", ".CPP" or "Makefile" verbatim.
  void set_dir_icon(bool expanded, Icon icon);
  void set_name(std::string_view name, Icon icon);
  void set_extension(std::string_view extension, Icon icon);
  void set_category(File_category category, Icon icon);

private:
  static constexpr std::size_t index_of(File_category category) {
    return static_cast<std::size_t>(category);
  }

  // Case-insensitive ordering so lookup() can probe by_extension_ with a
  // string_view into the raw file name: folding case in the comparator avoids
  // materialising a lowercased std::string for every visible row per frame.
  struct Extension_less {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const;
  };

  // [0] closed, [1] open.
  std::array<Icon, 2> dir_;
  std::array<Icon, kFileCategoryCount> category_;
  // std::less<> lets find() take a string_view without a temporary (the
  // StyleTable convention); the maps hold a handful of entries.
  std::map<std::string, Icon, std::less<>> by_name_;
  std::map<std::string, Icon, Extension_less> by_extension_;
};

} // namespace otter::ui
