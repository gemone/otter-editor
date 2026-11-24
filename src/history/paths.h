// The hashed store paths: a store under the data/config dir keyed by the
// sha256 of the canonical absolute form of its subject (the undo journal's
// dir per file, the session file per workspace root). The hash keeps the
// directory names short and stable across working-directory changes, and
// one helper keeps the two stores' formula identical.

#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace otter::history {

// `base/leaf/<sha256 of the canonical absolute form of key><suffix>`; the
// empty path when `base` is empty (no usable directory — the caller then
// degrades, e.g. an in-memory journal or no session persisting).
std::string hashed_key_path(const std::filesystem::path &base,
                            std::string_view leaf, std::string_view key,
                            std::string_view suffix = {});

// Where a file's undo journal lives: <data_dir>/undo/<sha256 of the
// canonical absolute path>.
std::string undo_dir_for(std::string_view file_path);

} // namespace otter::history
