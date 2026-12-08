#include "platform/file.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace otter::platform {

std::unique_ptr<File> File::open(const std::filesystem::path &path, Mode mode,
                                 Share share) {
  (void)share; // POSIX: no share locks; an open file can always be renamed.
  int flags = O_RDONLY;
  switch (mode) {
  case Mode::read:
    flags = O_RDONLY;
    break;
  case Mode::write:
    flags = O_WRONLY | O_CREAT | O_TRUNC;
    break;
  case Mode::append:
    flags = O_WRONLY | O_CREAT | O_APPEND;
    break;
  case Mode::read_write:
    flags = O_RDWR;
    break;
  }
  const int fd = ::open(path.c_str(), flags, 0644);
  if (fd < 0)
    return nullptr;
  std::unique_ptr<File> file(new File());
  file->handle_ = fd;
  return file;
}

File::~File() { close(); }

std::size_t File::read(void *buffer, std::size_t length) {
  if (handle_ < 0)
    return 0;
  const ssize_t got = ::read(static_cast<int>(handle_), buffer, length);
  return got > 0 ? static_cast<std::size_t>(got) : 0;
}

std::size_t File::write(const void *buffer, std::size_t length) {
  if (handle_ < 0)
    return 0;
  const ssize_t put = ::write(static_cast<int>(handle_), buffer, length);
  return put > 0 ? static_cast<std::size_t>(put) : 0;
}

std::size_t File::pread(void *buffer, std::size_t length,
                        std::uint64_t offset) {
  if (handle_ < 0)
    return 0;
  const ssize_t got = ::pread(static_cast<int>(handle_), buffer, length,
                              static_cast<off_t>(offset));
  return got > 0 ? static_cast<std::size_t>(got) : 0;
}

std::size_t File::pwrite(const void *buffer, std::size_t length,
                         std::uint64_t offset) {
  if (handle_ < 0)
    return 0;
  const ssize_t put = ::pwrite(static_cast<int>(handle_), buffer, length,
                               static_cast<off_t>(offset));
  return put > 0 ? static_cast<std::size_t>(put) : 0;
}

void File::sync() {
  if (handle_ >= 0)
    ::fsync(static_cast<int>(handle_));
}

void File::close() {
  if (handle_ >= 0) {
    ::close(static_cast<int>(handle_));
    handle_ = -1;
  }
}

bool File::valid() const { return handle_ >= 0; }

std::uint64_t File::size() const {
  if (handle_ < 0)
    return 0;
  struct stat st{};
  if (::fstat(static_cast<int>(handle_), &st) != 0 || st.st_size < 0)
    return 0;
  return static_cast<std::uint64_t>(st.st_size);
}

} // namespace otter::platform
