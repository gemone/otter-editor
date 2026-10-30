// Core primitive tests: compile-time static_asserts pin the semantics,
// then randomized differential runs check every function against naive
// bit-loop references. The SIMD variants that arrive later must pass the
// exact same differential.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "core/primitives.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <random>
#include <span>
#include <string>
#include <vector>

using otter::core::bit_npos;
using otter::core::bit_prev;
using otter::core::bit_rank;
using otter::core::bit_select;
using otter::core::bit_select_ref;
using otter::core::bitmap_words;
using otter::core::map_char_boundaries;
using otter::core::map_newlines;
using otter::core::map_text_info;
using otter::core::map_text_info_ref;

namespace {

// -- compile-time semantics ---------------------------------------------------

constexpr std::array<std::uint64_t, 3> kBits{
    0x8000'0000'0000'0001ULL, // bits 0 and 63
    0,                        // (gap word)
    0b101ULL,                 // bits 128 and 130
};

static_assert(bit_rank(kBits, 0) == 0);
static_assert(bit_rank(kBits, 1) == 1);
static_assert(bit_rank(kBits, 64) == 2);
static_assert(bit_rank(kBits, 65) == 2);
static_assert(bit_rank(kBits, 129) == 3);
static_assert(bit_rank(kBits, 192) == 4);

static_assert(bit_select_ref(kBits, 0) == 0);
static_assert(bit_select_ref(kBits, 1) == 63);
static_assert(bit_select_ref(kBits, 2) == 128);
static_assert(bit_select_ref(kBits, 3) == 130);
static_assert(bit_select_ref(kBits, 4) == bit_npos);

static_assert(bit_prev(kBits, 0) == 0);
static_assert(bit_prev(kBits, 62) == 0);
static_assert(bit_prev(kBits, 63) == 63);
static_assert(bit_prev(kBits, 100) == 63);
static_assert(bit_prev(kBits, 129) == 128);
static_assert(bit_prev(kBits, 5000) == 130);

constexpr std::string_view kText = "ab\ncd\n\nef";
constexpr std::size_t kTextWords = bitmap_words(kText.size());
static_assert(kTextWords == 1); // 9 bytes

// -- naive references (the differential oracle) -------------------------------

std::size_t naive_rank(std::span<const std::uint64_t> words, std::size_t pos) {
  std::size_t n = 0;
  const std::size_t limit = std::min(pos, words.size() * 64);
  for (std::size_t i = 0; i < limit; ++i)
    if ((words[i / 64] >> (i % 64) & 1) != 0)
      ++n;
  return n;
}

std::size_t naive_select(std::span<const std::uint64_t> words, std::size_t k) {
  std::size_t seen = 0;
  for (std::size_t i = 0; i < words.size() * 64; ++i)
    if ((words[i / 64] >> (i % 64) & 1) != 0) {
      if (seen == k)
        return i;
      ++seen;
    }
  return bit_npos;
}

std::size_t naive_prev(std::span<const std::uint64_t> words, std::size_t pos) {
  std::size_t best = bit_npos;
  const std::size_t limit = std::min(pos + 1, words.size() * 64);
  for (std::size_t i = 0; i < limit; ++i)
    if ((words[i / 64] >> (i % 64) & 1) != 0)
      best = i;
  return best;
}

} // namespace

TEST_CASE("map_newlines builds the newline bitmap") {
  std::string s = "ab\ncd\n\nef"; // newlines at 2, 5, 6
  std::vector<std::uint64_t> w(bitmap_words(s.size()));
  map_newlines(s, w);

  CHECK(w.size() == 1);
  CHECK(w[0] == ((1ULL << 2) | (1ULL << 5) | (1ULL << 6)));
  CHECK(bit_rank(w, s.size()) == 3);
  CHECK(bit_select(w, 0) == 2);
  CHECK(bit_select(w, 1) == 5);
  CHECK(bit_select(w, 2) == 6);
  CHECK(bit_select(w, 3) == bit_npos);

  // empty and no-newline inputs
  std::vector<std::uint64_t> w0(bitmap_words(0));
  map_newlines("", w0);
  CHECK(bit_rank(w0, 0) == 0);

  std::vector<std::uint64_t> w1(bitmap_words(70));
  map_newlines(std::string(70, 'x'), w1);
  CHECK(bit_rank(w1, 70) == 0);
  CHECK(bit_prev(w1, 69) == bit_npos);
}

TEST_CASE("newline bitmap matches a byte scan on random text") {
  std::mt19937 rng(20261031);
  const char kAlphabet[] = "a \nb\tc\nd中国x\n"; // newlines are common
  for (int t = 0; t < 200; ++t) {
    const std::size_t len = 1 + rng() % 500;
    std::string s;
    s.reserve(len);
    for (std::size_t i = 0; i < len; ++i)
      s += kAlphabet[rng() % (sizeof(kAlphabet) - 1)];

    std::vector<std::uint64_t> w(bitmap_words(s.size()));
    map_newlines(s, w);

    // oracle: positions of '\n' in s
    std::vector<std::size_t> nl;
    for (std::size_t i = 0; i < s.size(); ++i)
      if (s[i] == '\n')
        nl.push_back(i);

    CHECK(bit_rank(w, s.size()) == nl.size());
    for (std::size_t k = 0; k < nl.size(); ++k)
      CHECK(bit_select(w, k) == nl[k]);
    CHECK(bit_select(w, nl.size()) == bit_npos);
    for (std::size_t q = 0; q < 20; ++q) {
      const std::size_t pos = rng() % (s.size() + 1);
      std::size_t want = bit_npos;
      for (std::size_t p : nl)
        if (p <= pos)
          want = p;
      CHECK(bit_prev(w, pos) == want);
    }
  }
}

TEST_CASE("map_char_boundaries marks non-continuation bytes") {
  // "a" + é(2B) + "z": boundaries at 0, 1, 3
  constexpr std::string_view kUtf8 = "a\xC3\xA9z";
  constexpr std::size_t kW = bitmap_words(kUtf8.size());
  std::vector<std::uint64_t> w(kW);
  map_char_boundaries(kUtf8, w);
  CHECK(bit_rank(w, kUtf8.size()) == 3);
  CHECK(bit_select(w, 0) == 0);
  CHECK(bit_select(w, 1) == 1);
  CHECK(bit_select(w, 2) == 3);
  // position 2 is inside é: floors to char index 1
  CHECK(bit_rank(w, 2) == 2);

  // random bytes: differential vs the naive continuation test
  std::mt19937 rng(20261101);
  for (int t = 0; t < 200; ++t) {
    const std::size_t len = 1 + rng() % 500;
    std::string s;
    s.reserve(len);
    for (std::size_t i = 0; i < len; ++i)
      s += static_cast<char>(rng() & 0xFF);

    std::vector<std::uint64_t> wb(bitmap_words(s.size()));
    map_char_boundaries(s, wb);
    for (std::size_t q = 0; q < 20; ++q) {
      const std::size_t pos = rng() % (s.size() + 1);
      std::size_t want = 0;
      for (std::size_t i = 0; i < pos; ++i)
        if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80)
          ++want;
      CHECK(bit_rank(wb, pos) == want);
    }
  }
}

TEST_CASE("deployed implementations match the references") {
  // The SIMD map construction and pdep select must be bit-identical to the
  // constexpr references. String lengths deliberately cross the 32/64-byte
  // vector boundaries and exercise every tail length.
  std::mt19937 rng(20261102);
  for (int t = 0; t < 300; ++t) {
    const std::size_t len = 1 + rng() % 400;
    std::string s;
    s.reserve(len);
    while (s.size() < len) {
      // mix: newline, ascii, a 3-byte CJK char, and raw continuation bytes
      switch (rng() % 8) {
      case 0:
        s += '\n';
        break;
      case 1:
        s += "\xe5\x81\x8f"; // 偏 (3-byte char)
        break;
      case 2:
        s += static_cast<char>(0x80 + rng() % 64); // continuation byte
        break;
      default:
        s += static_cast<char>('a' + rng() % 26);
      }
    }

    std::vector<std::uint64_t> nl1(bitmap_words(s.size())),
        cb1(bitmap_words(s.size()));
    std::vector<std::uint64_t> nl2(bitmap_words(s.size())),
        cb2(bitmap_words(s.size()));
    map_text_info(s, nl1, cb1);
    map_text_info_ref(s, nl2, cb2);
    for (std::size_t w = 0; w < nl1.size(); ++w) {
      CHECK(nl1[w] == nl2[w]);
      CHECK(cb1[w] == cb2[w]);
    }
  }

  // pdep select vs binary-partition select on random bit patterns
  for (int t = 0; t < 300; ++t) {
    const std::size_t n_words = 1 + rng() % 4;
    std::vector<std::uint64_t> w(n_words);
    for (auto &x : w)
      x = (static_cast<std::uint64_t>(rng()) << 32) | rng();
    const std::size_t total = bit_rank(w, n_words * 64);
    for (std::size_t k = 0; k < total; ++k)
      CHECK(bit_select(w, k) == bit_select_ref(w, k));
  }
}

TEST_CASE("bit primitives match naive references on random patterns") {
  std::mt19937 rng(4242);
  for (int t = 0; t < 300; ++t) {
    const std::size_t n_words = 1 + rng() % 4;
    std::vector<std::uint64_t> w(n_words);
    for (auto &x : w) {
      x = (static_cast<std::uint64_t>(rng()) << 32) | rng();
      if (t % 3 == 0)
        x &= rng(); // bias toward sparse patterns
    }

    for (int q = 0; q < 50; ++q) {
      const std::size_t pos = rng() % (n_words * 64 + 1);
      CHECK(bit_rank(w, pos) == naive_rank(w, pos));
      CHECK(bit_prev(w, pos) == naive_prev(w, pos));
    }
    const std::size_t total = naive_rank(w, n_words * 64);
    for (std::size_t k = 0; k < total; ++k)
      CHECK(bit_select(w, k) == naive_select(w, k));
    CHECK(bit_select(w, total) == bit_npos);
  }
}
