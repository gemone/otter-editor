// One navigation mark: where a jump landed. The file hash detects a
// changed file whose offsets no longer mean anything.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace otter::history {

struct Nav_entry {
  std::string path;
  std::size_t byte_offset = 0;
  std::size_t line = 0;
  std::size_t char_col = 0;
  std::uint64_t file_hash = 0;

  bool operator==(const Nav_entry &) const = default;
};

} // namespace otter::history
