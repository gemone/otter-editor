#include "script/menu_registry.h"

#include <cctype>
#include <utility>

namespace otter::script {

void MenuRegistry::add(std::string name, std::string for_kind, std::string ext,
                       sol::protected_function fn, std::string owner) {
  // Duplicate name = replace in place: the registration order stays stable
  // for the card machinery (an override lands where the original did).
  for (Row &row : rows_) {
    if (row.name == name) {
      row.for_kind = std::move(for_kind);
      row.ext = std::move(ext);
      row.fn = std::move(fn);
      row.owner = std::move(owner);
      return;
    }
  }
  rows_.push_back(Row{std::move(name), std::move(for_kind), std::move(ext),
                      std::move(fn), std::move(owner)});
}

bool MenuRegistry::matches(const Row &row, bool is_dir, std::string_view ext) {
  if (row.for_kind == "any")
    return true;
  // A directory matches only the dir kind; every other row (file, ext
  // token) never lights up on a directory.
  if (is_dir)
    return row.for_kind == "dir";
  if (!row.ext.empty()) {
    // Case-insensitive extension compare (see Row's header comment).
    if (row.ext.size() != ext.size())
      return false;
    for (std::size_t i = 0; i < row.ext.size(); ++i)
      if (std::tolower(static_cast<unsigned char>(row.ext[i])) !=
          std::tolower(static_cast<unsigned char>(ext[i])))
        return false;
    return true;
  }
  return row.for_kind == "file";
}

} // namespace otter::script
