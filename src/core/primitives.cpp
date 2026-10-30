// The ONLY translation unit in the repository that touches compiler
// intrinsics (mirrors sdl.cpp being the only SDL include point). On
// x86-64 with GCC/Clang this file is compiled with -mavx2 -mbmi2; every
// other translation unit stays generic. OTTER_NO_SIMD (see primitives.h)
// or any non-AVX2/BMI2 target selects the portable fallback, which simply
// delegates to the constexpr references.

#include "core/primitives.h"

#if OTTER_SIMD

#include <bit>
#include <cstddef>
#include <cstdint>
#include <immintrin.h>
#include <span>
#include <string_view>

namespace otter::core {

void map_text_info(std::string_view bytes, std::span<std::uint64_t> nl_words,
                   std::span<std::uint64_t> cb_words) {
  for (std::uint64_t &w : nl_words)
    w = 0;
  for (std::uint64_t &w : cb_words)
    w = 0;

  const __m256i vnl = _mm256_set1_epi8('\n');
  const __m256i vones = _mm256_set1_epi8(static_cast<char>(0xFF));

  const auto nl_mask = [&](const __m256i v) {
    return static_cast<std::uint32_t>(
        _mm256_movemask_epi8(_mm256_cmpeq_epi8(v, vnl)));
  };
  const auto cb_mask = [&](const __m256i v) {
    // Continuation test identical to the scalar reference: (b & 0xC0) ==
    // 0x80. (A sign-flip range trick was tried here first — it classifies
    // ASCII as continuation under signed compares; the differential test
    // caught it immediately.)
    const __m256i cont = _mm256_cmpeq_epi8(
        _mm256_and_si256(v, _mm256_set1_epi8(static_cast<char>(0xC0))),
        _mm256_set1_epi8(static_cast<char>(0x80)));
    return static_cast<std::uint32_t>(
        _mm256_movemask_epi8(_mm256_xor_si256(cont, vones)));
  };

  // 64 bytes = two vector loads per output word (low/high 32-bit masks)
  std::size_t i = 0;
  std::size_t w = 0;
  for (; i + 64 <= bytes.size(); i += 64, ++w) {
    const auto *p = reinterpret_cast<const __m256i *>(bytes.data() + i);
    const __m256i a = _mm256_loadu_si256(p);
    const __m256i b = _mm256_loadu_si256(p + 1);
    nl_words[w] = nl_mask(a) | (static_cast<std::uint64_t>(nl_mask(b)) << 32);
    cb_words[w] = cb_mask(a) | (static_cast<std::uint64_t>(cb_mask(b)) << 32);
  }

  // tail within the (already zeroed) final word
  for (std::size_t j = i; j < bytes.size(); ++j) {
    if (bytes[j] == '\n')
      nl_words[j / 64] |= 1ULL << (j % 64);
    if ((static_cast<unsigned char>(bytes[j]) & 0xC0) != 0x80)
      cb_words[j / 64] |= 1ULL << (j % 64);
  }
}

std::size_t bit_select(std::span<const std::uint64_t> words, std::size_t k) {
  for (std::size_t i = 0; i < words.size(); ++i) {
    const std::size_t c = std::popcount(words[i]);
    if (k < c) {
      // Spread a single set bit over the word's set positions: it lands
      // exactly on the (k+1)-th set bit (Zed's pdep select).
      const std::uint64_t isolated = _pdep_u64(1ULL << k, words[i]);
      return i * 64 + static_cast<std::size_t>(std::countr_zero(isolated));
    }
    k -= c;
  }
  return bit_npos;
}

} // namespace otter::core

#else // portable fallback: the references are the implementation

namespace otter::core {

void map_text_info(std::string_view bytes, std::span<std::uint64_t> nl_words,
                   std::span<std::uint64_t> cb_words) {
  map_text_info_ref(bytes, nl_words, cb_words);
}

std::size_t bit_select(std::span<const std::uint64_t> words, std::size_t k) {
  return bit_select_ref(words, k);
}

} // namespace otter::core

#endif
