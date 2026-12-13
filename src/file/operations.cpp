#include "file/operations.h"

#include <exception>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <utility>
#include "platform/path.h"

namespace otter::file {

namespace {

namespace fs = std::filesystem;

Error make_error(Error_code code, const std::string &path, int system_error = 0,
                 std::string detail = {}) {
  return {code, path, system_error, std::move(detail)};
}

Error from_ec(Error_code code, const std::string &path,
              const std::error_code &ec) {
  return make_error(code, path, ec.value(), ec.message());
}

// status() follows symlinks; symlink_status() sees the entry itself. The
// operations classify with symlink_status so a link to a directory is handled
// as the link it is (removable/copyable) rather than traversed.
fs::path to_path(const std::string &path) {
  return platform::path_from_utf8(path);
}

// Is any entry present at `path`? symlink_status, not exists: exists() follows
// links and calls a DANGLING symlink "absent", so a create would write through
// it and a rename would replace the link. Any non-not_found entry is taken.
// libstdc++ reports ENOENT through `ec` even though a missing entry is not an
// error for these operations, so not_found wins over `ec` here.
bool entry_present(const fs::path &path, std::error_code &ec) {
  const fs::file_status status = fs::symlink_status(path, ec);
  if (status.type() == fs::file_type::not_found) {
    ec.clear();
    return false;
  }
  return !ec;
}

} // namespace

Result<void> create_file(const std::string &path) {
  if (path.empty())
    return std::unexpected(make_error(Error_code::invalid_path, path));
  try {
    const fs::path target = to_path(path);
    std::error_code ec;
    if (entry_present(target, ec))
      return std::unexpected(make_error(Error_code::already_exists, path));
    if (ec)
      return std::unexpected(from_ec(Error_code::create_failed, path, ec));
    // "Refuses to overwrite" is already decided above; an empty file is all
    // a new buffer needs (the editor writes content on save).
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    if (!out)
      return std::unexpected(make_error(Error_code::create_failed, path, 0,
                                        "cannot open for writing"));
    out.close();
    if (!out)
      return std::unexpected(
          make_error(Error_code::create_failed, path, 0, "write failed"));
    return {};
  } catch (const std::exception &e) {
    return std::unexpected(
        make_error(Error_code::create_failed, path, 0, e.what()));
  }
}

Result<void> create_directory(const std::string &path) {
  if (path.empty())
    return std::unexpected(make_error(Error_code::invalid_path, path));
  try {
    const fs::path target = to_path(path);
    std::error_code ec;
    if (entry_present(target, ec))
      return std::unexpected(make_error(Error_code::already_exists, path));
    if (ec)
      return std::unexpected(from_ec(Error_code::create_failed, path, ec));
    // create_directory (not create_directories): a missing parent is a
    // create_failed the user can act on, not a silently created chain.
    if (!fs::create_directory(target, ec)) {
      if (ec)
        return std::unexpected(from_ec(Error_code::create_failed, path, ec));
      return std::unexpected(make_error(Error_code::already_exists, path));
    }
    return {};
  } catch (const std::exception &e) {
    return std::unexpected(
        make_error(Error_code::create_failed, path, 0, e.what()));
  }
}

Result<void> rename(const std::string &old_path, const std::string &new_path) {
  if (old_path.empty() || new_path.empty())
    return std::unexpected(make_error(Error_code::invalid_path,
                                      old_path.empty() ? old_path : new_path));
  try {
    const fs::path from = to_path(old_path);
    const fs::path to = to_path(new_path);
    std::error_code ec;
    const fs::file_status source = fs::symlink_status(from, ec);
    if (source.type() == fs::file_type::not_found)
      return std::unexpected(make_error(Error_code::not_found, old_path));
    if (ec)
      return std::unexpected(from_ec(Error_code::rename_failed, old_path, ec));
    if (entry_present(to, ec))
      return std::unexpected(make_error(Error_code::already_exists, new_path));
    if (ec)
      return std::unexpected(from_ec(Error_code::rename_failed, new_path, ec));
    fs::rename(from, to, ec);
    if (ec)
      return std::unexpected(from_ec(Error_code::rename_failed, new_path, ec));
    return {};
  } catch (const std::exception &e) {
    return std::unexpected(
        make_error(Error_code::rename_failed, new_path, 0, e.what()));
  }
}

Result<void> remove_file(const std::string &path) {
  if (path.empty())
    return std::unexpected(make_error(Error_code::invalid_path, path));
  try {
    std::error_code ec;
    const fs::file_status status = fs::symlink_status(to_path(path), ec);
    if (ec || status.type() == fs::file_type::not_found)
      return std::unexpected(
          make_error(Error_code::not_found, path, ec.value(), ec.message()));
    if (status.type() == fs::file_type::directory)
      return std::unexpected(make_error(Error_code::not_a_file, path));
    if (!fs::remove(to_path(path), ec)) {
      if (ec)
        return std::unexpected(from_ec(Error_code::remove_failed, path, ec));
      return std::unexpected(make_error(Error_code::not_found, path));
    }
    return {};
  } catch (const std::exception &e) {
    return std::unexpected(
        make_error(Error_code::remove_failed, path, 0, e.what()));
  }
}

Result<void> remove_directory(const std::string &path) {
  if (path.empty())
    return std::unexpected(make_error(Error_code::invalid_path, path));
  try {
    const fs::path target = to_path(path);
    std::error_code ec;
    const fs::file_status status = fs::symlink_status(target, ec);
    if (ec || status.type() == fs::file_type::not_found)
      return std::unexpected(
          make_error(Error_code::not_found, path, ec.value(), ec.message()));
    if (status.type() != fs::file_type::directory)
      return std::unexpected(make_error(Error_code::not_a_directory, path));
    // Empty-only: probe the first entry instead of relying on remove() to
    // reject a populated directory, so the message is the same everywhere.
    fs::directory_iterator it(target, ec);
    if (ec)
      return std::unexpected(from_ec(Error_code::remove_failed, path, ec));
    if (it != fs::directory_iterator())
      return std::unexpected(make_error(Error_code::not_empty, path));
    if (!fs::remove(target, ec)) {
      if (ec)
        return std::unexpected(from_ec(Error_code::remove_failed, path, ec));
      return std::unexpected(make_error(Error_code::not_found, path));
    }
    return {};
  } catch (const std::exception &e) {
    return std::unexpected(
        make_error(Error_code::remove_failed, path, 0, e.what()));
  }
}

Result<void> copy_file(const std::string &source,
                       const std::string &destination) {
  if (source.empty() || destination.empty())
    return std::unexpected(make_error(Error_code::invalid_path,
                                      source.empty() ? source : destination));
  try {
    const fs::path from = to_path(source);
    const fs::path to = to_path(destination);
    std::error_code ec;
    const fs::file_status status = fs::symlink_status(from, ec);
    if (ec || status.type() == fs::file_type::not_found)
      return std::unexpected(
          make_error(Error_code::not_found, source, ec.value(), ec.message()));
    if (status.type() == fs::file_type::directory)
      return std::unexpected(make_error(Error_code::not_a_file, source, 0,
                                        "directories cannot be copied"));
    if (entry_present(to, ec))
      return std::unexpected(
          make_error(Error_code::already_exists, destination));
    if (ec)
      return std::unexpected(from_ec(Error_code::copy_failed, destination, ec));
    fs::copy_file(from, to, fs::copy_options::none, ec);
    if (ec)
      return std::unexpected(from_ec(Error_code::copy_failed, destination, ec));
    return {};
  } catch (const std::exception &e) {
    return std::unexpected(
        make_error(Error_code::copy_failed, destination, 0, e.what()));
  }
}

} // namespace otter::file
