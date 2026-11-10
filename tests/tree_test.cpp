// File tree model: lazy loading, filtering, deterministic ordering,
// expansion and path-based selection. Everything runs inside temp
// directories; nothing depends on the process cwd.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "file/tree.h"

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using otter::file::Tree;
using otter::file::Tree_config;
using otter::file::TreeNode;

namespace {

// Owns one temp directory for a test and removes it (recursively) at the
// end, including when a test returns early on an unsupported platform.
struct Temp_dir {
  fs::path path;
  explicit Temp_dir(const std::string &name) {
    path = fs::temp_directory_path() / ("otter_tree_" + name);
    std::error_code ec;
    fs::remove_all(path, ec);
    fs::create_directories(path, ec);
  }
  ~Temp_dir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
  fs::path operator/(const std::string &name) const { return path / name; }
};

void make_dir(const fs::path &path) {
  std::error_code ec;
  fs::create_directories(path, ec);
}

void touch(const fs::path &path) {
  std::ofstream out(path, std::ios::binary);
  out << "x";
}

std::string join(const std::vector<std::string> &names) {
  std::string out;
  for (const std::string &name : names) {
    if (!out.empty())
      out += ',';
    out += name;
  }
  return out;
}

std::string visible_names(const Tree &tree) {
  std::vector<std::string> names;
  for (const TreeNode *node : tree.visible())
    names.push_back(node->name);
  return join(names);
}

const TreeNode *find_visible(const Tree &tree, std::string_view name) {
  for (const TreeNode *node : tree.visible())
    if (node->name == name)
      return node;
  return nullptr;
}

} // namespace

TEST_CASE("set_root adopts a directory and rejects non-directories") {
  Temp_dir dir("root");
  touch(dir / "file.txt");

  Tree tree;
  tree.set_root(dir / "file.txt"); // a regular file is not a root
  CHECK(tree.root_node() == nullptr);
  CHECK(tree.visible().empty());

  tree.set_root(dir / "does_not_exist");
  CHECK(tree.root_node() == nullptr);
  CHECK(tree.visible().empty());

  tree.set_root(dir.path);
  REQUIRE(tree.root_node() != nullptr);
  REQUIRE(tree.root_node()->loaded);
  CHECK(tree.root() == dir.path);
  // The root itself is never part of the visible list.
  CHECK(find_visible(tree, dir.path.filename().string()) == nullptr);
}

TEST_CASE("directories first, then case-insensitive names") {
  Temp_dir dir("sort");
  make_dir(dir / "zdir");
  make_dir(dir / "Adir");
  touch(dir / "beta.txt");
  touch(dir / "Alpha.txt");
  touch(dir / "gamma.txt");

  Tree tree;
  tree.set_root(dir.path);
  CHECK(visible_names(tree) == "Adir,zdir,Alpha.txt,beta.txt,gamma.txt");

  Tree_config config;
  config.dirs_first = false;
  tree.set_config(config);
  CHECK(visible_names(tree) == "Adir,Alpha.txt,beta.txt,gamma.txt,zdir");
}

TEST_CASE("ignore names are exact and hidden entries toggle") {
  Temp_dir dir("filter");
  make_dir(dir / ".git");
  make_dir(dir / "node_modules");
  make_dir(dir / "target");
  make_dir(dir / "build");
  touch(dir / ".hidden");
  touch(dir / "visible.txt");
  touch(dir / "keep");

  Tree tree;
  tree.set_root(dir.path);
  CHECK(visible_names(tree) == "keep,visible.txt");

  Tree_config config;
  config.show_hidden = true;
  tree.set_config(config);
  CHECK(visible_names(tree) == ".hidden,keep,visible.txt");
  // Exact ignore names still win over show_hidden.
  CHECK(find_visible(tree, ".git") == nullptr);
  CHECK(find_visible(tree, "node_modules") == nullptr);
  CHECK(find_visible(tree, "target") == nullptr);
  CHECK(find_visible(tree, "build") == nullptr);
}

TEST_CASE("a directory is read lazily on first expand") {
  Temp_dir dir("lazy");
  make_dir(dir / "sub");
  touch(dir / "sub" / "inner.txt");

  Tree tree;
  tree.set_root(dir.path);
  CHECK(visible_names(tree) == "sub");

  const TreeNode *sub = find_visible(tree, "sub");
  REQUIRE(sub != nullptr);
  CHECK(sub->is_dir);
  CHECK_FALSE(sub->loaded);
  CHECK(sub->children.empty());

  REQUIRE(tree.expand(dir / "sub"));
  const TreeNode *expanded = find_visible(tree, "sub");
  REQUIRE(expanded != nullptr);
  CHECK(expanded->loaded);
  CHECK(expanded->expanded);
  REQUIRE(expanded->children.size() == 1);
  CHECK(expanded->children.front()->name == "inner.txt");
  CHECK(visible_names(tree) == "sub,inner.txt");
}

TEST_CASE("expand and collapse change the visible pre-order") {
  Temp_dir dir("order");
  make_dir(dir / "a");
  make_dir(dir / "a" / "b");
  touch(dir / "a" / "b" / "file.txt");
  make_dir(dir / "c");

  Tree tree;
  tree.set_root(dir.path);
  CHECK(visible_names(tree) == "a,c");

  REQUIRE(tree.expand(dir / "a"));
  CHECK(visible_names(tree) == "a,b,c");

  REQUIRE(tree.expand(dir / "a" / "b"));
  CHECK(visible_names(tree) == "a,b,file.txt,c");

  REQUIRE(tree.collapse(dir / "a"));
  CHECK(visible_names(tree) == "a,c");

  // Collapsing keeps the children loaded AND remembers their open state, so
  // re-expanding restores the whole subtree (VS Code-style) for free.
  REQUIRE(tree.expand(dir / "a"));
  CHECK(visible_names(tree) == "a,b,file.txt,c");
  const TreeNode *b = find_visible(tree, "b");
  REQUIRE(b != nullptr);
  CHECK(b->loaded);
  CHECK(b->expanded);

  REQUIRE(tree.collapse(dir / "a" / "b"));
  CHECK(visible_names(tree) == "a,b,c");

  // Expanding a file (or an unknown path) is refused.
  CHECK_FALSE(tree.expand(dir / "a" / "b" / "file.txt"));
  CHECK_FALSE(tree.expand(dir / "nope"));
}

TEST_CASE("select_path expands the ancestors and selects the leaf") {
  Temp_dir dir("select_path");
  make_dir(dir / "a");
  make_dir(dir / "a" / "b");
  touch(dir / "a" / "b" / "target.txt");

  Tree tree;
  tree.set_root(dir.path);
  CHECK_FALSE(tree.select_path(dir / "missing.txt"));
  CHECK_FALSE(tree.select_path(dir.path)); // the root is not selectable

  REQUIRE(tree.select_path(dir / "a" / "b" / "target.txt"));
  CHECK(tree.selected() == dir / "a" / "b" / "target.txt");
  CHECK(visible_names(tree) == "a,b,target.txt");
  const auto index = tree.selected_index();
  REQUIRE(index.has_value());
  CHECK(*index == 2);
}

TEST_CASE("select_next and select_prev clamp at the ends") {
  Temp_dir dir("clamp");
  touch(dir / "a.txt");
  touch(dir / "b.txt");
  touch(dir / "c.txt");

  Tree tree;
  tree.set_root(dir.path);
  CHECK(visible_names(tree) == "a.txt,b.txt,c.txt");

  // No selection: next picks the first, prev the last.
  REQUIRE(tree.select_next());
  CHECK(tree.selected() == dir / "a.txt");
  REQUIRE(tree.select_prev());
  CHECK(tree.selected() == dir / "a.txt"); // clamped at the start

  REQUIRE(tree.select_next());
  CHECK(tree.selected() == dir / "b.txt");
  REQUIRE(tree.select_next());
  CHECK(tree.selected() == dir / "c.txt");
  REQUIRE(tree.select_next());
  CHECK(tree.selected() == dir / "c.txt"); // clamped at the end

  REQUIRE(tree.select_prev());
  CHECK(tree.selected() == dir / "b.txt");
}

TEST_CASE("refresh preserves expansion and selection") {
  Temp_dir dir("refresh");
  make_dir(dir / "sub");
  touch(dir / "sub" / "inner.txt");

  Tree tree;
  tree.set_root(dir.path);
  REQUIRE(tree.select_path(dir / "sub" / "inner.txt"));

  touch(dir / "new.txt");
  tree.refresh();

  const TreeNode *sub = find_visible(tree, "sub");
  REQUIRE(sub != nullptr);
  CHECK(sub->expanded);
  CHECK(tree.selected() == dir / "sub" / "inner.txt");
  CHECK(find_visible(tree, "inner.txt") != nullptr);
  CHECK(find_visible(tree, "new.txt") != nullptr);
}

TEST_CASE(
    "refresh falls back to the nearest index when the selection vanishes") {
  Temp_dir dir("vanish");
  touch(dir / "a.txt");
  touch(dir / "b.txt");
  touch(dir / "c.txt");

  Tree tree;
  tree.set_root(dir.path);
  CHECK(visible_names(tree) == "a.txt,b.txt,c.txt");
  REQUIRE(tree.select_path(dir / "b.txt"));
  REQUIRE(tree.selected_index().has_value());
  CHECK(*tree.selected_index() == 1);

  std::error_code ec;
  fs::remove(dir / "b.txt", ec);
  REQUIRE_FALSE(ec);

  tree.refresh();
  CHECK(visible_names(tree) == "a.txt,c.txt");
  REQUIRE(tree.selected_index().has_value());
  CHECK(*tree.selected_index() == 1); // clamped from the old index
  CHECK(tree.selected() == dir / "c.txt");
}

TEST_CASE("a directory symlink is shown as a file and never traversed") {
  Temp_dir dir("symlink");
  make_dir(dir / "real");
  touch(dir / "real" / "child.txt");

  std::error_code ec;
  fs::create_directory_symlink(dir / "real", dir / "link", ec);
  if (ec) {
    MESSAGE("skipping: directory symlinks are unsupported here");
    return;
  }

  Tree tree;
  tree.set_root(dir.path);
  const TreeNode *link = find_visible(tree, "link");
  REQUIRE(link != nullptr);
  CHECK(link->is_symlink);
  CHECK_FALSE(link->is_dir); // exposed as an openable file node

  // Traversal is refused, so the target's children never leak in through it.
  CHECK_FALSE(tree.expand(dir / "link"));
  CHECK_FALSE(link->loaded);
  CHECK(find_visible(tree, "child.txt") == nullptr);

  // The real directory still expands normally.
  const TreeNode *real = find_visible(tree, "real");
  REQUIRE(real != nullptr);
  CHECK(real->is_dir);
  REQUIRE(tree.expand(dir / "real"));
  CHECK(find_visible(tree, "child.txt") != nullptr);
  // link + real + the child under real; the child appears only once.
  CHECK(visible_names(tree) == "real,child.txt,link");
}

TEST_CASE("max_entries_per_dir stops and flags truncated") {
  Temp_dir dir("limit");
  make_dir(dir / "many");
  for (int i = 0; i < 6; ++i)
    touch(dir / "many" / ("f" + std::to_string(i) + ".txt"));

  Tree tree;
  Tree_config config;
  config.max_entries_per_dir = 3;
  tree.set_config(config);
  tree.set_root(dir.path);
  CHECK(visible_names(tree) == "many");

  REQUIRE(tree.expand(dir / "many"));
  const TreeNode *many = find_visible(tree, "many");
  REQUIRE(many != nullptr);
  CHECK(many->truncated);
  CHECK(many->children.size() == 3);
  // No fabricated "(more)" placeholder.
  for (const auto &child : many->children)
    CHECK(child->name.starts_with("f"));
}

TEST_CASE("a missing or unreadable directory is an empty loaded node") {
  Temp_dir dir("missing");
  make_dir(dir / "gone");

  Tree tree;
  tree.set_root(dir.path);
  REQUIRE(tree.expand(dir / "gone"));

  std::error_code ec;
  fs::remove(dir / "gone", ec);
  REQUIRE_FALSE(ec);

  // Reloading a vanished directory yields an empty, loaded node quietly.
  tree.refresh_node(dir / "gone");
  const TreeNode *gone = find_visible(tree, "gone");
  REQUIRE(gone != nullptr);
  CHECK(gone->loaded);
  CHECK(gone->children.empty());

#ifndef _WIN32
  if (::geteuid() != 0) { // root ignores permission bits
    Temp_dir locked_dir("unreadable");
    make_dir(locked_dir / "locked");
    std::error_code perm_ec;
    fs::permissions(locked_dir / "locked", fs::perms::none, perm_ec);
    if (!perm_ec) {
      Tree locked_tree;
      locked_tree.set_root(locked_dir.path);
      REQUIRE(locked_tree.expand(locked_dir / "locked"));
      const TreeNode *locked = find_visible(locked_tree, "locked");
      REQUIRE(locked != nullptr);
      CHECK(locked->loaded);
      CHECK(locked->children.empty());
      // Restore so the Temp_dir cleanup can recurse.
      fs::permissions(locked_dir / "locked", fs::perms::owner_all);
    }
  }
#endif
}

TEST_CASE("a root with a trailing separator still resolves its entries") {
  Temp_dir dir("trailing");
  make_dir(dir / "a");
  touch(dir / "a" / "leaf.txt");
  make_dir(dir / "b");

  fs::path trailing = dir.path;
  trailing += "/";

  Tree tree;
  tree.set_root(trailing);
  REQUIRE(tree.root_node() != nullptr);
  // The stored root has no empty trailing component and keeps its name.
  CHECK(tree.root() == dir.path);
  CHECK(tree.root_node()->name == dir.path.filename().string());
  CHECK(visible_names(tree) == "a,b");

  // The prefix walk must match the first real component, not an empty one.
  REQUIRE(tree.select_path(dir.path / "a"));
  CHECK(tree.selected() == dir.path / "a");

  // The same normalization applies to the requested path.
  fs::path trailing_child = dir.path / "a";
  trailing_child += "/";
  REQUIRE(tree.select_path(trailing_child));
  CHECK(tree.selected() == dir.path / "a");
}

TEST_CASE("refresh keeps an open subtree under a collapsed ancestor") {
  Temp_dir dir("nested_refresh");
  make_dir(dir / "a");
  make_dir(dir / "a" / "b");
  touch(dir / "a" / "b" / "c.txt");
  make_dir(dir / "a" / "b" / "d");

  Tree tree;
  tree.set_root(dir.path);
  REQUIRE(tree.expand(dir / "a"));
  REQUIRE(tree.expand(dir / "a" / "b"));
  REQUIRE(tree.expand(dir / "a" / "b" / "d"));
  REQUIRE(tree.collapse(dir / "a"));
  CHECK(visible_names(tree) == "a");

  tree.refresh();
  CHECK(visible_names(tree) == "a");

  // b (and d) were left open under the collapsed a; the rebuild must not
  // forget them.
  REQUIRE(tree.expand(dir / "a"));
  CHECK(visible_names(tree) == "a,b,d,c.txt");
  const TreeNode *b = find_visible(tree, "b");
  REQUIRE(b != nullptr);
  CHECK(b->expanded);
  const TreeNode *d = find_visible(tree, "d");
  REQUIRE(d != nullptr);
  CHECK(d->expanded);
}

TEST_CASE("refresh keeps a selection that is merely hidden") {
  Temp_dir dir("hidden_select");
  make_dir(dir / "a");
  make_dir(dir / "a" / "b");
  touch(dir / "a" / "b" / "leaf.txt");
  touch(dir / "top.txt");

  Tree tree;
  tree.set_root(dir.path);
  // select() does not expand, so the path is real but not visible.
  tree.select(dir / "a" / "b" / "leaf.txt");
  CHECK_FALSE(tree.selected_index().has_value());

  tree.refresh();
  // Existence, not visibility, decides whether the selection survived.
  CHECK(tree.selected() == dir / "a" / "b" / "leaf.txt");

  // Navigation still continues from its nearest visible ancestor.
  REQUIRE(tree.select_next());
  CHECK(tree.selected() == dir / "top.txt");
}

TEST_CASE(
    "refresh_node reopens descendants left open under a collapsed child") {
  Temp_dir dir("refresh_node");
  make_dir(dir / "q");
  make_dir(dir / "q" / "r");
  make_dir(dir / "q" / "r" / "s");
  touch(dir / "q" / "r" / "s" / "deep.txt");

  Tree tree;
  tree.set_root(dir.path);
  REQUIRE(tree.expand(dir / "q"));
  REQUIRE(tree.expand(dir / "q" / "r"));
  REQUIRE(tree.expand(dir / "q" / "r" / "s"));
  REQUIRE(tree.collapse(dir / "q" / "r"));
  CHECK(visible_names(tree) == "q,r");

  tree.refresh_node(dir / "q");
  CHECK(visible_names(tree) == "q,r");

  REQUIRE(tree.expand(dir / "q" / "r"));
  CHECK(visible_names(tree) == "q,r,s,deep.txt");
  const TreeNode *s = find_visible(tree, "s");
  REQUIRE(s != nullptr);
  CHECK(s->expanded);
}

TEST_CASE("refresh_node notices a directory replaced by a file") {
  Temp_dir dir("swap");
  make_dir(dir / "swap");
  touch(dir / "swap" / "old.txt");

  Tree tree;
  tree.set_root(dir.path);
  REQUIRE(tree.expand(dir / "swap"));
  CHECK(find_visible(tree, "old.txt") != nullptr);

  std::error_code ec;
  fs::remove_all(dir / "swap", ec);
  REQUIRE_FALSE(ec);
  touch(dir / "swap");

  tree.refresh_node(dir / "swap");
  const TreeNode *swap = find_visible(tree, "swap");
  REQUIRE(swap != nullptr);
  CHECK_FALSE(swap->is_dir);
  CHECK_FALSE(swap->is_symlink);
  CHECK(swap->children.empty());
}
