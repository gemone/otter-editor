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
  const std::string_view source = source_utf8;
  std::error_code ec;
  const std::filesystem::path src = platform::path_from_utf8(source_utf8);
  const bool src_is_dir = std::filesystem::is_directory(src, ec);
  if (ec) {
    result.error = "cannot inspect '" + std::string(source) +
                   "': " + ec.message();
    return result;
  }
  const bool src_is_file =
      !src_is_dir && std::filesystem::is_regular_file(src, ec);
  if (ec) {
    result.error = "cannot inspect '" + std::string(source) +
                   "': " + ec.message();
    return result;
  }
  if (!src_is_dir && !src_is_file) {
    result.error = "'" + std::string(source) +
                   "' is not a directory or a .lua file";
    return result;
  }
  if (src_is_file && platform::path_to_utf8(src.extension()) != ".lua") {
    result.error = "'" + std::string(source) + "' is not a .lua file";
    return result;
  }
  const std::string name =
      platform::path_to_utf8(src_is_dir ? src.filename() : src.stem());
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
  const std::filesystem::path dest =
      plugins_root /
      platform::path_from_utf8(src_is_dir ? name : name + ".lua");
  // A source that contains the destination (e.g. the whole config dir)
  // would recurse into its own copy; reject it. source == dest is allowed
  // and handled by the staged swap below.
  {
    std::error_code canon_ec;
    const std::filesystem::path canon_src =
        std::filesystem::weakly_canonical(src, canon_ec);
    const std::filesystem::path canon_dest =
        std::filesystem::weakly_canonical(dest, canon_ec);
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
  if (dest_exists && !overwrite) {
    result.exists = true;
    result.error = "'" + name + "' is already installed";
    return result;
  }
  // Stage into a unique sibling temp and swap: a failed copy never touches
  // the installed copy, and overwrite moves the old copy to a backup first
  // so a failed final rename can restore it.
  std::filesystem::path staging = dest;
  staging += ".installing-" +
             std::to_string(std::chrono::steady_clock::now()
                                .time_since_epoch()
                                .count());
  std::error_code rm_ec;
  std::filesystem::remove_all(staging, rm_ec);
  if (rm_ec) {
    result.error = "cannot clear stale staging '" +
                   platform::path_to_utf8(staging) + "': " + rm_ec.message();
    return result;
  }
  if (src_is_dir) {
    std::filesystem::copy(src, staging,
                          std::filesystem::copy_options::recursive, ec);
  } else {
    const bool copied = std::filesystem::copy_file(src, staging, ec);
    if (!ec && !copied)
      ec = std::make_error_code(std::errc::io_error);
  }
  if (ec) {
    std::error_code cleanup_ec;
    std::filesystem::remove_all(staging, cleanup_ec);
    result.error = "cannot copy '" + std::string(source) +
                   "': " + ec.message();
    return result;
  }
  std::filesystem::path backup = dest;
  backup += ".old";
  bool dest_moved = false;
  if (dest_exists) {
    std::filesystem::remove_all(backup, rm_ec);
    if (rm_ec) {
      std::error_code cleanup_ec;
      std::filesystem::remove_all(staging, cleanup_ec);
      result.error = "cannot clear stale backup '" +
                     platform::path_to_utf8(backup) + "': " +
                     rm_ec.message();
      return result;
    }
    std::filesystem::rename(dest, backup, rm_ec);
    if (rm_ec) {
      std::error_code cleanup_ec;
      std::filesystem::remove_all(staging, cleanup_ec);
      result.error = "cannot replace '" + platform::path_to_utf8(dest) +
                     "': " + rm_ec.message();
      return result;
    }
    dest_moved = true;
  }
  std::filesystem::rename(staging, dest, ec);
  if (ec) {
    std::error_code cleanup_ec;
    std::filesystem::remove_all(staging, cleanup_ec);
    if (dest_moved) {
      std::error_code restore_ec;
      std::filesystem::rename(backup, dest, restore_ec);
      if (restore_ec)
        result.error = "could not restore the previous copy; it remains at '" +
                       platform::path_to_utf8(backup) + "'";
    }
    if (result.error.empty())
      result.error = "cannot finish '" + name + "': " + ec.message();
    return result;
  }
  if (dest_moved) {
    std::error_code cleanup_ec;
    std::filesystem::remove_all(backup, cleanup_ec);
  }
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
  const std::filesystem::path plugins_root = config_root / "plugins";
  const std::filesystem::path dir_path =
      plugins_root / platform::path_from_utf8(name_view);
  const std::filesystem::path file_path =
      plugins_root / platform::path_from_utf8(std::string(name_view) + ".lua");
  std::error_code ec;
  bool removed = false;
  bool failed = false;
  const auto missing = [](const std::error_code &error) {
    return error == std::errc::no_such_file_or_directory ||
           error == std::errc::not_a_directory;
  };
  if (std::filesystem::is_directory(dir_path, ec) && !ec) {
    std::error_code rm_ec;
    std::filesystem::remove_all(dir_path, rm_ec);
    if (rm_ec) {
      result.error = "cannot remove '" + platform::path_to_utf8(dir_path) +
                     "': " + rm_ec.message();
      failed = true;
    } else {
      removed = true;
    }
  } else if (ec && !missing(ec)) {
    result.error = "cannot inspect '" + platform::path_to_utf8(dir_path) +
                   "': " + ec.message();
    failed = true;
  }
  ec.clear();
  if (std::filesystem::is_regular_file(file_path, ec) && !ec) {
    std::error_code rm_ec;
    std::filesystem::remove(file_path, rm_ec);
    if (rm_ec) {
      result.error = "cannot remove '" + platform::path_to_utf8(file_path) +
                     "': " + rm_ec.message();
      failed = true;
    } else {
      removed = true;
    }
  } else if (ec && !missing(ec)) {
    result.error = "cannot inspect '" + platform::path_to_utf8(file_path) +
                   "': " + ec.message();
    failed = true;
  }
  result.removed = removed;
  result.failed = failed;
  return result;
}

} // namespace otter::script
