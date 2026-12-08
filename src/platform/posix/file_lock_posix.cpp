// POSIX file lock: flock(2) on an open descriptor. Closing the descriptor
// drops the lock; the descriptor stays open for the lock's lifetime.

#include "platform/file_lock.h"

#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace otter::platform {

File_lock::~File_lock() { release(); }

File_lock::File_lock(File_lock &&other) noexcept : handle_(other.handle_) {
  other.handle_ = k_none;
}

File_lock &File_lock::operator=(File_lock &&other) noexcept {
  if (this != &other) {
    release();
    handle_ = other.handle_;
    other.handle_ = k_none;
  }
  return *this;
}

Result<void> File_lock::try_acquire(const std::filesystem::path &path,
                                    Lock_mode mode) {
  release();
  const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (fd < 0)
    return std::unexpected(Error{Error_code::lock_unavailable, path, errno});
  const int operation =
      (mode == Lock_mode::exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB;
  if (::flock(fd, operation) != 0) {
    const int err = errno;
    ::close(fd);
    if (err == EWOULDBLOCK || err == EAGAIN)
      return std::unexpected(Error{Error_code::lock_busy, path, 0, "held"});
    return std::unexpected(Error{Error_code::lock_unavailable, path, err});
  }
  handle_ = fd;
  return {};
}

void File_lock::release() {
  if (handle_ == k_none)
    return;
  ::close(static_cast<int>(handle_));
  handle_ = k_none;
}

} // namespace otter::platform
