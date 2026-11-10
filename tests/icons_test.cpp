// File-tree icon map: lookup priority (name > extension > category >
// unknown), case-insensitive extensions, the six category buckets and the
// theme STYLE NAMES the glyphs carry. No window, no render backend.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <string>

#include "ui/icons.h"

using otter::ui::File_category;
using otter::ui::Icon;
using otter::ui::Icon_map;

TEST_CASE("directories carry the open/closed marker as their icon") {
  Icon_map icons;
  CHECK(icons.dir_icon(false).glyph == "\xE2\x96\xB8"); // ▸
  CHECK(icons.dir_icon(true).glyph == "\xE2\x96\xBE");  // ▾
  CHECK(icons.dir_icon(false).style == "icon.dir");
  CHECK(icons.dir_icon(true).style == "icon.dir");
  icons.set_dir_icon(true, Icon{"*", "icon.doc"});
  CHECK(icons.dir_icon(true).glyph == "*");
  CHECK(icons.dir_icon(false).glyph == "\xE2\x96\xB8"); // untouched
}

TEST_CASE("lookup resolves name before extension before category") {
  Icon_map icons;
  // Name tier: the built-in build-file overrides.
  CHECK(icons.lookup("Makefile").style == "icon.config");
  CHECK(icons.lookup("CMakeLists.txt").style == "icon.config");
  // Extension tier: .cpp is source.
  CHECK(icons.lookup("main.cpp").style == "icon.source");
  // Category tier through the same extension.
  CHECK(icons.category_icon(File_category::source).style == "icon.source");
  // Unknown tier for a file with no dot at all.
  CHECK(icons.lookup("LICENSE").style == "icon.unknown");

  // An exact-name entry beats the extension of the same file.
  icons.set_name("special.cpp", Icon{"N", "icon.doc"});
  CHECK(icons.lookup("special.cpp").glyph == "N");
  CHECK(icons.lookup("other.cpp").glyph ==
        icons.category_icon(File_category::source).glyph);

  // An extension entry beats the category bucket.
  icons.set_extension(".cpp", Icon{"X", "icon.image"});
  CHECK(icons.lookup("other.cpp").glyph == "X");
  CHECK(icons.lookup("special.cpp").glyph == "N");
  // Classification is independent of the icon overrides.
  CHECK(Icon_map::classify(".cpp") == File_category::source);
}

TEST_CASE("extension matching folds case") {
  Icon_map icons;
  CHECK(icons.lookup("MAIN.CPP").style == "icon.source");
  CHECK(icons.lookup("notes.Md").style == "icon.doc");
  CHECK(icons.lookup("photo.JPEG").style == "icon.image");
  CHECK(icons.lookup("archive.TAR.GZ").style == "icon.binary");
  // An override registered without a dot matches the same file.
  icons.set_extension("CPP", Icon{"C", "icon.config"});
  CHECK(icons.lookup("main.cpp").glyph == "C");
  CHECK(icons.lookup("main.Cpp").glyph == "C");
}

TEST_CASE("classify covers all six categories") {
  CHECK(Icon_map::classify(".cpp") == File_category::source);
  CHECK(Icon_map::classify(".md") == File_category::doc);
  CHECK(Icon_map::classify(".json") == File_category::config);
  CHECK(Icon_map::classify(".png") == File_category::image);
  CHECK(Icon_map::classify(".exe") == File_category::binary);
  CHECK(Icon_map::classify(".unknownext") == File_category::unknown);
  CHECK(Icon_map::classify("") == File_category::unknown);
  // Dot optional and case-insensitive.
  CHECK(Icon_map::classify("CPP") == File_category::source);
  CHECK(Icon_map::classify(".YML") == File_category::config);
}

TEST_CASE("set_category replaces the bucket glyph and style") {
  Icon_map icons;
  icons.set_category(File_category::source, Icon{"S", "icon.binary"});
  CHECK(icons.lookup("main.cpp") == Icon{"S", "icon.binary"});
  icons.set_category(File_category::unknown, Icon{"?", "icon.doc"});
  CHECK(icons.lookup("LICENSE") == Icon{"?", "icon.doc"});
  CHECK(icons.lookup("") == Icon{"?", "icon.doc"});
  // The other buckets are untouched.
  CHECK(icons.lookup("README.md").style == "icon.doc");
}

TEST_CASE("normalise_extension follows the filesystem convention") {
  CHECK(Icon_map::normalise_extension("main.cpp") == ".cpp");
  CHECK(Icon_map::normalise_extension("archive.tar.gz") == ".gz");
  CHECK(Icon_map::normalise_extension("README") == "");
  CHECK(Icon_map::normalise_extension("trailing.") == "");
  CHECK(Icon_map::normalise_extension(".gitignore") == ""); // dotfile
  CHECK(Icon_map::normalise_extension("") == "");
  CHECK(Icon_map::normalise_extension("UPPER.CPP") == ".cpp");
}

TEST_CASE("dotfiles use their whole name as an override key") {
  Icon_map icons;
  // Built-in config classification reaches dotfiles through the whole name.
  CHECK(icons.lookup(".gitignore").style == "icon.config");
  CHECK(icons.lookup(".editorconfig").style == "icon.config");
  // A dotfile without an entry stays unknown, not a suffix match.
  CHECK(icons.lookup(".profile").style == "icon.unknown");
  icons.set_extension(".profile", Icon{"P", "icon.source"});
  CHECK(icons.lookup(".profile").glyph == "P");
  // ".config.json" still splits on its real extension.
  CHECK(icons.lookup(".config.json").style == "icon.config");
}

TEST_CASE("extension overrides reduce to the final suffix") {
  Icon_map icons;
  // "tar.gz" must register the same key lookup() derives (".gz"), or the
  // override would never match a real file name.
  icons.set_extension("tar.gz", Icon{"G", "icon.config"});
  CHECK(icons.lookup("x.tar.gz").glyph == "G");
  CHECK(icons.lookup("x.TAR.GZ").glyph == "G");
  // A single suffix or a dotfile key is stored whole, as before.
  icons.set_extension(".profile", Icon{"P", "icon.source"});
  CHECK(icons.lookup(".profile").glyph == "P");
  // A bare token still gains its leading dot.
  icons.set_extension("cpp", Icon{"C", "icon.config"});
  CHECK(icons.lookup("main.cpp").glyph == "C");
}

TEST_CASE("name overrides stay case-sensitive") {
  Icon_map icons;
  CHECK(icons.lookup("Makefile").style == "icon.config");
  CHECK(icons.lookup("makefile").style == "icon.unknown");
}
