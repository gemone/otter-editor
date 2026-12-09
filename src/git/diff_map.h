// Maps a line anchor between the two sides of one file's unified diff (the
// diff split view's scroll synchronization). Pure arithmetic over the parsed
// model: no I/O, no App, no editor types.
#pragma once

#include "git/patch.h"

#include <cstdint>

namespace otter::git {

// Maps a 1-based `line` on one side of `diff` to the other side (old -> new
// when `from_old`, new -> old otherwise). Unchanged regions shift by the
// cumulative hunk delta; inside a hunk the body walk pairs context lines
// 1:1, a deleted old line maps to the new position current at its run, and
// an added new line maps to the old position current at its run. The result
// is clamped to [1, target_line_count] (pass 1 for an empty side). A
// metadata-only diff (no hunks) maps by identity.
std::int64_t map_line(const File_diff &diff, bool from_old, std::int64_t line,
                      std::int64_t target_line_count);

} // namespace otter::git
