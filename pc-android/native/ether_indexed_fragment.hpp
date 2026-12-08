#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>

namespace cosmic_pc {

// Translate LZ4's matches while compacting the page. The retained form has
// a sorted table of coordinate spans and their literals, or an index into
// the packed tokens when that is smaller. Both formats address subranges.
class EtherIndexedFragment {
 public:
  static constexpr std::size_t kBytes = 1024;

  static std::optional<std::size_t> translate_lz4(const std::uint8_t* input, std::size_t count,
      std::uint8_t* output, std::size_t capacity) noexcept {
    if (!input || !output || !count || count >= kBytes || capacity < kHeaderBytes) return std::nullopt;
    std::array<std::uint8_t, kBytes> literals;
    std::array<std::uint16_t, kBytes> origin;
    std::size_t literal_count = 0;
    Anchors anchors;
    bool bounded = true;
    if (!resolve_origins(input, count, origin, literals, literal_count, anchors, bounded)) return std::nullopt;

    const auto packed_size = kTokenBytes + count;
    const bool packed_fits = bounded && packed_size <= capacity;
    const auto span_capacity = packed_fits ? packed_size : capacity;
    if (auto flat = write_spans(origin, literals.data(), literal_count, output, span_capacity)) return flat;
    if (!packed_fits) return std::nullopt;
    const auto header = kTokenIndex;
    std::memcpy(output, &header, kHeaderBytes);
    std::memcpy(output + kHeaderBytes, anchors.data(), kAnchorBytes);
    std::memcpy(output + kTokenBytes, input, count);
    return packed_size;
  }

  // The owner verifies the generated representation before making it
  // authoritative. Materialization writes to the requested destination only.
  static bool read(const std::uint8_t* indexed, std::size_t length, std::size_t offset,
                   std::uint8_t* destination, std::size_t count) noexcept {
    if (offset > kBytes || count > kBytes - offset || !destination) return false;
    if (!count) return true;
    if (!indexed || length < kHeaderBytes) return false;
    std::uint16_t header;
    std::memcpy(&header, indexed, kHeaderBytes);
    if (header == kTokenIndex)
      return length > kTokenBytes && read_tokens(indexed, length, offset, destination, count);
    if (!header || header > (length - kHeaderBytes) / kSpanBytes) return false;
    read_spans(indexed + kHeaderBytes, header, offset, destination, count);
    return true;
  }

 private:
  static constexpr std::size_t kHeaderBytes = sizeof(std::uint16_t);
  static constexpr std::size_t kSpanBytes = sizeof(std::uint32_t);
  static constexpr unsigned kCoordinateBits = 10;
  static constexpr std::size_t kAnchorStride = 128;
  static constexpr unsigned kMaxReferenceDepth = 12;
  static constexpr std::uint16_t kTokenIndex = UINT16_MAX;
  static_assert(kBytes == (1U << kCoordinateBits) && kBytes % kAnchorStride == 0);
  struct Anchor {
    std::uint16_t input, output;
  };
  using Anchors = std::array<Anchor, kBytes / kAnchorStride>;
  static constexpr std::size_t kAnchorBytes = sizeof(Anchors);
  static constexpr std::size_t kTokenBytes = kHeaderBytes + kAnchorBytes;

  struct Sequence {
    std::size_t start, literal_offset, literals, distance, match;
    std::size_t match_start() const noexcept { return start + literals; }
    std::size_t end() const noexcept { return match_start() + match; }
  };

  static std::optional<std::size_t> write_spans(const std::array<std::uint16_t, kBytes>& origin,
      const std::uint8_t* literals, std::size_t literal_count, std::uint8_t* output, std::size_t capacity) noexcept {
    if (literal_count > capacity - kHeaderBytes) return std::nullopt;
    const auto capacity_for_spans = capacity - kHeaderBytes - literal_count;
    std::size_t spans = 0;
    std::size_t start = 0;
    while (start < kBytes) {
      const auto source = origin[start];
      std::size_t length = 1;
      while (start + length < kBytes && origin[start + length] == source + length) ++length;

      std::size_t period = 0;
      if (start + length < kBytes && origin[start + length] == source) {
        period = length;
        do { ++length; }
        while (start + length < kBytes && origin[start + length] == source + length % period);
      }
      if (spans == capacity_for_spans / kSpanBytes) return std::nullopt;
      const auto span = static_cast<std::uint32_t>(start | (std::size_t{source} << kCoordinateBits) |
                                                   (period << (2 * kCoordinateBits)));
      std::memcpy(output + kHeaderBytes + spans * kSpanBytes, &span, kSpanBytes);
      ++spans;
      start += length;
    }
    const auto span_count = static_cast<std::uint16_t>(spans);
    std::memcpy(output, &span_count, kHeaderBytes);
    const auto index_bytes = kHeaderBytes + spans * kSpanBytes;
    std::memcpy(output + index_bytes, literals, literal_count);
    return index_bytes + literal_count;
  }

  static void read_spans(const std::uint8_t* table, std::uint16_t spans, std::size_t offset,
                         std::uint8_t* destination, std::size_t count) noexcept {
    const auto* literals = table + std::size_t{spans} * kSpanBytes;

    std::size_t low = 0, high = spans;
    while (low + 1 < high) {
      const auto middle = low + (high - low) / 2;
      if (coordinate(load_span(table, middle)) <= offset) low = middle;
      else high = middle;
    }
    auto index = low;
    while (count) {
      const auto span = load_span(table, index);
      const auto end = index + 1 < spans ? coordinate(load_span(table, index + 1)) : kBytes;
      const auto part = std::min(count, end - offset);
      const auto* source = literals + coordinate(span >> kCoordinateBits);
      const auto period = coordinate(span >> (2 * kCoordinateBits));
      const auto in_span = offset - coordinate(span);
      if (period) read_periodic(source, period, in_span, destination, part);
      else std::memcpy(destination, source + in_span, part);
      destination += part;
      offset += part;
      count -= part;
      ++index;
    }
  }

  static std::size_t coordinate(std::uint32_t span) noexcept { return span & (kBytes - 1); }

  static std::uint32_t load_span(const std::uint8_t* table, std::size_t index) noexcept {
    std::uint32_t span;
    std::memcpy(&span, table + index * kSpanBytes, kSpanBytes);
    return span;
  }

  static bool extend_length(const std::uint8_t* input, std::size_t count, std::size_t& cursor,
                            std::size_t& length) noexcept {
    unsigned extra;
    do {
      if (cursor == count) return false;
      extra = input[cursor++];
      if (extra > kBytes - length) return false;
      length += extra;
    } while (extra == 255);
    return true;
  }

  static bool parse_sequence(const std::uint8_t* input, std::size_t count, std::size_t& cursor,
                             std::size_t start, Sequence& sequence) noexcept {
    if (cursor >= count || start > kBytes) return false;
    const auto token = input[cursor++];
    auto length = std::size_t(token >> 4);
    if (length == 15 && !extend_length(input, count, cursor, length)) return false;
    if (length > count - cursor || length > kBytes - start) return false;
    sequence = {start, cursor, length, 0, 0};
    cursor += length;
    if (cursor == count) return sequence.end() == kBytes;
    if (count - cursor < 2) return false;
    sequence.distance = std::size_t(input[cursor]) | (std::size_t(input[cursor + 1]) << 8);
    cursor += 2;
    if (!sequence.distance || sequence.distance > sequence.match_start()) return false;
    sequence.match = std::size_t(token & 15) + 4;
    if (sequence.match == 19 && !extend_length(input, count, cursor, sequence.match)) return false;
    return sequence.end() <= kBytes;
  }

  static bool resolve_origins(const std::uint8_t* input, std::size_t count,
      std::array<std::uint16_t, kBytes>& origin, std::array<std::uint8_t, kBytes>& literals,
      std::size_t& literal_count, Anchors& anchors, bool& bounded) noexcept {
    std::array<std::uint8_t, kBytes> depths;
    std::size_t cursor = 0, produced = 0, bucket = 0;
    while (cursor < count) {
      const auto anchor = Anchor{static_cast<std::uint16_t>(cursor), static_cast<std::uint16_t>(produced)};
      Sequence sequence;
      if (!parse_sequence(input, count, cursor, produced, sequence)) return false;
      while (bucket < anchors.size() && bucket * kAnchorStride < sequence.end()) anchors[bucket++] = anchor;

      std::memcpy(literals.data() + literal_count, input + sequence.literal_offset, sequence.literals);
      for (std::size_t i = 0; i < sequence.literals; ++i) {
        origin[produced + i] = static_cast<std::uint16_t>(literal_count + i);
        depths[produced + i] = 0;
      }
      literal_count += sequence.literals;
      const auto match = sequence.match_start();
      for (std::size_t i = 0; i < sequence.match; ++i) {
        const auto previous = match - sequence.distance + (i < sequence.distance ? i : i % sequence.distance);
        origin[match + i] = origin[previous];
        const auto depth = unsigned(depths[previous]) + 1;
        if (depth > kMaxReferenceDepth) bounded = false;
        depths[match + i] = static_cast<std::uint8_t>(std::min(depth, kMaxReferenceDepth + 1));
      }
      produced = sequence.end();
    }
    return produced == kBytes && bucket == anchors.size();
  }

  // Follow an indexed match to an earlier coordinate without expanding an
  // intermediate span. The size of each copy is bounded by the caller.
  static bool read_tokens(const std::uint8_t* indexed, std::size_t length, std::size_t offset,
                          std::uint8_t* destination, std::size_t count) noexcept {
    const auto* input = indexed + kTokenBytes;
    const auto* first_destination = destination;
    const auto first_offset = offset;
    while (count) {
      auto source = offset;
      auto part = count;
      auto fill_count = std::size_t{0};
      for (;;) {
        // Reuse an earlier byte only within this exact caller-owned output.
        if (source >= first_offset && source < offset) {
          part = std::min(part, offset - source);
          std::memcpy(destination, first_destination + source - first_offset, part);
          break;
        }
        Anchor anchor;
        std::memcpy(&anchor, indexed + kHeaderBytes + (source / kAnchorStride) * sizeof(Anchor), sizeof(Anchor));
        auto cursor = std::size_t{anchor.input};
        auto start = std::size_t{anchor.output};
        Sequence sequence;
        do {
          // Every sequence and anchor was verified at compaction.
          if (!parse_sequence(input, length - kTokenBytes, cursor, start, sequence)) return false;
          start = sequence.end();
        } while (source >= start);
        if (source < sequence.match_start()) {
          part = std::min(part, sequence.match_start() - source);
          std::memcpy(destination, input + sequence.literal_offset + (source - sequence.start), part);
          break;
        }
        part = std::min(part, sequence.end() - source);
        if (sequence.distance == 1 && !fill_count) fill_count = part;
        const auto relative = source - sequence.match_start();
        const auto phase = relative < sequence.distance ? relative : relative % sequence.distance;
        part = std::min(part, sequence.distance - phase);
        source = sequence.match_start() - sequence.distance + phase;
      }
      if (fill_count) {
        std::memset(destination, destination[0], fill_count);
        part = fill_count;
      }
      offset += part;
      destination += part;
      count -= part;
    }
    return true;
  }

  static void read_periodic(const std::uint8_t* source, std::size_t period, std::size_t offset,
                            std::uint8_t* destination, std::size_t count) noexcept {
    if (period == 1) {
      std::memset(destination, source[0], count);
      return;
    }
    const auto phase = offset < period ? offset : offset % period;
    const auto first_period = std::min(period, count);
    const auto first = std::min(period - phase, first_period);
    std::memcpy(destination, source + phase, first);
    if (first < first_period) std::memcpy(destination + first, source, first_period - first);
    for (auto written = first_period; written < count;) {
      const auto part = std::min(written, count - written);
      std::memcpy(destination + written, destination, part);
      written += part;
    }
  }
};

}  // namespace cosmic_pc
