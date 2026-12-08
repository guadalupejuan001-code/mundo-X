#pragma once

#include "ether_coordinate_field.hpp"
#include "ether_field_fragment.hpp"
#include "ether_indexed_fragment.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace cosmic_pc {

class EtherConnectorWindow;

// A compact, immutable block of four independently decodable fragments.
// This is a representation of committed ordinary bytes in the Éter field.
class EtherPageConnector {
 public:
  static constexpr std::size_t kPageBytes = 4096;
  static constexpr std::size_t kFragmentBytes = 1024;
  static constexpr std::size_t kFragments = kPageBytes / kFragmentBytes;
  struct Codec {
    using Transform = int (*)(const char*, char*, int, int);
    Transform encode;
    Transform decode;
  };
  using Rule = mundo_x::EtherCoordinateRule;
  enum class FragmentKind { Seed, Literal, Indexed, Field, Compressed };
  enum class ReadMode { DecodeWindow, Materialize, FieldCache };
  struct CompressedFragment {
    const std::uint8_t* const data;
    const std::size_t bytes;
    const std::uint64_t fingerprint;
    const Codec::Transform decode;

    CompressedFragment(const std::uint8_t* data, std::size_t bytes,
                       std::uint64_t fingerprint, Codec::Transform decode) noexcept
        : data(data), bytes(bytes), fingerprint(fingerprint), decode(decode) {}

   private:
    friend class EtherPageConnector;
    friend class EtherConnectorWindow;
    std::uint64_t version_ = 0;
  };

  static std::unique_ptr<const EtherPageConnector> translate(const std::uint8_t* input,
      Codec codec, std::size_t max_retained, std::optional<Rule> origin = std::nullopt,
      ReadMode mode = ReadMode::DecodeWindow) {
    const auto direct = mode != ReadMode::DecodeWindow;
    const auto field_cache = mode == ReadMode::FieldCache;
    if (!input || (!field_cache && !codec.encode) || (!direct && !codec.decode) ||
        max_retained <= sizeof(EtherPageConnector)) return {};
    static_assert(EtherIndexedFragment::kBytes == kFragmentBytes);
    static_assert(EtherFieldFragment::kBytes == kFragmentBytes);
    if (field_cache && !origin) origin.emplace();
    std::array<std::uint8_t, kPageBytes> bytes;
    std::array<std::uint8_t, kFragmentBytes> lz4;
    std::array<std::uint8_t, kFragmentBytes> patches;
    std::array<std::uint16_t, kFragments> ends;
    std::array<std::uint64_t, kFragments> fingerprints{};
    unsigned seed_mask = 0, indexed_mask = 0, field_mask = 0;
    std::size_t used = 0;
    for (std::size_t i = 0; i < kFragments; ++i) {
      const auto* source = input + i * kFragmentBytes;
      auto* target = bytes.data() + used;
      if (field_cache) {
        if (encode_changes(*origin, i, source, 1, patches.data())) {
          seed_mask |= 1U << i;
        } else {
          const auto remaining = max_retained - sizeof(EtherPageConnector) - used;
          const auto field = EtherFieldFragment::translate(source, *origin, i * kFragmentBytes / kWordBytes,
              target, std::min(kFragmentBytes - 1, remaining));
          if (!field && remaining < kFragmentBytes) return {};
          field_mask |= 1U << i;
          used += field.value_or(kFragmentBytes);
        }
        ends[i] = static_cast<std::uint16_t>(used);
        continue;
      }
      auto* encoded = direct ? lz4.data() : target;
      const auto packed = codec.encode(reinterpret_cast<const char*>(source),
          reinterpret_cast<char*>(encoded), kFragmentBytes, kFragmentBytes - 1);
      const bool compressed = packed > 0 && packed < int(kFragmentBytes);
      const auto indexed = direct && compressed ?
          EtherIndexedFragment::translate_lz4(lz4.data(), static_cast<std::size_t>(packed), target, kFragmentBytes - 1) :
          std::nullopt;
      const auto fallback = compressed && !direct ? static_cast<std::size_t>(packed) : kFragmentBytes;
      const auto length = indexed.value_or(fallback);
      const auto changes = origin ? encode_changes(*origin, i, source, length, patches.data()) : std::nullopt;
      if (changes) {
        std::memcpy(target, patches.data(), *changes);
        used += *changes;
        seed_mask |= 1U << i;
      } else {
        if (indexed) indexed_mask |= 1U << i;
        else if (length == kFragmentBytes) std::memcpy(target, source, kFragmentBytes);
        else if (origin) fingerprints[i] = fingerprint(target, length);
        used += length;
      }
      ends[i] = static_cast<std::uint16_t>(used);
    }
    if (used + sizeof(EtherPageConnector) > max_retained) return {};
    if (field_cache) {
      for (std::size_t i = 0; i < kFragments; ++i) {
        const std::size_t start = i ? ends[i - 1] : 0;
        if ((field_mask & (1U << i)) && ends[i] - start == kFragmentBytes)
          EtherFieldFragment::project(EtherFieldFragment::full_basis(*origin), i * kFragmentBytes,
              input + i * kFragmentBytes, bytes.data() + start, kFragmentBytes);
      }
    }
    auto result = std::unique_ptr<const EtherPageConnector>(
        new EtherPageConnector(ends, {bytes.begin(), bytes.begin() + used}, codec.decode,
                               origin, seed_mask, indexed_mask, field_mask, fingerprints, mode));
    if (result->retained_bytes() > max_retained) return {};

    // Prove equality while the original is still authoritative. If the
    // transform fails, the page map never changes.
    std::array<std::uint8_t, kFragmentBytes> verified;
    for (std::size_t i = 0; i < kFragments; ++i) {
      if (!result->read_fragment(i, verified.data()) ||
          std::memcmp(verified.data(), input + i * kFragmentBytes, kFragmentBytes) != 0) return {};
    }
    return result;
  }

  std::size_t retained_bytes() const noexcept { return sizeof(*this) + bytes_.capacity(); }
  bool linked() const noexcept { return origin_.has_value(); }
  bool materialized_reads() const noexcept { return mode_ != ReadMode::DecodeWindow; }
  std::size_t seeded_fragments() const noexcept {
    return count_fragments(seed_mask_);
  }
  std::size_t indexed_fragments() const noexcept { return count_fragments(indexed_mask_); }
  std::size_t field_fragments() const noexcept { return count_fragments(field_mask_); }
  FragmentKind fragment_kind(std::size_t index) const noexcept {
    if (seed_mask_ & (1U << index)) return FragmentKind::Seed;
    if (field_mask_ & (1U << index)) return FragmentKind::Field;
    if (indexed_mask_ & (1U << index)) return FragmentKind::Indexed;
    return stored_length(index) == kFragmentBytes ? FragmentKind::Literal : FragmentKind::Compressed;
  }

  CompressedFragment compressed_fragment(std::size_t index) const noexcept {
    CompressedFragment fragment(bytes_.data() + start(index), stored_length(index), fingerprints_[index], decode_);
    if (version_) fragment.version_ = version_ + index;
    return fragment;
  }

  // Resolve only the requested part of a seed rule, literal or indexed span.
  bool read_addressable(std::size_t index, std::size_t offset,
                        std::uint8_t* output, std::size_t count) const noexcept {
    if (index >= kFragments || offset > kFragmentBytes || count > kFragmentBytes - offset ||
        (count && !output)) return false;
    if (!count) return true;
    if (field_mask_ & (1U << index)) {
      if (stored_length(index) == kFragmentBytes) {
        EtherFieldFragment::project(EtherFieldFragment::full_basis(*origin_), index * kFragmentBytes + offset,
                                    bytes_.data() + start(index) + offset, output, count);
        return true;
      }
      return EtherFieldFragment::read(bytes_.data() + start(index), stored_length(index), *origin_,
                                      index * kFragmentBytes / kWordBytes, offset, output, count);
    }
    if (indexed_mask_ & (1U << index)) {
      return EtherIndexedFragment::read(bytes_.data() + start(index), stored_length(index), offset, output, count);
    }
    if (!(seed_mask_ & (1U << index))) {
      std::memcpy(output, bytes_.data() + start(index) + offset, count);
      return true;
    }
    origin_->read(index * kFragmentBytes + offset, output, count);
    const auto length = stored_length(index);
    if (!length) return true;
    const auto* patches = bytes_.data() + start(index);
    std::size_t low = 0;
    auto high = length / kPatchBytes;
    const auto first_word = offset / kWordBytes;
    while (low < high) {
      const auto middle = low + (high - low) / 2;
      if (patches[middle * kPatchBytes] < first_word) low = middle + 1;
      else high = middle;
    }
    for (auto pos = low * kPatchBytes; pos < length; pos += kPatchBytes) {
      const auto word = std::size_t(patches[pos]) * kWordBytes;
      if (word >= offset + count) break;
      const auto first = std::max(offset, word);
      const auto last = std::min(offset + count, word + kWordBytes);
      std::memcpy(output + first - offset, patches + pos + 1 + first - word, last - first);
    }
    return true;
  }

  bool read_fragment(std::size_t index, std::uint8_t* output) const noexcept {
    if (index >= kFragments || !output) return false;
    if (fragment_kind(index) != FragmentKind::Compressed) return read_addressable(index, 0, output, kFragmentBytes);
    return decompress(compressed_fragment(index), output);
  }

  static bool decompress(CompressedFragment fragment, std::uint8_t* output) noexcept {
    if (!fragment.decode) return false;
    return fragment.decode(reinterpret_cast<const char*>(fragment.data), reinterpret_cast<char*>(output),
                           static_cast<int>(fragment.bytes), kFragmentBytes) == int(kFragmentBytes);
  }

 private:
  static constexpr std::size_t kWordBytes = sizeof(std::uint64_t);
  static constexpr std::size_t kPatchBytes = 1 + kWordBytes;
  static_assert(kFragmentBytes / kWordBytes <= 256);
  // A cached fragment can be a projection of the original field plus the
  // words a guest actually changed. Keep it when it is smaller than the
  // compressed/literal alternative. Byte order matches the field API.
  static std::optional<std::size_t> encode_changes(Rule origin, std::size_t index,
      const std::uint8_t* source, std::size_t limit, std::uint8_t* target) noexcept {
    std::size_t size = 0;
    std::array<std::uint8_t, kWordBytes> expected;
    for (std::size_t pos = 0; pos < kFragmentBytes; pos += kWordBytes) {
      origin.read(index * kFragmentBytes + pos, expected.data(), kWordBytes);
      if (std::memcmp(expected.data(), source + pos, kWordBytes) == 0) continue;
      if (size + kPatchBytes >= limit) return std::nullopt;
      target[size] = static_cast<std::uint8_t>(pos / kWordBytes);
      std::memcpy(target + size + 1, source + pos, kWordBytes);
      size += kPatchBytes;
    }
    return size;
  }

  static std::uint64_t fingerprint(const std::uint8_t* data, std::size_t length) noexcept {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (std::size_t i = 0; i < length; ++i) hash = (hash ^ data[i]) * 0x100000001b3ull;
    return hash;
  }

  static std::size_t count_fragments(unsigned mask) noexcept {
    std::size_t count = 0;
    for (std::size_t i = 0; i < kFragments; ++i) count += (mask >> i) & 1U;
    return count;
  }

  std::size_t start(std::size_t index) const noexcept { return index ? ends_[index - 1] : 0; }
  std::size_t stored_length(std::size_t index) const noexcept { return ends_[index] - start(index); }
  EtherPageConnector(std::array<std::uint16_t, kFragments> ends, std::vector<std::uint8_t> bytes,
                     Codec::Transform decode, std::optional<Rule> origin, unsigned seed_mask, unsigned indexed_mask,
                     unsigned field_mask, std::array<std::uint64_t, kFragments> fingerprints, ReadMode mode)
      : ends_(ends), bytes_(std::move(bytes)), decode_(mode == ReadMode::DecodeWindow ? decode : nullptr), origin_(origin),
        seed_mask_(seed_mask), indexed_mask_(indexed_mask), field_mask_(field_mask), mode_(mode), fingerprints_(fingerprints),
        version_(origin && mode == ReadMode::DecodeWindow ? next_version() : 0) {}

  // A version is assigned once to each immutable page. Contiguous tokens
  // distinguish its fragments even if the original guest address is reused.
  static std::uint64_t next_version() noexcept {
    static std::atomic<std::uint64_t> next{1};
    auto version = next.load(std::memory_order_relaxed);
    while (version <= std::numeric_limits<std::uint64_t>::max() - kFragments) {
      if (next.compare_exchange_weak(version, version + kFragments, std::memory_order_relaxed)) return version;
    }
    return 0;
  }

  std::array<std::uint16_t, kFragments> ends_;
  std::vector<std::uint8_t> bytes_;
  Codec::Transform decode_;
  std::optional<Rule> origin_;
  unsigned seed_mask_, indexed_mask_, field_mask_;
  ReadMode mode_;
  std::array<std::uint64_t, kFragments> fingerprints_;
  const std::uint64_t version_;
};

}  // namespace cosmic_pc
