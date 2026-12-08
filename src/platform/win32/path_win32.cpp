#include "platform/path.h"

#include <cwctype>
#include <string>
#include <system_error>

namespace otter::platform {

std::filesystem::path long_path(const std::filesystem::path &path) {
  const std::wstring text = path.wstring();
  if (text.size() < 4)
    return path;
  if (text.rfind(L"\\\\?\\", 0) == 0)
    return path; // already prefixed
  if (text.rfind(L"\\\\", 0) == 0) {
    // UNC: \\server\share -> \\?\UNC\server\share
    return std::filesystem::path(L"\\\\?\\UNC\\" + text.substr(2));
  }
  return std::filesystem::path(L"\\\\?\\" + text);
}

std::filesystem::path normalize_for_comparison(
    const std::filesystem::path &path) {
  std::error_code ec;
  const std::filesystem::path canonical =
      std::filesystem::weakly_canonical(path, ec);
  std::wstring text = (ec ? path.lexically_normal() : canonical).wstring();
  for (wchar_t &ch : text)
    ch = static_cast<wchar_t>(::towlower(ch));
  return std::filesystem::path(std::move(text));
}

} // namespace otter::platform
