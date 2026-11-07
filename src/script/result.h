// Script-layer result values: a failed file load carries the script
// error text plus a rollback note (the same two-part error the old
// otter::lua layer reported). Kept free of sol2 types so app.h can pass
// script::Result across its boundary without pulling Lua headers in.

#pragma once

#include <expected>
#include <string>

namespace otter::script {

struct Error {
  std::string detail;   // script / Lua error text
  std::string rollback; // non-empty when the rollback itself failed
};

template <class T> using Result = std::expected<T, Error>;

// One line per part; an empty rollback part renders alone.
std::string message(const Error &error);

} // namespace otter::script
