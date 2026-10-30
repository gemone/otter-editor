// Byte-level text primitives for the editor's hot paths (rope leaf
// queries; later search/highlight). Everything here is constexpr on plain
// <bit> operations so tests can pin behavior with static_asserts — the
// SIMD construction and BMI2 select variants live in a later step and must
// match these reference implementations bit for bit.

#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace otter::core {

constexpr std::size_t bit_npos = static_cast<std::size_t>(-1);

// Number of 64-bit words needed to map `bytes` bytes.
constexpr std::size_t bitmap_words(std::size_t bytes) {
  return (bytes + 63) / 64;
}

// Set bit i of `words` iff bytes[i] == '\n'. `words` must have at least
// bitmap_words(bytes.size()) elements; every word is fully rewritten
// (including zero past the mapped bytes).
constexpr void map_newlines(std::string_view bytes,
                            std::span<std::uint64_t> words) {
  for (std::uint64_t &w : words)
    w = 0;
  for (std::size_t i = 0; i < bytes.size(); ++i)
    if (bytes[i] == '\n')
      words[i / 64] |= 1ULL << (i % 64);
}

// Set bit i of `words` iff bytes[i] starts a UTF-8 character (i.e. is not
// a continuation byte 0b10xxxxxx). Same sizing rules as map_newlines.
constexpr void map_char_boundaries(std::string_view bytes,
                                   std::span<std::uint64_t> words) {
  for (std::uint64_t &w : words)
    w = 0;
  for (std::size_t i = 0; i < bytes.size(); ++i)
    if ((static_cast<unsigned char>(bytes[i]) & 0xC0) != 0x80)
      words[i / 64] |= 1ULL << (i % 64);
}

// Number of set bits at positions < pos. pos may span up to words.size()*64.
constexpr std::size_t bit_rank(std::span<const std::uint64_t> words,
                               std::size_t pos) {
  const std::size_t full = pos / 64;
  std::size_t count = 0;
  for (std::size_t i = 0; i < full && i < words.size(); ++i)
    count += std::popcount(words[i]);
  const std::size_t rem = pos % 64;
  if (full < words.size() && rem != 0)
    count += std::popcount(words[full] & ((1ULL << rem) - 1));
  return count;
}

// Position of the k-th (0-based) set bit; bit_npos when k is out of range.
constexpr std::size_t bit_select(std::span<const std::uint64_t> words,
                                 std::size_t k) {
  for (std::size_t i = 0; i < words.size(); ++i) {
    const std::size_t c = std::popcount(words[i]);
    if (k < c) {
      // Binary-search the bit index within the word (six popcounts; a
      // BMI2 pdep variant replaces this on capable hosts later).
      std::size_t lo = 0, hi = 64;
      while (hi - lo > 1) {
        const std::size_t mid = (lo + hi) / 2;
        const std::uint64_t mask = (mid == 64) ? ~0ULL : ((1ULL << mid) - 1);
        if (std::popcount(words[i] & mask) <= k)
          lo = mid;
        else
          hi = mid;
      }
      return i * 64 + lo;
    }
    k -= c;
  }
  return bit_npos;
}

// Position of the last set bit <= pos; bit_npos when there is none.
constexpr std::size_t bit_prev(std::span<const std::uint64_t> words,
                               std::size_t pos) {
  if (words.empty())
    return bit_npos;
  std::size_t i = pos / 64;
  if (i >= words.size())
    i = words.size() - 1;
  for (;;) {
    const std::size_t base = i * 64;
    std::uint64_t w = words[i];
    if (pos - base < 64) {
      const std::size_t inclusive = pos - base + 1; // bits [0, pos-base]
      w &= (inclusive == 64) ? ~0ULL : ((1ULL << inclusive) - 1);
    }
    if (w != 0)
      return base + static_cast<std::size_t>(63 - std::countl_zero(w));
    if (i == 0)
      return bit_npos;
    --i;
  }
}

} // namespace otter::core
