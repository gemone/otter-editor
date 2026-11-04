// Where a file's undo journal lives: <data_dir>/undo/<sha256 of the
// canonical absolute path>. The path hash keeps directory names short and
// stable across working-directory changes.

#pragma once

#include <string>
#include <string_view>

namespace otter::history {

// Empty when the platform has no usable data directory (callers then run
// the journal in memory only).
std::string undo_dir_for(std::string_view file_path);

} // namespace otter::history
