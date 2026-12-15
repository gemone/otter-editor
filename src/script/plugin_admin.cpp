#include "script/plugin_admin.h"

#include "platform/config.h"
#include "platform/path.h"

#include <chrono>
#include <system_error>

namespace otter::script {

bool valid_plugin_name(std::string_view name) {
  if (name.empty())
    return false;
  for (const char ch : name) {
    const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                    (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
    if (!ok)
      return false;
  }
  return true;
}

Install_result install_plugin(std::string_view source_utf8, bool overwrite,
                              const std::filesystem::path &config_root) {
  Install_result result;
  const std::string source(source_utf8);
  const auto append_warning = [&result](const std::string &message) {
    if (!result.warning.empty())
      result.warning += "; ";
    result.warning += message;
  };
  std::error_code ec;
  const std::filesystem::path src = platform::path_from_utf8(source_utf8);
  const bool src_is_dir = std::filesystem::is_directory(src, ec);
  if (ec) {
    result.error = "cannot inspect '" + source + "': " + ec.message();
    return result;
  }
  const bool src_is_file =
      !src_is_dir && std::filesystem::is_regular_file(src, ec);
  if (ec) {
    result.error = "cannot inspect '" + source + "': " + ec.message();
    return result;
  }
  if (!src_is_dir && !src_is_file) {
    result.error = "'" + source + "' is not a directory or a .lua file";
    return result;
  }
  if (src_is_file && platform::path_to_utf8(src.extension()) != ".lua") {
    result.error = "'" + source + "' is not a .lua file";
    return result;
  }
  // A pasted directory path often keeps its trailing separator; filename()
  // is empty on that spelling, so name the parent instead.
  std::filesystem::path named = src;
  if (named.filename().empty() && named.has_parent_path())
    named = named.parent_path();
  const std::string name =
      platform::path_to_utf8(src_is_dir ? named.filename() : named.stem());
  result.name = name;
  if (!valid_plugin_name(name)) {
    result.error = "invalid plugin name '" + name + "'";
    return result;
  }
  if (config_root.empty()) {
    result.error = "config directory is unavailable";
    return result;
  }
  const std::filesystem::path plugins_root = config_root / "plugins";
  if (auto made = platform::ensure_dir(plugins_root); !made) {
    result.error = platform::message(made.error());
    return result;
  }
  // Reclaim hidden staging/backup leftovers of an interrupted earlier install
  // (a locked copy included) before making new ones; best effort, reported
  // as a warning. The loader skips dot-prefixed entries, so none of these
  // are ever catalog entries.
  {
    std::error_code iter_ec;
    for (std::filesystem::directory_iterator it(plugins_root, iter_ec), end;
         !iter_ec && it != end; it.increment(iter_ec)) {
      const std::string filename =
          platform::path_to_utf8(it->path().filename());
      if (filename.empty() || filename.front() != '.')
        continue;
      std::error_code rm_ec;
      std::filesystem::remove_all(it->path(), rm_ec);
      if (rm_ec)
        append_warning("could not clear leftover '" + filename +
                       "': " + rm_ec.message());
    }
    if (iter_ec)
      append_warning("could not scan '" + platform::path_to_utf8(plugins_root) +
                     "' for leftovers: " + iter_ec.message());
  }
  // A plugin identity has two installed forms (<name>/ and <name>.lua): both
  // map to owner id `user-plugin:<name>`, so both count as "already
  // installed" and an overwrite removes the other form.
  const std::filesystem::path dir_dest =
      plugins_root / platform::path_from_utf8(name);
  const std::filesystem::path file_dest =
      plugins_root / platform::path_from_utf8(name + ".lua");
  const std::filesystem::path dest = src_is_dir ? dir_dest : file_dest;
  const std::filesystem::path other = src_is_dir ? file_dest : dir_dest;
  // A source that contains a destination (e.g. the whole config dir) would
  // recurse into its own copy; reject it. source == dest is allowed and
  // handled by the staged swap below.
  for (const std::filesystem::path *target : {&dest, &other}) {
    std::error_code canon_ec;
    const std::filesystem::path canon_src =
        std::filesystem::weakly_canonical(src, canon_ec);
    const std::filesystem::path canon_dest =
        std::filesystem::weakly_canonical(*target, canon_ec);
    if (!canon_ec && canon_src != canon_dest) {
      const std::filesystem::path rel =
          std::filesystem::relative(canon_dest, canon_src, canon_ec);
      if (!canon_ec && !rel.empty() &&
          *rel.begin() != std::filesystem::path("..")) {
        result.error = "source contains the destination; refusing the "
                       "recursive copy";
        return result;
      }
    }
  }
  const bool dest_exists = std::filesystem::exists(dest, ec);
  if (ec) {
    result.error = "cannot inspect destination '" +
                   platform::path_to_utf8(dest) + "': " + ec.message();
    return result;
  }
  ec.clear();
  const bool other_exists = std::filesystem::exists(other, ec);
  if (ec) {
    result.error = "cannot inspect destination '" +
                   platform::path_to_utf8(other) + "': " + ec.message();
    return result;
  }
  if ((dest_exists || other_exists) && !overwrite) {
    result.exists = true;
    result.error = "'" + name + "' is already installed";
    return result;
  }
  // Reclaim hidden staging/backup leftovers of an interrupted earlier install
  // (a locked copy included) before making new ones; best effort, reported
  // as a warning. The loader skips dot-prefixed entries, so none of these
  // are ever catalog entries.
  {
    std::error_code iter_ec;
    for (std::filesystem::directory_iterator it(plugins_root, iter_ec), end;
         !iter_ec && it != end; it.increment(iter_ec)) {
      const std::string filename =
          platform::path_to_utf8(it->path().filename());
      if (filename.empty() || filename.front() != '.')
        continue;
      std::error_code rm_ec;
      std::filesystem::remove_all(it->path(), rm_ec);
      if (rm_ec)
        append_warning("could not clear leftover '" + filename +
                       "': " + rm_ec.message());
    }
    if (iter_ec)
      append_warning("could not scan '" + platform::path_to_utf8(plugins_root) +
                     "' for leftovers: " + iter_ec.message());
  }
  // Stage into a dot-hidden sibling (the loader skips names outside the
  // plugin charset, so a crash-leftover never becomes a catalog entry) and
  // swap: a failed copy never touches the installed copy, and overwrite
  // moves the old copies to backups first so a failed final rename can
  // restore them.
  const std::string suffix =
      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
  const std::filesystem::path staging =
      plugins_root /
      platform::path_from_utf8(".installing-" + name + "-" + suffix);
  const std::filesystem::path backup_dest =
      plugins_root / platform::path_from_utf8(".old-" + name + "-" + suffix);
  const std::filesystem::path backup_other =
      plugins_root /
      platform::path_from_utf8(".old-other-" + name + "-" + suffix);
  const auto cleanup_staging = [&staging] {
    std::error_code cleanup_ec;
    std::filesystem::remove_all(staging, cleanup_ec);
  };
  if (src_is_dir) {
    std::filesystem::copy(src, staging,
                          std::filesystem::copy_options::recursive, ec);
  } else {
    const bool copied = std::filesystem::copy_file(src, staging, ec);
    if (!ec && !copied)
      ec = std::make_error_code(std::errc::io_error);
  }
  if (ec) {
    cleanup_staging();
    result.error = "cannot copy '" + source + "': " + ec.message();
    return result;
  }
  bool dest_moved = false;
  bool other_moved = false;
  if (dest_exists) {
    std::filesystem::rename(dest, backup_dest, ec);
    if (ec) {
      cleanup_staging();
      result.error = "cannot replace '" + platform::path_to_utf8(dest) +
                     "': " + ec.message();
      return result;
    }
    dest_moved = true;
  }
  if (other_exists) {
    std::filesystem::rename(other, backup_other, ec);
    if (ec) {
      std::error_code restore_ec;
      if (dest_moved)
        std::filesystem::rename(backup_dest, dest, restore_ec);
      cleanup_staging();
      result.error = "cannot replace '" + platform::path_to_utf8(other) +
                     "': " + ec.message();
      if (restore_ec)
        result.error += "; could not restore the previous copy; it remains "
                        "at '" + platform::path_to_utf8(backup_dest) + "'";
      return result;
    }
    other_moved = true;
  }
  std::filesystem::rename(staging, dest, ec);
  if (ec) {
    cleanup_staging();
    std::string restore_error;
    const auto restore = [&restore_error](const std::filesystem::path &from,
                                          const std::filesystem::path &to) {
      std::error_code restore_ec;
      std::filesystem::rename(from, to, restore_ec);
      if (restore_ec) {
        if (!restore_error.empty())
          restore_error += "; ";
        restore_error += "could not restore the previous copy; it remains "
                         "at '" + platform::path_to_utf8(from) + "'";
      }
    };
    if (other_moved)
      restore(backup_other, other);
    if (dest_moved)
      restore(backup_dest, dest);
    result.error = "cannot finish '" + name + "': " + ec.message();
    if (!restore_error.empty())
      result.error += "; " + restore_error;
    return result;
  }
  const auto drop_backup = [&append_warning](const std::filesystem::path &backup,
                                             bool moved) {
    if (!moved)
      return;
    std::error_code cleanup_ec;
    std::filesystem::remove_all(backup, cleanup_ec);
    if (cleanup_ec)
      append_warning("could not remove backup '" +
                     platform::path_to_utf8(backup) + "': " +
                     cleanup_ec.message());
  };
  drop_backup(backup_dest, dest_moved);
  drop_backup(backup_other, other_moved);
  result.ok = true;
  return result;
}

Remove_result remove_plugin(std::string_view id,
                            const std::filesystem::path &config_root) {
  Remove_result result;
  constexpr std::string_view prefix = "user-plugin:";
  if (!id.starts_with(prefix)) {
    result.error = "'" + std::string(id) + "' is not a user plugin id";
    return result;
  }
  const std::string_view name_view = id.substr(prefix.size());
  if (!valid_plugin_name(name_view)) {
    result.error = "invalid plugin name '" + std::string(name_view) + "'";
    return result;
  }
  if (config_root.empty()) {
    result.error = "config directory is unavailable";
    return result;
  }
  const std::string name(name_view);
  const std::filesystem::path plugins_root = config_root / "plugins";
  const std::filesystem::path dir_path =
      plugins_root / platform::path_from_utf8(name_view);
  const std::filesystem::path file_path =
      plugins_root / platform::path_from_utf8(name + ".lua");
  std::error_code ec;
  const auto missing = [](const std::error_code &error) {
    return error == std::errc::no_such_file_or_directory ||
           error == std::errc::not_a_directory;
  };
  const auto append_error = [&result](const std::string &message) {
    if (!result.error.empty())
      result.error += "; ";
    result.error += message;
  };
  if (std::filesystem::is_directory(dir_path, ec) && !ec) {
    std::error_code rm_ec;
    std::filesystem::remove_all(dir_path, rm_ec);
    // remove_all deletes as much as it can before reporting an error, so
    // the on-disk set may have changed even when it fails.
    result.changed = true;
    if (rm_ec) {
      result.failed = true;
      append_error("cannot remove '" + platform::path_to_utf8(dir_path) +
                   "': " + rm_ec.message());
    } else {
      result.removed = true;
    }
  } else if (ec && !missing(ec)) {
    result.failed = true;
    append_error("cannot inspect '" + platform::path_to_utf8(dir_path) +
                 "': " + ec.message());
  }
  ec.clear();
  if (std::filesystem::is_regular_file(file_path, ec) && !ec) {
    std::error_code rm_ec;
    std::filesystem::remove(file_path, rm_ec);
    result.changed = true;
    if (rm_ec) {
      result.failed = true;
      append_error("cannot remove '" + platform::path_to_utf8(file_path) +
                   "': " + rm_ec.message());
    } else {
      result.removed = true;
    }
  } else if (ec && !missing(ec)) {
    result.failed = true;
    append_error("cannot inspect '" + platform::path_to_utf8(file_path) +
                 "': " + ec.message());
  }
  if (!result.removed && !result.failed)
    append_error("'" + name + "' is not installed");
  return result;
}

} // namespace otter::script
