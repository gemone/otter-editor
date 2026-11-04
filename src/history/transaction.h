// One undoable user action: a list of primitive changes. A Change stores
// both sides of a replacement (del_text = what was there, ins_text = what
// replaced it), so the transaction is its own inverse — no second copy of
// the history. record.cpp wraps it in a checksummed WAL record.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace otter::history {

struct Change {
  std::size_t offset = 0;
  std::string del_text; // original bytes removed at offset
  std::string ins_text; // bytes inserted at offset in their place
};

struct Transaction {
  std::vector<Change> changes;
  std::size_t cursor_before = 0;
  std::size_t cursor_after = 0;
  std::string tag; // "typing" / "delete" / "paste"
  std::uint64_t timestamp = 0;
};

// Monotonic milliseconds for the typing-burst merge window.
std::uint64_t now_ms();

} // namespace otter::history
