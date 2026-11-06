#include "history/anchor.h"

#include <algorithm>
#include <string_view>

#include "document/document.h"
#include "history/blake3.h"

namespace otter::history {

bool hash_document_block(const document::Document &doc, std::uint64_t index,
                         Block_digest &out) {
  const std::uint64_t length = doc.byte_length();
  const std::uint64_t start = index * hash_block_size;
  if (start >= length)
    return false;
  const std::uint64_t end =
      std::min<std::uint64_t>(length, start + hash_block_size);
  Block_hash_builder builder;
  doc.for_each_span(start, end, [&](std::size_t, std::string_view chunk) {
    builder.update(chunk);
    return true;
  });
  const auto &blocks = builder.finish();
  if (blocks.size() != 1) // the range is non-empty, so exactly one block
    return false;
  out = blocks.front();
  return true;
}

std::string document_hash(const document::Document &doc) {
  Blake3 hasher;
  doc.for_each_span(0, doc.byte_length(),
                    [&](std::size_t, std::string_view chunk) {
                      hasher.update(chunk);
                      return true;
                    });
  return hasher.hex();
}

} // namespace otter::history
