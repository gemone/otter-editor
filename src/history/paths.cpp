#include "history/paths.h"

#include <filesystem>

#include "history/sha256.h"
#include "platform/config.h"

namespace otter::history {

std::string hashed_key_path(const std::filesystem::path &base,
                            std::string_view leaf, std::string_view key,
                            std::string_view suffix) {
  if (base.empty())
    return {};
  const auto canonical = platform::canon_or_same(std::filesystem::path(key));
  std::string name = sha256_hex(canonical.string());
  name.append(suffix);
  return (base / std::filesystem::path(leaf) / name).string();
}

std::string undo_dir_for(std::string_view file_path) {
  return hashed_key_path(platform::data_dir(), "undo", file_path);
}

} // namespace otter::history
