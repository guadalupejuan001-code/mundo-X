#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace cosmic_pc::byte_range_scan {

struct Prefix {
  unsigned bytes;
  unsigned neon_bytes;
};

// Return the first out-of-range byte's index, or length if every byte is valid.
inline Prefix below(const std::uint8_t* bytes, unsigned length, std::uint8_t limit) noexcept {
  const auto* end = bytes + length;
  const auto* current = bytes;
  unsigned neon_bytes = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
  constexpr unsigned lanes = 16;
  while (end - current >= lanes && vmaxvq_u8(vld1q_u8(current)) < limit)
    current += lanes;
  neon_bytes = static_cast<unsigned>(current - bytes);
  // A failed vector comparison leaves the first rejected byte to the scalar
  // scan. It must never be counted as a passed guest comparison.
  end = current + std::min<unsigned>(static_cast<unsigned>(end - current), lanes);
#endif
  while (current != end && *current < limit) ++current;
  return {static_cast<unsigned>(current - bytes), neon_bytes};
}

// Search for equality in raw or basis-encoded RAM. The returned index is
// length if no byte matches. neon_bytes counts all lanes inspected by NEON
// including the lanes after a match in its final vector.
template<bool Encoded>
inline Prefix find_equal(const std::uint8_t* data, unsigned length, std::uint8_t value,
                         const std::uint8_t* basis) noexcept {
  unsigned index = 0, neon_bytes = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
  const auto target = vdupq_n_u8(value);
  while (length - index >= 32) {
    auto first = vld1q_u8(data + index);
    auto second = vld1q_u8(data + index + 16);
    if constexpr (Encoded) {
      first = veorq_u8(first, vld1q_u8(basis + index));
      second = veorq_u8(second, vld1q_u8(basis + index + 16));
    }
    neon_bytes += 32;
    if (vmaxvq_u8(vorrq_u8(vceqq_u8(first, target), vceqq_u8(second, target)))) {
      length = index + 32;
      break;
    }
    index += 32;
  }
#elif defined(__SSE2__)
  if constexpr (Encoded) {
    const auto target = _mm_set1_epi8(static_cast<char>(value));
    while (length - index >= 16) {
      const auto stored = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + index));
      const auto mask = _mm_loadu_si128(reinterpret_cast<const __m128i*>(basis + index));
      if (_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_xor_si128(stored, mask), target))) {
        length = index + 16;
        break;
      }
      index += 16;
    }
  }
#endif
  if constexpr (Encoded) {
    while (index < length && (data[index] ^ basis[index]) != value) ++index;
  } else {
    const auto* match = static_cast<const std::uint8_t*>(std::memchr(data + index, value, length - index));
    index = match ? static_cast<unsigned>(match - data) : length;
  }
  return {index, neon_bytes};
}

inline Prefix equal(const std::uint8_t* data, unsigned length, std::uint8_t value,
                    const std::uint8_t* basis = nullptr) noexcept {
  return basis ? find_equal<true>(data, length, value, basis) : find_equal<false>(data, length, value, nullptr);
}

} // namespace cosmic_pc::byte_range_scan
