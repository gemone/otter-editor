#include "history/paths.h"

#include <filesystem>

#include "history/sha256.h"
#include "platform/config.h"

namespace otter::history {

std::string undo_dir_for(std::string_view file_path) {
  const std::filesystem::path base = platform::data_dir();
  if (base.empty())
    return {};
  std::error_code ec;
  std::filesystem::path absolute =
      std::filesystem::absolute(std::filesystem::path(file_path), ec);
  if (ec)
    absolute = std::filesystem::path(file_path);
  const auto canonical = platform::canon_or_same(absolute);
  return (base / "undo" / sha256_hex(canonical.string())).string();
}

} // namespace otter::history
