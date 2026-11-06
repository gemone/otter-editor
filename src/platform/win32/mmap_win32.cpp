// Windows read-only mapping: CreateFileW with full sharing + a read-only
// section + MapViewOfFile. FILE_SHARE_DELETE matters: the editor renames
// the mapped file aside when it saves.

#include "platform/mmap.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <string>

#include "platform/win32/win32_string.h"

namespace otter::platform {

Mapped_file::~Mapped_file() { release(); }

void Mapped_file::release() noexcept {
  if (base_ != nullptr)
    ::UnmapViewOfFile(base_);
  if (mapping_ != -1)
    ::CloseHandle(reinterpret_cast<HANDLE>(mapping_));
  if (file_ != -1)
    ::CloseHandle(reinterpret_cast<HANDLE>(file_));
  file_ = -1;
  mapping_ = -1;
  base_ = nullptr;
  size_ = 0;
}

Result<Mapped_file> Mapped_file::open(const std::string &path) {
  const std::wstring wide = utf8_to_utf16(path);
  const HANDLE file =
      ::CreateFileW(wide.c_str(), GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE)
    return std::unexpected(
        Error{Error_code::io, path, static_cast<int>(::GetLastError())});

  LARGE_INTEGER size{};
  if (::GetFileSizeEx(file, &size) == 0) {
    const int err = static_cast<int>(::GetLastError());
    ::CloseHandle(file);
    return std::unexpected(Error{Error_code::io, path, err});
  }

  Mapped_file out;
  out.file_ = reinterpret_cast<std::intptr_t>(file);
  out.size_ = static_cast<std::uint64_t>(size.QuadPart);
  if (out.size_ != 0) {
    // A zero-length file cannot be mapped; size_ == 0 already says empty.
    const HANDLE section =
        ::CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (section == nullptr) {
      const int err = static_cast<int>(::GetLastError());
      ::CloseHandle(file);
      return std::unexpected(Error{Error_code::io, path, err});
    }
    void *mapped = ::MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0);
    if (mapped == nullptr) {
      const int err = static_cast<int>(::GetLastError());
      ::CloseHandle(section);
      ::CloseHandle(file);
      return std::unexpected(Error{Error_code::io, path, err});
    }
    out.mapping_ = reinterpret_cast<std::intptr_t>(section);
    out.base_ = mapped;
  }
  return out;
}

void Mapped_file::drop_cache(std::uint64_t, std::uint64_t) const {
  // Read-only file sections have no per-range discard; the working set is
  // trimmed by the OS under pressure. Kept as a no-op so callers need no
  // platform branch.
}

} // namespace otter::platform
