// The journal's atomic index: the base anchor (document hash + seq), the
// head, the durable seq, and the file lists. It is replaced atomically by
// checkpoint; the WAL and segments are the data.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "history/error.h"

namespace otter::history {

struct Manifest {
  std::uint32_t version = 2;
  std::string doc_id;        // path-hash key (informational)
  std::string base_doc_hash; // SHA-256 of the document at base_seq
  std::uint64_t generation = 1;
  std::uint64_t base_seq = 0;    // document anchor; segments cover at least it
  std::uint64_t head_seq = 0;    // last undo tree head at checkpoint
  std::uint64_t durable_seq = 0; // last fsync'd seq at checkpoint
  std::vector<std::string> segments; // cold segment file names, seq ascending
  std::vector<std::string> wals;     // replay order; the last one is active
};

std::string serialize_manifest(const Manifest &m);
std::optional<Manifest> parse_manifest(std::string_view text);

[[nodiscard]] Result<Manifest> read_manifest(const std::string &path);
[[nodiscard]] Result<void> save_manifest(const std::string &path,
                                         const Manifest &m);

} // namespace otter::history
