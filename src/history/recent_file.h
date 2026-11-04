// A member of the recent-files list: identity is the path (opening the
// same file again updates its timestamp instead of adding a duplicate).

#pragma once

#include <cstdint>
#include <string>

namespace otter::history {

struct Recent_file {
  std::string path;
  std::int64_t last_opened_unix = 0;

  bool operator==(const Recent_file &other) const { return path == other.path; }
};

} // namespace otter::history
