// A read-only view of a file's bytes backed by the OS mapping. Nothing is
// copied into the process and nothing is resident until touched: the
// mapping is the streaming Rope's Level 0 source.
//
// The file stays alive through the mapping even after it is replaced on
// disk (POSIX keeps the old inode; Windows keeps the section's file), so
// a document can keep reading its base bytes across an atomic save.

#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>

#include "platform/config.h"

namespace otter::platform {

class Mapped_file {
public:
  // Read the file's size and map it read-only. An empty file maps nothing
  // (both mmap and CreateFileMapping reject zero-length mappings).
  [[nodiscard]] static Result<Mapped_file> open(const std::string &path);

  ~Mapped_file();

  Mapped_file(Mapped_file &&other) noexcept
      : file_(other.file_), mapping_(other.mapping_), base_(other.base_),
        size_(other.size_) {
    other.file_ = -1;
    other.mapping_ = -1;
    other.base_ = nullptr;
    other.size_ = 0;
  }
  Mapped_file &operator=(Mapped_file &&other) noexcept {
    if (this != &other) {
      release();
      file_ = other.file_;
      mapping_ = other.mapping_;
      base_ = other.base_;
      size_ = other.size_;
      other.file_ = -1;
      other.mapping_ = -1;
      other.base_ = nullptr;
      other.size_ = 0;
    }
    return *this;
  }

  Mapped_file(const Mapped_file &) = delete;
  Mapped_file &operator=(const Mapped_file &) = delete;

  std::uint64_t size() const { return size_; }

  // A view of [offset, offset + length), clamped to the file end. A
  // zero-length or out-of-range request yields an empty view.
  std::string_view view(std::uint64_t offset, std::uint64_t length) const {
    if (offset >= size_)
      return {};
    const std::uint64_t n = std::min<std::uint64_t>(length, size_ - offset);
    return std::string_view(static_cast<const char *>(base_) + offset,
                            static_cast<std::size_t>(n));
  }

  // Drop resident pages of [offset, offset + length). POSIX calls
  // madvise(DONTNEED); Windows has no equivalent for read-only file
  // sections, so it is a no-op there. Used by the background line scan and
  // streaming save to bound RSS on huge files.
  void drop_cache(std::uint64_t offset, std::uint64_t length) const;

private:
  Mapped_file() = default;
  void release() noexcept;

  std::intptr_t file_ = -1;    // fd / HANDLE
  std::intptr_t mapping_ = -1; // Windows section HANDLE (unused on POSIX)
  void *base_ = nullptr;
  std::uint64_t size_ = 0;
};

} // namespace otter::platform
