// The filesystem half of the plugin management api (phase 20): installing a
// local directory or single .lua file into <config_dir>/plugins and removing
// an installed user copy. sol-free so the Lua bindings and the App manager
// share one implementation; callers own the caller gate, logging and the
// deferred reload (a successful install/remove changes what the loader must
// scan, so the caller requests the reload).
#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace otter::script {

// [A-Za-z0-9_-]+: the name becomes a directory entry under plugins/.
bool valid_plugin_name(std::string_view name);

struct Install_result {
  bool ok = false;
  // Either installed form (<name>/ or <name>.lua) exists and overwrite was
  // false (name is filled so the caller can offer a replace confirmation).
  bool exists = false;
  std::string name;
  // Human-readable failure text; empty on success.
  std::string error;
  // Non-fatal post-success cleanup trouble (a leftover hidden backup that
  // could not be removed); empty in the normal case.
  std::string warning;
};

// Copies a local directory or a single .lua file into
// <config_root>/plugins/<name> (or <name>.lua). The copy is staged next to
// the destination under a dot-hidden name and swapped, so a failed copy
// never touches the installed copy; a source that contains the destination
// is refused. Installing a plugin under a name that already exists in the
// other form replaces that copy too, so only one form survives.
Install_result install_plugin(std::string_view source_utf8, bool overwrite,
                              const std::filesystem::path &config_root);

struct Remove_result {
  // At least one installed copy (directory or single file) was deleted.
  bool removed = false;
  // A part of the removal failed (the removals that succeeded still count).
  bool failed = false;
  // On-disk state may have changed (a removal was attempted): callers
  // should reload even when `failed` is set.
  bool changed = false;
  std::string error;
};

// Removes the installed copy of a `user-plugin:<name>` id. Ids outside that
// root, invalid names and config-unavailable cases report removed=false
// with a non-empty error.
Remove_result remove_plugin(std::string_view id,
                            const std::filesystem::path &config_root);

} // namespace otter::script
