#include "file/file.h"

#include <cerrno>
#include <filesystem>
#include <fstream>
#include <system_error>

#ifdef _WIN32
#include <io.h> // _commit
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace otter::file {

namespace {

Error make_error(Error_code code, std::string path, int system_error = 0,
                 std::string detail = {}) {
  return {code, std::move(path), system_error, std::move(detail)};
}

const char *describe(Error_code code) {
  switch (code) {
  case Error_code::open_failed:
    return "cannot open";
  case Error_code::read_failed:
    return "cannot read";
  case Error_code::write_failed:
    return "cannot write";
  case Error_code::sync_failed:
    return "cannot sync";
  case Error_code::chmod_failed:
    return "cannot set permissions on";
  case Error_code::rename_failed:
    return "cannot rename";
  case Error_code::no_path:
    return "no file path";
  case Error_code::invalid_stream:
    return "invalid stream";
  }
  return "file error";
}

} // namespace

std::string message(const Error &error) {
  if (error.code == Error_code::no_path)
    return "no file path; use save_as";
  std::string out = describe(error.code);
  if (!error.path.empty())
    out += " '" + error.path + "'";
  if (error.system_error != 0)
    out += ": " + std::system_category().message(error.system_error);
  else if (!error.detail.empty())
    out += ": " + error.detail;
  return out;
}

// Atomic write: content lands in `path + ".tmp"` first, then renames
// over `path`. A crash mid-write leaves either the whole old file or the
// whole new one — never a truncated mix (same directory, so rename never
// crosses a filesystem boundary).
Result<void> write_atomic(const std::string &path, std::string_view content) {
  const std::string tmp = path + ".tmp";
#ifndef _WIN32
  // POSIX: fd-based so the tmp file can be fsync'd before the rename and
  // the directory after it; on any failure the tmp file never survives.
  struct stat st{};
  const bool had_target = ::stat(path.c_str(), &st) == 0;
  int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (fd < 0)
    return std::unexpected(make_error(Error_code::write_failed, tmp, errno));
  const auto fail = [&](Error_code code, int err) -> Result<void> {
    ::close(fd);
    ::unlink(tmp.c_str());
    return std::unexpected(make_error(code, tmp, err));
  };
  std::size_t done = 0;
  while (done < content.size()) {
    const ssize_t n = ::write(fd, content.data() + done, content.size() - done);
    if (n <= 0)
      return fail(Error_code::write_failed, errno);
    done += static_cast<std::size_t>(n);
  }
  // keep the original file's permissions across the rename
  if (had_target && ::fchmod(fd, st.st_mode & 07777) != 0)
    return fail(Error_code::chmod_failed, errno);
  if (::fsync(fd) != 0)
    return fail(Error_code::sync_failed, errno);
  const int close_fd = fd; // close() may report EINTR yet still drop the fd
  fd = -1;
  ::close(close_fd);
  std::error_code ec;
  std::filesystem::rename(tmp, path, ec);
  if (ec) {
    ::unlink(tmp.c_str());
    return std::unexpected(make_error(Error_code::rename_failed, path, 0,
                                      "from '" + tmp + "': " + ec.message()));
  }
  // the rename itself is only durable once the directory entry is synced;
  // directory fsync is unsupported on some platforms — best effort
  const auto dir = std::filesystem::path(path).parent_path();
  const int dfd = ::open(dir.empty() ? "." : dir.c_str(), O_RDONLY);
  if (dfd >= 0) {
    ::fsync(dfd);
    ::close(dfd);
  }
  return {};
#else
  // Windows: write the temp through a CRT stream so _commit can push the
  // bytes to stable storage before the rename. Without it a power cut can
  // keep the rename and lose the file data. Unicode paths need _wfopen.
  std::FILE *out = ::_wfopen(std::filesystem::path(tmp).c_str(), L"wb");
  if (out == nullptr)
    return std::unexpected(make_error(Error_code::write_failed, tmp, errno));
  Error_code code = Error_code::write_failed;
  int system_error = 0;
  bool ok =
      std::fwrite(content.data(), 1, content.size(), out) == content.size();
  if (!ok)
    system_error = errno;
  if (std::fflush(out) != 0) {
    ok = false;
    code = Error_code::sync_failed;
    system_error = errno;
  }
  if (::_commit(::_fileno(out)) != 0) {
    ok = false;
    code = Error_code::sync_failed;
    system_error = errno;
  }
  if (std::fclose(out) != 0) {
    ok = false;
    system_error = errno;
  }
  std::error_code ec;
  if (!ok) {
    std::filesystem::remove(tmp, ec);
    return std::unexpected(make_error(code, tmp, system_error));
  }
  std::filesystem::rename(tmp, path, ec);
  if (ec) {
    std::filesystem::remove(tmp, ec);
    return std::unexpected(make_error(Error_code::rename_failed, path, 0,
                                      "from '" + tmp + "': " + ec.message()));
  }
  return {};
#endif
}

Result<std::string> read_all(const std::string &path) {
  std::error_code ec;
  const auto size = std::filesystem::file_size(path, ec);
  if (ec)
    return std::unexpected(
        make_error(Error_code::open_failed, path, 0, ec.message()));
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return std::unexpected(make_error(Error_code::open_failed, path, errno));
  std::string content(static_cast<std::size_t>(size), '\0');
  if (!content.empty())
    in.read(content.data(), static_cast<std::streamsize>(content.size()));
  if (in.bad() || static_cast<std::size_t>(in.gcount()) != content.size())
    return std::unexpected(
        make_error(Error_code::read_failed, path, errno, "short read"));
  return content;
}

Result<void> sync_stream(std::FILE *stream) {
  if (stream == nullptr)
    return std::unexpected(
        make_error(Error_code::invalid_stream, {}, 0, "null stream"));
  if (std::fflush(stream) != 0)
    return std::unexpected(
        make_error(Error_code::sync_failed, {}, errno, "fflush failed"));
#ifdef _WIN32
  if (::_commit(::_fileno(stream)) != 0)
#else
  if (::fsync(::fileno(stream)) != 0)
#endif
    return std::unexpected(
        make_error(Error_code::sync_failed, {}, errno, "fsync failed"));
  return {};
}

Result<std::string> File_session::load(const std::string &path) {
  auto content = read_all(path);
  if (!content)
    return std::unexpected(content.error());
  path_ = path;
  return std::move(*content);
}

Result<void> File_session::save(std::string_view content) {
  if (path_.empty())
    return std::unexpected(make_error(Error_code::no_path, {}));
  return write_atomic(path_, content);
}

Result<void> File_session::save_as(const std::string &path,
                                   std::string_view content) {
  auto written = write_atomic(path, content);
  if (!written)
    return written;
  path_ = path; // adopted only after a successful write
  return {};
}

std::string File_session::display_name() const {
  if (path_.empty())
    return "Untitled";
  const auto pos = path_.find_last_of("/\\"); // both separators, portable
  return pos == std::string::npos ? path_ : path_.substr(pos + 1);
}

} // namespace otter::file
