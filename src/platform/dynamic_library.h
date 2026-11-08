// A loaded shared library with reference-counting RAII (dlclose /
// FreeLibrary on destruction). The runtime grammar path (spec §2) uses it
// to hold tree-sitter language modules open for the process lifetime — a
// parser keeps pointers into its grammar, so the library must never be
// unloaded under a live engine.
//
// One implementation per platform (posix/ and win32/), chosen at build
// time; business code sees only this header.

#pragma once

#include "platform/config.h"

#include <filesystem>
#include <string_view>

namespace otter::platform {

class Dynamic_library {
public:
  Dynamic_library() = default;
  ~Dynamic_library();

  Dynamic_library(const Dynamic_library &) = delete;
  Dynamic_library &operator=(const Dynamic_library &) = delete;

  Dynamic_library(Dynamic_library &&other) noexcept : handle_(other.handle_) {
    other.handle_ = nullptr;
  }
  Dynamic_library &operator=(Dynamic_library &&other) noexcept {
    if (this != &other) {
      close();
      handle_ = other.handle_;
      other.handle_ = nullptr;
    }
    return *this;
  }

  // Loads the library (dlopen RTLD_NOW|RTLD_LOCAL / LoadLibraryW, so the
  // entry points are resolved up front and the loaded library's symbols
  // stay private). A previously open library is released first — an open
  // over an open handle is a replace. An error carries the OS text.
  [[nodiscard]] Result<void> open(const std::filesystem::path &path);

  // An exported symbol, nullptr when missing. The view is valid for the
  // call only, as with dlsym/GetProcAddress.
  void *symbol(std::string_view name) const;

  // Releases the handle; a no-op on an empty object.
  void close();

  explicit operator bool() const { return handle_ != nullptr; }

private:
  void *handle_ = nullptr; // void* from dlopen / HMODULE on Windows
};

} // namespace otter::platform
