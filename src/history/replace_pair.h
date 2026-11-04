// A find/replace pair remembered across sessions.

#pragma once

#include <string>

namespace otter::history {

struct Replace_pair {
  std::string find;
  std::string replace;

  bool operator==(const Replace_pair &) const = default;
};

} // namespace otter::history
