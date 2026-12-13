#include "history/paths.h"

#include <filesystem>

#include "history/sha256.h"
#include "platform/config.h"
#include "platform/path.h"

namespace otter::history {

std::string hashed_key_path(const std::filesystem::path &base,
                            std::string_view leaf, std::string_view key,
                            std::string_view suffix) {
  if (base.empty())
    return {};
  const auto canonical =
      platform::canon_or_same(platform::path_from_utf8(key));
  std::string name = sha256_hex(platform::path_to_utf8(canonical));
  name.append(suffix);
  return platform::path_to_utf8(base / platform::path_from_utf8(leaf) / name);
}

std::string undo_dir_for(std::string_view file_path) {
  return hashed_key_path(platform::data_dir(), "undo", file_path);
}

} // namespace otter::history
