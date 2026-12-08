#include "platform/path.h"

#include <system_error>

namespace otter::platform {

std::filesystem::path long_path(const std::filesystem::path &path) {
  return path; // POSIX has no MAX_PATH equivalent
}

std::filesystem::path normalize_for_comparison(
    const std::filesystem::path &path) {
  std::error_code ec;
  const std::filesystem::path canonical =
      std::filesystem::weakly_canonical(path, ec);
  // A missing tail stays lexical; that matches how the app records paths it
  // is about to create.
  return ec ? path.lexically_normal() : canonical;
}

} // namespace otter::platform
