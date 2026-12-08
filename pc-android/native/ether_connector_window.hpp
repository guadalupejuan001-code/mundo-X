#pragma once

#include "ether_page_connector.hpp"

#include <array>
#include <cstring>

namespace cosmic_pc {

// One short-lived decode window serves every connector in a guest execution
// slice. The fingerprint selects a set. Reuse across different immutable
// versions requires exact encoded equality.
class EtherConnectorWindow {
 public:
  enum class Read { Failed, Decoded, Hit, SharedHit };
  static constexpr std::size_t kSets = 4, kWays = 2;
  static constexpr std::size_t kPayloadBytes =
      kSets * kWays * (2 * EtherPageConnector::kFragmentBytes - 1);

  Read read(EtherPageConnector::CompressedFragment fragment, std::uint64_t coordinate,
            std::size_t offset, std::uint8_t* output, std::size_t count) noexcept {
    constexpr auto kFragmentBytes = EtherPageConnector::kFragmentBytes;
    if (!fragment.decode || !fragment.data || !fragment.bytes || fragment.bytes >= kFragmentBytes ||
        offset > kFragmentBytes || count > kFragmentBytes - offset || !output) return Read::Failed;

    auto& set = sets_[(fragment.fingerprint ^ (fragment.fingerprint >> 32)) % kSets];
    for (std::size_t way = 0; way < kWays; ++way) {
      auto& line = set.lines[way];
      if (line.bytes != fragment.bytes || line.fingerprint != fragment.fingerprint ||
          line.decode != fragment.decode) continue;
      const bool same_version = fragment.version_ && line.version == fragment.version_;
      if (!same_version && std::memcmp(line.encoded.data(), fragment.data, fragment.bytes)) continue;
      const auto result = line.coordinate == coordinate ? Read::Hit : Read::SharedHit;
      std::memcpy(output, line.decoded.data() + offset, count);
      line.version = fragment.version_;
      set.last_used = way;
      return result;
    }

    const auto replacement = (set.last_used + 1) % kWays;
    auto& line = set.lines[replacement];
    line.bytes = 0;
    if (!EtherPageConnector::decompress(fragment, line.decoded.data())) return Read::Failed;
    std::memcpy(line.encoded.data(), fragment.data, fragment.bytes);
    line.bytes = fragment.bytes;
    line.fingerprint = fragment.fingerprint;
    line.coordinate = coordinate;
    line.version = fragment.version_;
    line.decode = fragment.decode;
    set.last_used = replacement;
    std::memcpy(output, line.decoded.data() + offset, count);
    return Read::Decoded;
  }

 private:
  struct Line {
    std::array<std::uint8_t, EtherPageConnector::kFragmentBytes> decoded;
    std::array<std::uint8_t, EtherPageConnector::kFragmentBytes - 1> encoded;
    std::size_t bytes = 0;
    std::uint64_t fingerprint = 0, coordinate = 0, version = 0;
    EtherPageConnector::Codec::Transform decode = nullptr;
  };
  struct Set {
    std::array<Line, kWays> lines;
    std::size_t last_used = 0;
  };
  std::array<Set, kSets> sets_;
};

}  // namespace cosmic_pc
