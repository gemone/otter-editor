// SHA-256 for the undo directory key (a path hash, not a security
// boundary) and for anchoring streamed saves to their base content.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace otter::history {

// Incremental SHA-256: feed chunks as they are written/read, then take the
// digest. `digest`/`hex` do not mutate the state, so they may be called
// before or after further updates.
class Sha256 {
public:
  Sha256();

  void update(std::string_view data);
  void update(std::span<const std::byte> data);

  std::array<std::byte, 32> digest() const;
  std::string hex() const;

private:
  void compress_block(const std::byte block[64]);

  std::uint32_t h_[8];
  std::uint64_t total_ = 0; // bytes consumed
  std::byte buffer_[64] = {};
  std::size_t buffered_ = 0;
};

std::array<std::byte, 32> sha256(std::span<const std::byte> data);
std::string sha256_hex(std::string_view data);

} // namespace otter::history
