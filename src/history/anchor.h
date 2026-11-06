// The undo journal's content anchor: the file identity (Layer 1) plus one
// BLAKE3 digest per 4 MiB block (Layer 2). The journal never reads the
// document itself; callers hand it a Save_anchor after a save and an
// Anchor_witness when opening.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "platform/config.h"

namespace otter::document {
class Document;
}

namespace otter::history {

using Block_digest = std::array<std::byte, 32>;

// Write side: what the bytes just written to disk hash to, plus the file
// identity captured after the save.
struct Save_anchor {
  // Whole-document BLAKE3 hex. Empty for app saves (block hashes are the
  // anchor); the string-based journal API and tests use it.
  std::string strong_hash;
  platform::File_metadata meta;
  std::vector<Block_digest> blocks; // one per hash_block_size slice
};

// Read side: witness callbacks are lazy — a metadata match must not hash
// anything, and a block is only requested when Layer 2 runs.
struct Anchor_witness {
  platform::File_metadata meta;
  // false = the block does not exist in the current file (truncated or
  // unreadable), which counts as a mismatch.
  std::function<bool(std::uint64_t, Block_digest &)> block_hash;
  std::function<std::string()> strong_hash; // optional fallback
};

// BLAKE3 of the block at `index` in the document's current content.
// False when the block starts at or past the end.
bool hash_document_block(const document::Document &doc, std::uint64_t index,
                         Block_digest &out);

// BLAKE3 hex of the document's current content (whole-file anchor).
std::string document_hash(const document::Document &doc);

} // namespace otter::history
