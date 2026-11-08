// POSIX dynamic loading: dlopen/dlsym/dlclose (dlopen has an internal
// refcount, so a replace-open and a held-open coexist safely).

#include "platform/dynamic_library.h"

#include <dlfcn.h>

namespace otter::platform {

namespace {

Error load_error(const std::string &detail) {
  return Error{Error_code::library, {}, 0, detail};
}

} // namespace

Dynamic_library::~Dynamic_library() { close(); }

Result<void> Dynamic_library::open(const std::filesystem::path &path) {
  // A replace-open: the old handle goes first so a failing open cannot
  // leave two handles behind.
  close();
  handle_ = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (handle_ == nullptr) {
    const char *reason = ::dlerror();
    return std::unexpected(
        load_error(reason != nullptr ? std::string(reason) : "dlopen failed"));
  }
  return {};
}

void *Dynamic_library::symbol(std::string_view name) const {
  if (handle_ == nullptr)
    return nullptr;
  // dlsym takes a NUL-terminated name; a dangling-free copy for the call.
  const std::string nul(name);
  return ::dlsym(handle_, nul.c_str());
}

void Dynamic_library::close() {
  if (handle_ != nullptr) {
    ::dlclose(handle_);
    handle_ = nullptr;
    (void)::dlerror(); // the dlclose error state is deliberately ignored
  }
}

} // namespace otter::platform