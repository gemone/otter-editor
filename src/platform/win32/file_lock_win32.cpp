// Windows file lock: a one-byte LockFileEx range on a handle opened with
// full sharing. Sharing matters — crash snapshots and backup tools copy
// the journal while it is live, and save-as renames the open directory.
// A read-only handle may take the lock; the range is exclusive anyway.

#include "platform/file_lock.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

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
  const HANDLE handle =
      ::CreateFileW(path.c_str(), GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE)
    return std::unexpected(Error{Error_code::lock_unavailable, path,
                                 static_cast<int>(::GetLastError())});
  OVERLAPPED overlapped{};
  const DWORD flags =
      LOCKFILE_FAIL_IMMEDIATELY |
      (mode == Lock_mode::exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0);
  if (::LockFileEx(handle, flags, 0, 1, 0, &overlapped) == 0) {
    const DWORD err = ::GetLastError();
    ::CloseHandle(handle);
    return std::unexpected(Error{err == ERROR_LOCK_VIOLATION
                                     ? Error_code::lock_busy
                                     : Error_code::lock_unavailable,
                                 path, static_cast<int>(err)});
  }
  handle_ = reinterpret_cast<std::intptr_t>(handle);
  return {};
}

void File_lock::release() {
  if (handle_ == k_none)
    return;
  const HANDLE handle = reinterpret_cast<HANDLE>(handle_);
  OVERLAPPED overlapped{};
  ::UnlockFileEx(handle, 0, 1, 0, &overlapped);
  ::CloseHandle(handle);
  handle_ = k_none;
}

} // namespace otter::platform
