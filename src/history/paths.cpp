#include "history/paths.h"

#include <filesystem>

#include "history/sha256.h"
#include "platform/config.h"

namespace otter::history {

std::string undo_dir_for(std::string_view file_path) {
  const std::filesystem::path base = platform::data_dir();
  if (base.empty())
    return {};
  const auto canonical =
      platform::canon_or_same(std::filesystem::path(file_path));
  return (base / "undo" / sha256_hex(canonical.string())).string();
}

} // namespace otter::history
