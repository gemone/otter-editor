// One navigation-history point. `line` and `character` use LSP's
// zero-based coordinates (character in UTF-16 units), so a point can be
// handed to a jump without a byte-offset round trip; the document may have
// changed since the point was recorded, and line/character survives edits
// better than a raw offset.
//
// Navigation history is the only linear history with a cursor: back() and
// forward() walk it like a jump list (Helix's C-o/C-i).

#pragma once

#include <cstdint>
#include <string>

namespace otter::history {

struct NavEntry {
  std::string path;
  std::uint32_t line = 0;
  std::uint32_t character = 0;

  bool operator==(const NavEntry &) const = default;
};

} // namespace otter::history
