// One undoable user action: a list of primitive changes. A Change stores
// both sides of a replacement, so the transaction is its own inverse — no
// second copy of the history. Each side is a Text_slot: bytes small enough
// to ride inside the record payload itself, or a (offset,length) reference
// into the journal directory's payloads.bin for large texts (record format
// v2). Large sides only ever exist while a persistent journal is recording;
// a memory journal keeps every side inline.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <variant>
#include <vector>

namespace otter::history {

// A reference into payloads.bin (record format v2).
struct Payload_ref {
  std::uint64_t offset = 0;
  std::uint32_t length = 0;
  bool operator==(const Payload_ref &) const = default;
};

// One side of a Change: inline bytes or a payloads.bin reference.
using Text_slot = std::variant<std::string, Payload_ref>;

struct Change {
  std::size_t offset = 0;
  Text_slot del_text; // original bytes removed at offset
  Text_slot ins_text; // bytes inserted at offset in their place
};

struct Transaction {
  std::vector<Change> changes;
  std::size_t cursor_before = 0;
  std::size_t cursor_after = 0;
  std::string tag; // "typing" / "delete" / "paste"
  std::uint64_t timestamp = 0;
};

// The inline bytes of a slot, or nullptr when it holds a payload
// reference.
inline const std::string *inline_text(const Text_slot &slot) {
  return std::get_if<std::string>(&slot);
}

// The payload reference of a slot, or nullptr when it holds inline bytes.
inline const Payload_ref *payload_of(const Text_slot &slot) {
  return std::get_if<Payload_ref>(&slot);
}

// The byte length of a slot either way (the erase side never needs the
// bytes, only the length).
inline std::size_t slot_length(const Text_slot &slot) {
  if (const auto *text = inline_text(slot))
    return text->size();
  return payload_of(slot)->length;
}

// Monotonic milliseconds for the typing-burst merge window.
std::uint64_t now_ms();

} // namespace otter::history
