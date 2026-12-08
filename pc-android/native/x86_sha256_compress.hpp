#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__aarch64__) && defined(__linux__) && defined(__clang__)
#include <arm_neon.h>
#include <asm/hwcap.h>
#include <sys/auxv.h>
#endif

namespace cosmic_pc::sha256_loop {

using Word = std::uint32_t;
using Vector = std::array<Word, 4>;
using State = std::array<Word, 8>;
using Schedule = std::array<Word, 64>;

inline constexpr std::array<std::uint8_t, 6> backedge{0x0f,0x85,0xdc,0xfc,0xff,0xff};
inline constexpr unsigned code_size = 804, steps_per_block = 156, block_bytes = 64;
inline constexpr std::uint64_t constants_offset = 0x8e4cc, shuffle_offset = 0x95e2c;
inline constexpr State code_digest{0x61821c75,0xeffb01bc,0x629ac4bb,0xb4955b4d,
                                   0xde95fdc2,0x76a3a64c,0xafb7d50b,0xdbbb451b};
inline constexpr std::array<std::uint8_t, 16> byte_swap_mask{
    3,2,1,0,7,6,5,4,11,10,9,8,15,14,13,12};
inline constexpr Schedule sha256_constants{
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};

inline Word rotr(Word x, unsigned n) noexcept {
  return (x >> n) | (x << (32 - n));
}
inline Word sigma0(Word x) noexcept { return rotr(x, 7) ^ rotr(x, 18) ^ (x >> 3); }
inline Word sigma1(Word x) noexcept { return rotr(x, 17) ^ rotr(x, 19) ^ (x >> 10); }

inline State compress_scalar(const State& input, const std::uint8_t* data,
                             const Schedule& constants, Schedule& w) noexcept {
  for (unsigned i = 0; i < 16; ++i) {
    const auto* byte = data + 4 * i;
    w[i] = (Word(byte[0]) << 24) | (Word(byte[1]) << 16) | (Word(byte[2]) << 8) | byte[3];
  }
  for (unsigned i = 16; i < w.size(); ++i)
    w[i] = w[i-16] + sigma0(w[i-15]) + w[i-7] + sigma1(w[i-2]);

  auto [a,b,c,d,e,f,g,h] = input;
  for (unsigned i = 0; i < w.size(); ++i) {
    const auto t1 = h + (rotr(e,6) ^ rotr(e,11) ^ rotr(e,25)) +
                    ((e & f) | (~e & g)) + constants[i] + w[i];
    const auto t2 = (rotr(a,2) ^ rotr(a,13) ^ rotr(a,22)) + ((a & b) | (a & c) | (b & c));
    h = g; g = f; f = e; e = d + t1;
    d = c; c = b; b = a; a = t1 + t2;
  }
  return {a,b,c,d,e,f,g,h};
}

using Compress = State (*)(const State&, const std::uint8_t*, const Schedule&, Schedule&) noexcept;
#if defined(__aarch64__) && defined(__linux__) && defined(__clang__) && defined(HWCAP_SHA2)
__attribute__((target("sha2"), noinline))
inline State compress_arm_sha2(const State& input, const std::uint8_t* data,
                               const Schedule& constants, Schedule& w) noexcept {
  std::array<uint32x4_t, 4> message;
  for (unsigned i = 0; i < message.size(); ++i)
    message[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(data + 16 * i)));
  auto abcd = vld1q_u32(input.data());
  auto efgh = vld1q_u32(input.data() + 4);
  for (unsigned i = 0; i < 16; ++i) {
    const auto slot = i % 4;
    const auto current = message[slot];
    vst1q_u32(w.data() + i * 4, current);
    const auto wk = vaddq_u32(current, vld1q_u32(constants.data() + i * 4));
    const auto old_abcd = abcd;
    abcd = vsha256hq_u32(abcd, efgh, wk);
    efgh = vsha256h2q_u32(efgh, old_abcd, wk);
    if (i < 12) {
      const auto sigma = vsha256su0q_u32(current, message[(slot + 1) % 4]);
      message[slot] = vsha256su1q_u32(sigma, message[(slot + 2) % 4], message[(slot + 3) % 4]);
    }
  }
  State result;
  vst1q_u32(result.data(), abcd);
  vst1q_u32(result.data() + 4, efgh);
  return result;
}
#endif

inline Compress native_compressor() noexcept {
#if defined(__aarch64__) && defined(__linux__) && defined(__clang__) && defined(HWCAP_SHA2)
  static const bool supported = (getauxval(AT_HWCAP) & HWCAP_SHA2) != 0;
  if (supported) return &compress_arm_sha2;
#endif
  return &compress_scalar;
}

inline State digest_code(const std::uint8_t* code) noexcept {
  State digest{0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
  Schedule schedule;
  const auto compress = native_compressor();
  const auto add_block = [&](const std::uint8_t* block) {
    const auto result = compress(digest, block, sha256_constants, schedule);
    for (unsigned i = 0; i < digest.size(); ++i) digest[i] += result[i];
  };
  for (unsigned offset = 0; offset + block_bytes <= code_size; offset += block_bytes)
    add_block(code + offset);
  constexpr unsigned tail_bytes = code_size % block_bytes, bit_length = code_size * 8;
  static_assert(tail_bytes < block_bytes - 8);
  std::array<std::uint8_t, block_bytes> tail{};
  std::memcpy(tail.data(), code + code_size - tail_bytes, tail_bytes);
  tail[tail_bytes] = 0x80;
  tail[block_bytes - 2] = std::uint8_t(bit_length >> 8);
  tail[block_bytes - 1] = std::uint8_t(bit_length);
  add_block(tail.data());
  return digest;
}

// Normalize only the displacements of the decoded RIP-relative operands in the
// verified instruction sequence. All four PSHUFBs must address the same mask;
// all sixteen MOVDQAs must read consecutive 16-byte round-constant vectors.
struct OperandOffsets { std::int64_t constants=0, shuffle=0; };
inline bool recognize(std::array<std::uint8_t,code_size>& bytes, OperandOffsets& offsets) {
  constexpr std::array<unsigned,4> shuffle_disp{16,25,50,59};
  constexpr std::array<unsigned,16> constant_disp{
    67,122,149,176,203,242,291,341,401,465,510,551,602,651,708,761};
  const auto relative=[&](unsigned at) {
    const auto u=std::uint32_t(bytes[at])|(std::uint32_t(bytes[at+1])<<8)|
        (std::uint32_t(bytes[at+2])<<16)|(std::uint32_t(bytes[at+3])<<24);
    return std::int64_t(at+4)+std::int64_t(u)-((u&0x80000000u)?0x100000000LL:0);
  };
  const auto normalize=[&](unsigned at,std::uint64_t target) {
    const auto d=static_cast<std::uint32_t>(target-at-4);
    for(unsigned i=0;i<4;++i)bytes[at+i]=static_cast<std::uint8_t>(d>>(8*i));
  };
  offsets.shuffle=relative(shuffle_disp[0]);
  offsets.constants=relative(constant_disp[0]);
  for(auto at:shuffle_disp) {
    if(relative(at)!=offsets.shuffle)return false;
    normalize(at,shuffle_offset);
  }
  for(unsigned i=0;i<constant_disp.size();++i) {
    const auto at=constant_disp[i];
    if(relative(at)!=offsets.constants+16*i)return false;
    normalize(at,constants_offset+16*i);
  }
  return digest_code(bytes.data())==code_digest;
}

inline Vector message1(const Schedule& w, unsigned group) noexcept {
  const auto base = group * 4;
  return {w[base] + sigma0(w[base+1]), w[base+1] + sigma0(w[base+2]),
          w[base+2] + sigma0(w[base+3]), w[base+3] + sigma0(w[base+4])};
}

}  // namespace cosmic_pc::sha256_loop
