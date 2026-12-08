#pragma once
// Reconstructed from ESP.12.17's verified x86 loop, not original C++.
// AArch64 uses unaligned-safe byte loads and pairwise widening additions.
#include <stddef.h>
#include <stdint.h>
#if defined(__aarch64__) && defined(__ARM_NEON) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#include <arm_neon.h>
#define MUNDO_X_PE_CHECKSUM_NEON 1
#else
#define MUNDO_X_PE_CHECKSUM_NEON 0
#endif
namespace cosmic_pc::pe_checksum {
inline constexpr unsigned steps_per_word = 14;
inline constexpr unsigned max_batch_bytes = 4 * 1024 * 1024;
inline constexpr uint8_t signature[] = {
  0x85,0xed,0x74,0x10,0x45,0x0f,0xb7,0xd2,0x41,0xf6,0xc2,0x01,
  0x74,0x03,0x4d,0x0b,0xd0,0x49,0xd1,0xea,0x8b,0xc7,0x0f,0xb7,
  0x0c,0x18,0x4c,0x03,0xd1,0x45,0x85,0xf6,0x74,0x0e,0x49,0x8b,
  0xc2,0x48,0xc1,0xe8,0x10,0x49,0x03,0xc2,0x44,0x0f,0xb7,0xd0,
  0x83,0xc7,0x02,0x3b,0xfa,0x72,0xc9
};
static_assert(sizeof(signature)==55);
inline uint32_t word(const uint8_t* p) noexcept {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8);
}
// Precondition: n <= 2048 words (one 4 KiB page). No lane or sum overflow.
inline uint32_t sum_words(const uint8_t* p, unsigned n, unsigned& neon_bytes) noexcept {
  uint32_t sum = 0;
#if MUNDO_X_PE_CHECKSUM_NEON
  uint32x4_t a = vdupq_n_u32(0), b = a;
  while(n >= 16) {
    a = vpadalq_u16(a, vreinterpretq_u16_u8(vld1q_u8(p)));
    b = vpadalq_u16(b, vreinterpretq_u16_u8(vld1q_u8(p+16)));
    p += 32; n -= 16; neon_bytes += 32;
  }
  if(n >= 8) {
    a = vpadalq_u16(a, vreinterpretq_u16_u8(vld1q_u8(p)));
    p += 16; n -= 8; neon_bytes += 16;
  }
  sum = vaddvq_u32(vaddq_u32(a,b));
  // At this point n is at most seven. Make that bound visible to clang
  // so it does not synthesize another LD2/TBL vector loop for the tail.
  n &= 7U;
#else
  (void)neon_bytes;
#endif
#if MUNDO_X_PE_CHECKSUM_NEON && defined(__clang__)
#pragma clang loop vectorize(disable) interleave(disable)
#endif
  for(;n;--n,p+=2) sum += word(p);
  return sum;
}
// Repeated end-around carry, retaining the distinct zero and 0xffff states.
inline uint32_t fold16(uint64_t x) noexcept {
  x = (x & UINT64_C(0xffffffff)) + (x >> 32);
  x = (x & UINT64_C(0xffffffff)) + (x >> 32);
  const auto half = uint32_t(x & 0xffffu) + uint32_t(x >> 16);
  return (half & 0xffffu) + (half >> 16);
}
struct Result { uint32_t accumulator, rax, rcx; unsigned neon_bytes; };
inline Result finish(uint64_t prefix_sum, uint32_t last, unsigned neon_bytes) noexcept {
  const auto raw = fold16(prefix_sum) + last;
  const auto rax = raw + (raw >> 16);
  return {rax & 0xffffu, rax, last, neon_bytes};
}
inline Result reduce(const uint8_t* p, unsigned n, uint32_t seed) noexcept {
  // n in [1,2048], seed <= 0xffff. Keep last word separate to reconstruct RAX.
  unsigned neon_bytes = 0;
  const auto prefix = seed + sum_words(p,n-1,neon_bytes);
  const auto last = word(p+2*(n-1));
  return finish(prefix, last, neon_bytes);
}
}
