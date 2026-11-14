// One search/replace pair. Equality is the whole pair: repeating the same
// find with a different replacement is a new row; repeating both moves the
// existing row to the end.

#pragma once

#include <string>

namespace otter::history {

struct ReplacePair {
  std::string find;
  std::string replace;

  bool operator==(const ReplacePair &) const = default;
};

} // namespace otter::history
