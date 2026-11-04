// A cross-process advisory lock on one file: the journal directory's
// single-writer guard. Acquire is non-blocking — a second instance backs
// off instead of interleaving WAL appends and manifest swaps.
//
// The lock file is created on demand and left in place on release:
// deleting it is a race (a new owner may be opening it at that moment).

#pragma once

#include <cstdint>
#include <filesystem>

namespace otter::platform {

class File_lock {
public:
  File_lock() = default;
  ~File_lock();
  File_lock(File_lock &&other) noexcept;
  File_lock &operator=(File_lock &&other) noexcept;
  File_lock(const File_lock &) = delete;
  File_lock &operator=(const File_lock &) = delete;

  // True when the lock is held by this object afterwards. False when
  // another owner holds it or the file cannot be opened or created.
  bool try_acquire(const std::filesystem::path &path);
  bool held() const { return handle_ != k_none; }
  void release();

private:
  static constexpr std::intptr_t k_none = -1;
  std::intptr_t handle_ = k_none; // file descriptor / HANDLE
};

} // namespace otter::platform
