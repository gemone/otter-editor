// One directory listing for the internal file manager. The model is pure
// filesystem work (no UI): current directory, sorted entries and the parent
// hop. It is deliberately separate from the project tree: the manager can
// walk the whole filesystem, the tree is rooted at one workspace.

#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace otter::file {

struct Browser_entry {
  std::filesystem::path path;
  std::string name;
  bool is_dir = false;
};

class Browser {
public:
  // Read `dir` and rebuild the listing. False (and the previous listing kept)
  // when the path is not a readable directory.
  bool set_dir(const std::filesystem::path &dir);
  const std::filesystem::path &dir() const { return dir_; }

  // Parent ".." first (when one exists), then directories, then files; each
  // group case-insensitive by name. A failed read yields an empty listing.
  const std::vector<Browser_entry> &entries() const { return entries_; }

  // Move to the parent directory; false at the filesystem root.
  bool up();

private:
  void load();

  std::filesystem::path dir_;
  std::vector<Browser_entry> entries_;
};

} // namespace otter::file
