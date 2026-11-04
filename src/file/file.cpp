#include "file/file.h"

#include <filesystem>
#include <fstream>
#include <stdexcept>

#ifdef _WIN32
#include <io.h> // _commit
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace otter::file {

// Atomic write: content lands in `path + ".tmp"` first, then renames
// over `path`. A crash mid-write leaves either the whole old file or the
// whole new one — never a truncated mix (same directory, so rename never
// crosses a filesystem boundary).
void write_atomic(const std::string &path, std::string_view content) {
  const std::string tmp = path + ".tmp";
#ifndef _WIN32
  // POSIX: fd-based so the tmp file can be fsync'd before the rename and
  // the directory after it; on any failure the tmp file never survives.
  struct stat st{};
  const bool had_target = ::stat(path.c_str(), &st) == 0;
  int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (fd < 0)
    throw std::runtime_error("cannot write '" + tmp + "'");
  bool fd_open = true;
  try {
    std::size_t done = 0;
    while (done < content.size()) {
      const ssize_t n =
          ::write(fd, content.data() + done, content.size() - done);
      if (n <= 0)
        throw std::runtime_error("write error '" + tmp + "'");
      done += static_cast<std::size_t>(n);
    }
    // keep the original file's permissions across the rename
    if (had_target && ::fchmod(fd, st.st_mode & 07777) != 0)
      throw std::runtime_error("cannot chmod '" + tmp + "'");
    if (::fsync(fd) != 0)
      throw std::runtime_error("cannot sync '" + tmp + "'");
    fd_open = false; // close() may report EINTR yet still drop the fd
    ::close(fd);
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec)
      throw std::runtime_error("cannot rename '" + tmp + "' to '" + path +
                               "': " + ec.message());
    // the rename itself is only durable once the directory entry is synced;
    // directory fsync is unsupported on some platforms — best effort
    const auto dir = std::filesystem::path(path).parent_path();
    const int dfd = ::open(dir.empty() ? "." : dir.c_str(), O_RDONLY);
    if (dfd >= 0) {
      ::fsync(dfd);
      ::close(dfd);
    }
  } catch (...) {
    if (fd_open)
      ::close(fd);
    ::unlink(tmp.c_str());
    throw;
  }
#else
  // Windows: write the temp through a CRT stream so _commit can push the
  // bytes to stable storage before the rename. Without it a power cut can
  // keep the rename and lose the file data. Unicode paths need _wfopen.
  std::FILE *out = ::_wfopen(std::filesystem::path(tmp).c_str(), L"wb");
  if (out == nullptr)
    throw std::runtime_error("cannot write '" + tmp + "'");
  bool ok = std::fwrite(content.data(), 1, content.size(), out) ==
            content.size();
  ok = std::fflush(out) == 0 && ok;
  ok = ::_commit(::_fileno(out)) == 0 && ok;
  ok = std::fclose(out) == 0 && ok;
  std::error_code ec;
  if (!ok) {
    std::filesystem::remove(tmp, ec);
    throw std::runtime_error("write error '" + tmp + "'");
  }
  std::filesystem::rename(tmp, path, ec);
  if (ec) {
    std::filesystem::remove(tmp, ec);
    throw std::runtime_error("cannot rename '" + tmp + "' to '" + path +
                             "': " + ec.message());
  }
#endif
}

std::optional<std::string> read_all(const std::string &path) {
  std::error_code ec;
  const auto size = std::filesystem::file_size(path, ec);
  if (ec)
    return std::nullopt;
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return std::nullopt;
  std::string content(static_cast<std::size_t>(size), '\0');
  if (!content.empty())
    in.read(content.data(), static_cast<std::streamsize>(content.size()));
  if (in.bad() || static_cast<std::size_t>(in.gcount()) != content.size())
    return std::nullopt;
  return content;
}

bool sync_stream(std::FILE *stream) {
  if (stream == nullptr || std::fflush(stream) != 0)
    return false;
#ifdef _WIN32
  return ::_commit(::_fileno(stream)) == 0;
#else
  return ::fsync(::fileno(stream)) == 0;
#endif
}

std::string File_session::load(const std::string &path) {
  auto content = read_all(path);
  if (!content)
    throw std::runtime_error("cannot open '" + path + "'");
  path_ = path;
  return std::move(*content);
}

void File_session::save(std::string_view content) {
  if (path_.empty())
    throw std::runtime_error("no file path; use save_as");
  write_atomic(path_, content);
}

void File_session::save_as(const std::string &path, std::string_view content) {
  write_atomic(path, content);
  path_ = path; // adopted only after a successful write
}

std::string File_session::display_name() const {
  if (path_.empty())
    return "Untitled";
  const auto pos = path_.find_last_of("/\\"); // both separators, portable
  return pos == std::string::npos ? path_ : path_.substr(pos + 1);
}

} // namespace otter::file
