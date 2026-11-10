// Internal file manager model: one directory listing, ordering, the parent
// hop and the unreadable-directory contract. SDL-free — plain filesystem
// round trips under fresh temp directories, no window and no Document.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "env_helper.h"
#include "file/browser.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

namespace fs = std::filesystem;

// One disposable directory per case, removed on scope exit.
struct Temp_tree {
  explicit Temp_tree(const std::string &name)
      : root(otter::test::fresh_temp_dir(name)) {
    std::error_code ec;
    fs::create_directories(root, ec);
  }
  ~Temp_tree() {
    std::error_code ec;
    fs::remove_all(root, ec);
  }
  void file(const std::string &relative, const std::string &content) {
    const fs::path path = root / relative;
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary);
    out << content;
  }
  fs::path root;
};

// Names in listing order; the synthetic parent hop shows up as "..".
std::vector<std::string> names(const otter::file::Browser &browser) {
  std::vector<std::string> out;
  for (const otter::file::Browser_entry &entry : browser.entries())
    out.push_back(entry.name);
  return out;
}

} // namespace

TEST_CASE("Browser::set_dir lists parent, directories and files") {
  Temp_tree tree("otter_browser_listing");
  tree.file("zeta.txt", "Z\n");
  tree.file("Alpha.txt", "A\n");
  tree.file("src/beta.cpp", "B\n");

  otter::file::Browser browser;
  REQUIRE(browser.set_dir(tree.root));
  CHECK(browser.dir() == tree.root.lexically_normal());

  const std::vector<std::string> listed = names(browser);
  // ".." first, then directories, then files; case-insensitive by name.
  REQUIRE(listed.size() == 4);
  CHECK(listed[0] == "..");
  CHECK(listed[1] == "src");
  CHECK(listed[2] == "Alpha.txt");
  CHECK(listed[3] == "zeta.txt");

  // What the popup needs to draw/navigate: the directory flag and a path
  // that joined with the name resolves to the entry.
  const auto &entries = browser.entries();
  CHECK(entries[1].is_dir);
  CHECK_FALSE(entries[2].is_dir);
  CHECK(entries[2].path == tree.root / "Alpha.txt");
}

TEST_CASE("Browser::set_dir keeps the previous listing on a bad path") {
  Temp_tree tree("otter_browser_bad_path");
  tree.file("keep.txt", "K\n");
  otter::file::Browser browser;
  REQUIRE(browser.set_dir(tree.root));

  CHECK_FALSE(browser.set_dir(tree.root / "missing"));
  CHECK_FALSE(browser.set_dir(tree.root / "keep.txt")); // a file, not a dir
  CHECK(browser.dir() == tree.root.lexically_normal());
  const std::vector<std::string> listed = names(browser);
  CHECK(std::find(listed.begin(), listed.end(), "keep.txt") != listed.end());
}

TEST_CASE("Browser::up walks to the parent and refuses the root") {
  Temp_tree tree("otter_browser_up");
  tree.file("a/b/inner.txt", "I\n");
  otter::file::Browser browser;
  REQUIRE(browser.set_dir(tree.root / "a" / "b"));

  REQUIRE(browser.up());
  CHECK(browser.dir() == (tree.root / "a").lexically_normal());
  REQUIRE(browser.up());
  CHECK(browser.dir() == tree.root.lexically_normal());

  // The root hop is the only refusal: nothing above the filesystem root.
  otter::file::Browser root;
  REQUIRE(root.set_dir(fs::path("/")));
  const fs::path before = root.dir();
  CHECK_FALSE(root.up());
  CHECK(root.dir() == before);
}

TEST_CASE("Browser: an empty directory has only the parent hop") {
  Temp_tree tree("otter_browser_empty");
  std::error_code ec;
  fs::create_directories(tree.root / "empty", ec);
  otter::file::Browser browser;
  REQUIRE(browser.set_dir(tree.root / "empty"));
  const std::vector<std::string> listed = names(browser);
  REQUIRE(listed.size() == 1);
  CHECK(listed[0] == "..");
  CHECK(browser.entries()[0].is_dir);
}
