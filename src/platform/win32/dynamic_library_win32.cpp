// Windows dynamic loading: LoadLibraryW / GetProcAddress / FreeLibrary.
// The path arrives as std::filesystem::path, whose native form is wchar_t
// on Windows — no conversion needed.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "platform/dynamic_library.h"

namespace otter::platform {

Dynamic_library::~Dynamic_library() { close(); }

Result<void> Dynamic_library::open(const std::filesystem::path &path) {
  // A replace-open: the old handle goes first so a failing open cannot
  // leave two handles behind.
  close();
  // HMODULE is a pointer type under STRICT (the SDK default): cast it
  // straight to void* — pointer-to-integer static_cast does not compile
  // under MSVC.
  handle_ = reinterpret_cast<void *>(::LoadLibraryW(path.c_str()));
  if (handle_ == nullptr)
    return std::unexpected(
        Error{Error_code::library, path, static_cast<int>(::GetLastError())});
  return {};
}

void *Dynamic_library::symbol(std::string_view name) const {
  if (handle_ == nullptr)
    return nullptr;
  const std::string nul(name);
  return reinterpret_cast<void *>(
      ::GetProcAddress(reinterpret_cast<HMODULE>(handle_), nul.c_str()));
}

void Dynamic_library::close() {
  if (handle_ != nullptr) {
    ::FreeLibrary(reinterpret_cast<HMODULE>(handle_));
    handle_ = nullptr;
  }
}

} // namespace otter::platform
