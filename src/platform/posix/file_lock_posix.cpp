// POSIX file lock: flock(2) on an open descriptor. Closing the descriptor
// drops the lock; the descriptor stays open for the lock's lifetime.

#include "platform/file_lock.h"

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

bool File_lock::try_acquire(const std::filesystem::path &path) {
  release();
  const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (fd < 0)
    return false;
  if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
    ::close(fd);
    return false;
  }
  handle_ = fd;
  return true;
}

void File_lock::release() {
  if (handle_ == k_none)
    return;
  ::close(static_cast<int>(handle_));
  handle_ = k_none;
}

} // namespace otter::platform
