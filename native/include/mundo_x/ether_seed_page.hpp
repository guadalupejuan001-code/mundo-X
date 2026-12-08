#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace mundo_x {

// Version 1 is a persistent projection contract: changing these constants or
// arithmetic requires another version, never a reinterpretation of v1 data.
inline std::uint64_t ether_seed_word_v1(std::uint64_t seed, std::uint64_t index) noexcept {
  auto value = seed + (index + 1) * UINT64_C(0x9e3779b97f4a7c15);
  value = (value ^ (value >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
  value = (value ^ (value >> 27)) * UINT64_C(0x94d049bb133111eb);
  return value ^ (value >> 31);
}

// An owned description of one exact classical page, not a pointer or a lease
// on mutable RAM. Consumers must validate its projection against their captured
// operand before treating it as a hint for that operand. This bounds extraction
// cost and deliberately excludes dense pages and unresolved quantum cells.
struct EtherSeedPageV1 {
  static constexpr std::uint32_t version = 1;
  static constexpr std::size_t page_bytes = 4096, word_bytes = 8;
  static constexpr std::size_t words = page_bytes / word_bytes;
  static constexpr std::size_t max_corrections = 128;
  struct Correction { std::uint16_t word; std::uint64_t xor_word; };
  std::uint32_t format = version;
  std::uint64_t seed = 0, first_word = 0;
  std::vector<Correction> corrections;

  bool valid() const noexcept {
    if (format != version || first_word % words ||
        first_word > std::numeric_limits<std::uint64_t>::max() - (words - 1) ||
        corrections.size() > max_corrections) return false;
    std::size_t next = 0;
    for (const auto& correction : corrections) {
      if (correction.word < next || correction.word >= words || !correction.xor_word) return false;
      next = std::size_t(correction.word) + 1;
    }
    return true;
  }
};

} // namespace mundo_x
