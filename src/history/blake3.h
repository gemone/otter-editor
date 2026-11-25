// BLAKE3 for the document anchor: the whole-document digest (when one is
// needed) and the fixed 4 MiB block digests the journal persists. The
// upstream C API stays behind this wrapper so business code never includes
// <blake3.h> — and now the wrapper itself hides it: a private Impl behind
// unique_ptr keeps the `blake3_hasher` struct an implementation detail, so
// the C header lands in exactly one TU (blake3.cpp). The dtor and moves
// are defined out of line — defaulted moves need the complete Impl.
//
// (pimpl makes Blake3 move-only. Nothing copies Blake3 or the block
// builder today, so no user is affected; the compile itself enforces it.)

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace otter::history {

// One block of the content anchor. Fixed so the writer and every reader
// agree without persisting anything but the count.
inline constexpr std::uint64_t hash_block_size = 4ull * 1024 * 1024;

// Incremental BLAKE3, mirroring Sha256's shape. `digest`/`hex` do not
// mutate the state, so they may be taken before or after further updates.
class Blake3 {
public:
  Blake3();
  ~Blake3();
  Blake3(Blake3 &&) noexcept;
  Blake3 &operator=(Blake3 &&) noexcept;
  Blake3(const Blake3 &) = delete;
  Blake3 &operator=(const Blake3 &) = delete;

  void update(std::string_view data);
  void update(std::span<const std::byte> data);

  std::array<std::byte, 32> digest() const;
  std::string hex() const;

  // Start over, reusing the storage (the block builder does this per block).
  void reset();

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

std::array<std::byte, 32> blake3(std::span<const std::byte> data);
std::string blake3_hex(std::string_view data);

// Splits a byte stream at hash_block_size boundaries and keeps one digest
// per block. Feeding the same bytes in different chunk sizes yields the
// same vector. An empty stream has zero blocks; the last block may be short.
class Block_hash_builder {
public:
  void update(std::string_view chunk);

  // Flush the trailing partial block (if any) and return the digests in
  // order. Repeated calls return the same vector.
  const std::vector<std::array<std::byte, 32>> &finish();

private:
  Blake3 hasher_;
  std::uint64_t block_fed_ = 0; // bytes fed into the current block
  std::vector<std::array<std::byte, 32>> blocks_;
  bool finished_ = false;
};

} // namespace otter::history
