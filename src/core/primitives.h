// Byte-level text primitives for the editor's hot paths (rope leaf
// queries; later search/highlight).
//
// Layering: the *_ref functions are constexpr reference implementations on
// plain <bit> operations — tests pin them with static_asserts and use them
// as differential oracles. The deployed implementations (map_text_info,
// bit_select) live in primitives.cpp, the only translation unit with
// compiler intrinsics (AVX2 map construction, BMI2 pdep select), and must
// match the references bit for bit.

#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

// SIMD deployment control. The intrinsic implementations in primitives.cpp
// are compiled in only when the compiler targets x86 AVX2 + BMI2. Define
// OTTER_NO_SIMD in the build to force the portable scalar reference path
// (debugging, differential runs, valgrind, hosts without the extensions).
// Non-x86 architectures always take the scalar path; MSVC currently does
// too (it does not define __BMI2__, and the flags below are GCC/Clang
// syntax anyway).
#if !defined(OTTER_NO_SIMD) && defined(__AVX2__) && defined(__BMI2__)
#define OTTER_SIMD 1
#else
#define OTTER_SIMD 0
#endif

namespace otter::core {

constexpr std::size_t bit_npos = static_cast<std::size_t>(-1);

// Number of 64-bit words needed to map `bytes` bytes.
constexpr std::size_t bitmap_words(std::size_t bytes) {
  return (bytes + 63) / 64;
}

// -- reference implementations (constexpr) ------------------------------------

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

// Both maps in one pass (reference form of the deployed map_text_info).
constexpr void map_text_info_ref(std::string_view bytes,
                                 std::span<std::uint64_t> nl_words,
                                 std::span<std::uint64_t> cb_words) {
  map_newlines(bytes, nl_words);
  map_char_boundaries(bytes, cb_words);
}

// Position of the k-th (0-based) set bit; bit_npos when k is out of range.
// Word-internal search by binary partition (six popcounts).
constexpr std::size_t bit_select_ref(std::span<const std::uint64_t> words,
                                     std::size_t k) {
  for (std::size_t i = 0; i < words.size(); ++i) {
    const std::size_t c = std::popcount(words[i]);
    if (k < c) {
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

// -- shared implementations (constexpr, already optimal as scalars) -----------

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

// -- deployed implementations (primitives.cpp; intrinsics live there) --------

// Build both maps in one pass. Same contract as map_text_info_ref.
void map_text_info(std::string_view bytes, std::span<std::uint64_t> nl_words,
                   std::span<std::uint64_t> cb_words);

// Position of the k-th (0-based) set bit; bit_npos when k is out of range.
// Same contract as bit_select_ref (pdep-based on BMI2 hosts).
std::size_t bit_select(std::span<const std::uint64_t> words, std::size_t k);

} // namespace otter::core
