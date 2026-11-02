// UTF-8 <-> UTF-16 conversion for the win32 W-API surface. Windows-only:
// included from win32 implementation files only (the interface headers
// stay clean — business code sees UTF-8 std::string/std::filesystem::path
// everywhere, per the platform document's encoding rules).

#pragma once

#ifndef _WIN32
#error "win32_string.h is Windows-only"
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <string>
#include <string_view>

namespace otter::platform {

inline std::wstring utf8_to_utf16(std::string_view utf8) {
  if (utf8.empty())
    return {};
  const auto bytes = static_cast<int>(utf8.size());
  const int chars =
      ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), bytes, nullptr, 0);
  std::wstring out(static_cast<std::size_t>(chars), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), bytes, out.data(), chars);
  return out;
}

inline std::string utf16_to_utf8(std::wstring_view utf16) {
  if (utf16.empty())
    return {};
  const auto chars = static_cast<int>(utf16.size());
  const int bytes = ::WideCharToMultiByte(CP_UTF8, 0, utf16.data(), chars,
                                          nullptr, 0, nullptr, nullptr);
  std::string out(static_cast<std::size_t>(bytes), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, utf16.data(), chars, out.data(), bytes,
                        nullptr, nullptr);
  return out;
}

} // namespace otter::platform
