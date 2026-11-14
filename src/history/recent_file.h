// One entry of the recent-files list. Equality is by path (a second open
// moves the path to the end instead of adding a duplicate row); the
// timestamp is informational and refreshed on every touch.

#pragma once

#include <cstdint>
#include <string>

namespace otter::history {

struct RecentFile {
  std::string path;
  std::int64_t last_opened_unix = 0;

  bool operator==(const RecentFile &other) const { return path == other.path; }
};

} // namespace otter::history
