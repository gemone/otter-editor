#include "file/file.h"

#include <filesystem>
#include <fstream>
#include <stdexcept>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace otter::file {

namespace {

// Atomic write: content lands in `path + ".tmp"` first, then renames
// over `path`. A crash mid-write leaves either the whole old file or the
// whole new one — never a truncated mix (same directory, so rename never
// crosses a filesystem boundary).
void write_file(const std::string &path, std::string_view content) {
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
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out)
      throw std::runtime_error("cannot write '" + tmp + "'");
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    if (!out)
      throw std::runtime_error("write error '" + tmp + "'");
  }
  std::error_code ec;
  std::filesystem::rename(tmp, path, ec);
  if (ec)
    throw std::runtime_error("cannot rename '" + tmp + "' to '" + path +
                             "': " + ec.message());
#endif
}

} // namespace

std::string File_session::load(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in)
    throw std::runtime_error("cannot open '" + path + "'");
  std::string content((std::istreambuf_iterator<char>(in)),
                      std::istreambuf_iterator<char>());
  if (in.bad())
    throw std::runtime_error("read error '" + path + "'");
  path_ = path;
  return content;
}

void File_session::save(std::string_view content) {
  if (path_.empty())
    throw std::runtime_error("no file path; use save_as");
  write_file(path_, content);
}

void File_session::save_as(const std::string &path, std::string_view content) {
  write_file(path, content);
  path_ = path; // adopted only after a successful write
}

std::string File_session::display_name() const {
  if (path_.empty())
    return "Untitled";
  const auto pos = path_.find_last_of("/\\"); // both separators, portable
  return pos == std::string::npos ? path_ : path_.substr(pos + 1);
}

} // namespace otter::file
