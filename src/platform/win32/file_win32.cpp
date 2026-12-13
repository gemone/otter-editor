#include "platform/file.h"

#include "platform/path.h"
#include "platform/win32/win32_string.h"

namespace otter::platform {

namespace {

DWORD access_for(File::Mode mode) {
  switch (mode) {
  case File::Mode::read:
    return GENERIC_READ;
  case File::Mode::write:
    return GENERIC_WRITE;
  case File::Mode::append:
    return FILE_APPEND_DATA; // every write lands at the end
  case File::Mode::read_write:
    return GENERIC_READ | GENERIC_WRITE;
  }
  return 0;
}

DWORD share_for(File::Share share) {
  DWORD flags = 0;
  if (has_flag(share, File::Share::read))
    flags |= FILE_SHARE_READ;
  if (has_flag(share, File::Share::write))
    flags |= FILE_SHARE_WRITE;
  if (has_flag(share, File::Share::delete_))
    flags |= FILE_SHARE_DELETE;
  return flags;
}

DWORD disposition_for(File::Mode mode) {
  switch (mode) {
  case File::Mode::read:
  case File::Mode::read_write:
    return OPEN_EXISTING;
  case File::Mode::write:
    return CREATE_ALWAYS;
  case File::Mode::append:
    return OPEN_ALWAYS;
  }
  return OPEN_EXISTING;
}

HANDLE as_handle(std::intptr_t handle) {
  return reinterpret_cast<HANDLE>(handle);
}

} // namespace

std::unique_ptr<File> File::open(const std::filesystem::path &path, Mode mode,
                                 Share share) {
  const std::wstring wide = long_path(path).wstring();
  const HANDLE handle =
      ::CreateFileW(wide.c_str(), access_for(mode), share_for(share), nullptr,
                    disposition_for(mode), FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE)
    return nullptr;
  std::unique_ptr<File> file(new File());
  file->handle_ = reinterpret_cast<std::intptr_t>(handle);
  return file;
}

File::~File() { close(); }

std::size_t File::read(void *buffer, std::size_t length) {
  if (handle_ < 0)
    return 0;
  DWORD got = 0;
  if (!::ReadFile(as_handle(handle_), buffer, static_cast<DWORD>(length), &got,
                  nullptr))
    return 0;
  return got;
}

std::size_t File::write(const void *buffer, std::size_t length) {
  if (handle_ < 0)
    return 0;
  DWORD put = 0;
  if (!::WriteFile(as_handle(handle_), buffer, static_cast<DWORD>(length), &put,
                   nullptr))
    return 0;
  return put;
}

std::size_t File::pread(void *buffer, std::size_t length,
                        std::uint64_t offset) {
  if (handle_ < 0)
    return 0;
  // A synchronous handle ignores OVERLAPPED's offset (it reads at the file
  // pointer), so address the position the portable way: seek, read, restore.
  LARGE_INTEGER saved{};
  if (!::SetFilePointerEx(as_handle(handle_), {}, &saved, FILE_CURRENT))
    return 0;
  LARGE_INTEGER target{};
  target.QuadPart = static_cast<LONGLONG>(offset);
  if (!::SetFilePointerEx(as_handle(handle_), target, nullptr, FILE_BEGIN)) {
    ::SetFilePointerEx(as_handle(handle_), saved, nullptr, FILE_BEGIN);
    return 0;
  }
  const std::size_t got = read(buffer, length);
  ::SetFilePointerEx(as_handle(handle_), saved, nullptr, FILE_BEGIN);
  return got;
}

std::size_t File::pwrite(const void *buffer, std::size_t length,
                         std::uint64_t offset) {
  if (handle_ < 0)
    return 0;
  LARGE_INTEGER saved{};
  if (!::SetFilePointerEx(as_handle(handle_), {}, &saved, FILE_CURRENT))
    return 0;
  LARGE_INTEGER target{};
  target.QuadPart = static_cast<LONGLONG>(offset);
  if (!::SetFilePointerEx(as_handle(handle_), target, nullptr, FILE_BEGIN)) {
    ::SetFilePointerEx(as_handle(handle_), saved, nullptr, FILE_BEGIN);
    return 0;
  }
  const std::size_t put = write(buffer, length);
  ::SetFilePointerEx(as_handle(handle_), saved, nullptr, FILE_BEGIN);
  return put;
}

void File::sync() {
  if (handle_ >= 0)
    ::FlushFileBuffers(as_handle(handle_));
}

void File::close() {
  if (handle_ >= 0) {
    ::CloseHandle(as_handle(handle_));
    handle_ = -1;
  }
}

bool File::valid() const { return handle_ >= 0; }

std::uint64_t File::size() const {
  if (handle_ < 0)
    return 0;
  LARGE_INTEGER size{};
  if (!::GetFileSizeEx(as_handle(handle_), &size) || size.QuadPart < 0)
    return 0;
  return static_cast<std::uint64_t>(size.QuadPart);
}

} // namespace otter::platform
