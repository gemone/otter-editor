// POSIX read-only mapping: open + fstat + mmap(MAP_PRIVATE). The mapped
// pages are file-backed and become resident only when touched, so opening
// a huge file stays O(1) in time and memory.

#include "platform/mmap.h"

#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace otter::platform {

Mapped_file::~Mapped_file() { release(); }

void Mapped_file::release() noexcept {
  if (base_ != nullptr && size_ != 0)
    ::munmap(base_, static_cast<std::size_t>(size_));
  if (file_ >= 0)
    ::close(static_cast<int>(file_));
  file_ = -1;
  mapping_ = -1;
  base_ = nullptr;
  size_ = 0;
}

Result<Mapped_file> Mapped_file::open(const std::string &path) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return std::unexpected(Error{Error_code::io, path, errno});

  struct stat st{};
  if (::fstat(fd, &st) != 0) {
    const int err = errno;
    ::close(fd);
    return std::unexpected(Error{Error_code::io, path, err});
  }
  if (st.st_size < 0) {
    ::close(fd);
    return std::unexpected(Error{Error_code::io, path, 0, "negative size"});
  }

  Mapped_file out;
  out.file_ = fd;
  out.size_ = static_cast<std::uint64_t>(st.st_size);
  if (out.size_ != 0) {
    void *mapped = ::mmap(nullptr, static_cast<std::size_t>(out.size_),
                          PROT_READ, MAP_PRIVATE, fd, 0);
    if (mapped == MAP_FAILED) {
      const int err = errno;
      ::close(fd);
      return std::unexpected(Error{Error_code::io, path, err});
    }
    out.base_ = mapped;
  }
  return out;
}

void Mapped_file::drop_cache(std::uint64_t offset, std::uint64_t length) const {
  if (base_ == nullptr || size_ == 0 || length == 0 || offset >= size_)
    return;
  const long page = ::sysconf(_SC_PAGESIZE);
  if (page <= 0)
    return;
  const auto page_size = static_cast<std::uint64_t>(page);
  const std::uint64_t start = offset & ~(page_size - 1);
  const std::uint64_t end = std::min<std::uint64_t>(size_, offset + length);
  if (end <= start)
    return;
  // MADV_DONTNEED on a private file mapping drops the resident pages; a
  // later read faults them back from the file/page cache. Darwin only
  // deactivates on DONTNEED — FREE_REUSABLE is what actually shrinks RSS.
#if defined(__APPLE__)
  (void)::madvise(static_cast<char *>(base_) + start,
                  static_cast<std::size_t>(end - start), MADV_FREE_REUSABLE);
#else
  (void)::madvise(static_cast<char *>(base_) + start,
                  static_cast<std::size_t>(end - start), MADV_DONTNEED);
#endif
}

} // namespace otter::platform
