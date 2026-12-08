#pragma once

#include "ether_coordinate_field.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace cosmic_pc {

// A word is a field value mixed with the contributions selected by its
// coefficient. Each coordinate selects vectors in the same stored tile.
class EtherFieldFragment {
 public:
  static constexpr std::size_t kBytes = 1024;
  using Rule = mundo_x::EtherCoordinateRule;

  // The full-width basis keeps one independent coefficient per bit. Its
  // generated origin also works on pages whose guest reset rule is zero.
  static Rule full_basis(Rule origin) noexcept {
    return {origin.value ^ 0xdacbe722956f41e7ULL, origin.generated() ? origin.coordinate : 0};
  }

  // The same XOR operation commits coefficients and projects byte ranges.
  // Input and output may be the same range.
  static void project(Rule basis, std::size_t offset, const std::uint8_t* input,
                      std::uint8_t* output, std::size_t count) noexcept {
    while (count) {
      const auto inside = offset % kWordBytes;
      const auto part = std::min(count, kWordBytes - inside);
      const auto mask = basis.word(offset / kWordBytes) >> (8 * inside);
      store_value(output, load_value(input, part) ^ mask, part);
      input += part;
      output += part;
      offset += part;
      count -= part;
    }
  }

  static std::optional<std::size_t> translate(const std::uint8_t* input, Rule field,
      std::size_t first_word, std::uint8_t* output, std::size_t capacity) noexcept {
    if (!input || !output || capacity < kIndexBytes) return std::nullopt;
    std::array<std::uint8_t, kTileBytes> tile;
    std::size_t used = kIndexBytes;
    for (std::size_t i = 0; i < kTiles; ++i) {
      const auto length = encode_tile(input + i * kTileBytes, field, first_word + i * kWords,
                                      capacity - used, tile.data());
      if (length > capacity - used) return std::nullopt;
      if (length < kTileBytes) std::memcpy(output + used, tile.data(), length);
      used += length;
      const auto end = static_cast<std::uint16_t>(used);
      std::memcpy(output + i * sizeof(end), &end, sizeof(end));
    }
    // The full-width tiles need coefficients only if this fragment fits.
    std::size_t start = kIndexBytes;
    for (std::size_t i = 0; i < kTiles; ++i) {
      const auto end = tile_end(output, i);
      if (end - start == kTileBytes)
        project(full_basis(field), first_word * kWordBytes + i * kTileBytes,
                input + i * kTileBytes, output + start, kTileBytes);
      start = end;
    }
    return used;
  }

  static bool read(const std::uint8_t* state, std::size_t length, Rule field,
      std::size_t first_word, std::size_t offset, std::uint8_t* output, std::size_t count) noexcept {
    if (offset > kBytes || count > kBytes - offset || (count && !output)) return false;
    if (!count) return true;
    if (!state || length < kIndexBytes) return false;
    while (count) {
      const auto tile = offset / kTileBytes;
      const auto inside = offset % kTileBytes;
      const auto part = std::min(count, kTileBytes - inside);
      const auto begin = tile ? tile_end(state, tile - 1) : kIndexBytes;
      const auto end = tile_end(state, tile);
      if (begin < kIndexBytes || end <= begin || end > length || end - begin > kTileBytes) return false;
      if (end - begin == kTileBytes)
        project(full_basis(field), first_word * kWordBytes + offset, state + begin + inside, output, part);
      else if (!read_tile(state + begin, end - begin, field, first_word + tile * kWords, inside, output, part))
        return false;
      offset += part;
      output += part;
      count -= part;
    }
    return true;
  }

 private:
  static constexpr std::size_t kWordBytes = sizeof(std::uint64_t);
  static constexpr std::size_t kTileBytes = 256;
  static constexpr std::size_t kWords = kTileBytes / kWordBytes;
  static constexpr std::size_t kTiles = kBytes / kTileBytes;
  static constexpr std::size_t kIndexBytes = kTiles * sizeof(std::uint16_t);
  static constexpr std::uint8_t kContiguous = 0x80, kConstant = 0x40, kWidthMask = 0x3f;
  using Words = std::array<std::uint64_t, kWords>;

  static std::size_t tile_end(const std::uint8_t* state, std::size_t tile) noexcept {
    std::uint16_t end;
    std::memcpy(&end, state + tile * sizeof(end), sizeof(end));
    return end;
  }

  static unsigned first_bit(std::uint64_t value) noexcept {
#if defined(__GNUC__) || defined(__clang__)
    return static_cast<unsigned>(__builtin_ctzll(value));
#else
    unsigned bit = 0;
    while ((value & 1) == 0) { ++bit; value >>= 1; }
    return bit;
#endif
  }

  static unsigned last_bit(std::uint64_t value) noexcept {
#if defined(__GNUC__) || defined(__clang__)
    return 63U - static_cast<unsigned>(__builtin_clzll(value));
#else
    unsigned bit = 0;
    while (value >>= 1) ++bit;
    return bit;
#endif
  }

  static std::uint64_t load_value(const std::uint8_t* source, std::size_t count = kWordBytes) noexcept {
    std::uint64_t value = 0;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    std::memcpy(&value, source, count);
#else
    for (std::size_t i = 0; i < count; ++i) value |= std::uint64_t{source[i]} << (8 * i);
#endif
    return value;
  }

  static void store_value(std::uint8_t* output, std::uint64_t value, std::size_t count = kWordBytes) noexcept {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    std::memcpy(output, &value, count);
#else
    for (std::size_t i = 0; i < count; ++i) output[i] = static_cast<std::uint8_t>(value >> (8 * i));
#endif
  }

  static std::size_t coefficient_bytes(unsigned width) noexcept { return kWords * width / 8; }

  static void store_coefficients(const Words& words, unsigned width, std::uint8_t* output) noexcept {
    std::memset(output, 0, coefficient_bytes(width));
    for (std::size_t i = 0; i < words.size(); ++i) {
      auto pos = i * width;
      auto bits = width;
      auto value = words[i];
      while (bits) {
        const auto shift = static_cast<unsigned>(pos % 8);
        const auto part = std::min(bits, 8U - shift);
        output[pos / 8] |= static_cast<std::uint8_t>(value << shift);
        pos += part;
        bits -= part;
        value >>= part;
      }
    }
  }

  static std::uint64_t coefficient(const std::uint8_t* data, unsigned width, std::size_t word) noexcept {
    const auto bit = word * width;
    const auto skip = static_cast<unsigned>(bit % 8);
    const auto bytes = (skip + width + 7) / 8;
    const auto* source = data + bit / 8;
    auto value = load_value(source, std::min<std::size_t>(bytes, kWordBytes)) >> skip;
    if (bytes > kWordBytes) value |= std::uint64_t{source[kWordBytes]} << (64 - skip);
    return value & ((std::uint64_t{1} << width) - 1);
  }

  static bool projected_rank_exceeds(const Words& residual, unsigned limit) noexcept {
    // Dropping the high bits can only reduce rank. The 32-bit projection
    // can rule out a basis without constructing its 64-bit coefficients.
    std::array<std::uint32_t, kWords> rows;
    for (std::size_t i = 0; i < rows.size(); ++i) rows[i] = static_cast<std::uint32_t>(residual[i]);
    unsigned rank = 0;
    for (std::size_t i = 0; i < rows.size(); ++i) {
      const auto value = rows[i];
      if (!value) continue;
      if (++rank > limit) return true;
      const auto pivot = value & (std::uint32_t{0} - value);
      auto j = i + 1;
#if defined(__aarch64__) && defined(__ARM_NEON)
      const auto pivot_bits = vdupq_n_u32(pivot);
      const auto contribution = vdupq_n_u32(value);
      for (; j + 3 < rows.size(); j += 4) {
        const auto pending = vld1q_u32(rows.data() + j);
        const auto picks = vtstq_u32(pending, pivot_bits);
        vst1q_u32(rows.data() + j, veorq_u32(pending, vandq_u32(picks, contribution)));
      }
#endif
      for (; j < rows.size(); ++j) {
        const auto mask = std::uint32_t{0} - std::uint32_t((rows[j] & pivot) != 0);
        rows[j] ^= value & mask;
      }
    }
    return false;
  }

  static std::size_t basis_for(const Words& residual, unsigned limit, Words& vectors,
                               Words& coefficients) noexcept {
    auto rows = residual;
    coefficients.fill(0);
    unsigned rank = 0;
    // Each pending row is the original word XOR the selected contributions.
    // Eliminate the new pivot across later rows while the vector is live.
    for (std::size_t i = 0; i < rows.size(); ++i) {
      const auto value = rows[i];
      if (!value) continue;
      if (rank == limit) return kWords + 1;
      vectors[rank] = value;
      const auto selection = std::uint64_t{1} << rank++;
      coefficients[i] |= selection;
      const auto pivot = std::uint64_t{1} << last_bit(value);
      auto j = i + 1;
#if defined(__aarch64__) && defined(__ARM_NEON)
      const auto pivot_bits = vdupq_n_u64(pivot);
      const auto contribution = vdupq_n_u64(value);
      const auto contribution_index = vdupq_n_u64(selection);
      for (; j + 1 < rows.size(); j += 2) {
        const auto pending = vld1q_u64(rows.data() + j);
        const auto picks = vtstq_u64(pending, pivot_bits);
        vst1q_u64(rows.data() + j, veorq_u64(pending, vandq_u64(picks, contribution)));
        const auto prior = vld1q_u64(coefficients.data() + j);
        vst1q_u64(coefficients.data() + j, vorrq_u64(prior, vandq_u64(picks, contribution_index)));
      }
#endif
      for (; j < rows.size(); ++j) {
        const auto mask = std::uint64_t{0} - std::uint64_t((rows[j] & pivot) != 0);
        rows[j] ^= value & mask;
        coefficients[j] |= selection & mask;
      }
    }
    return rank;
  }

  static void consider(const Words& words, Rule seed, std::size_t first_word, bool constant,
                       std::uint8_t* output, std::size_t& best) noexcept {
    const auto base_bytes = constant ? kWordBytes : 0;
    const auto header = 1 + base_bytes;
    if (best <= header) return;
    Words residual;
    std::uint64_t variable = 0;
    for (std::size_t i = 0; i < kWords; ++i) {
      residual[i] = words[i] ^ seed.word(first_word + i);
      variable |= residual[i];
    }
    const auto constant_flag = constant ? kConstant : std::uint8_t{0};
    if (variable == 0) {
      output[0] = constant_flag;
      if (constant) store_value(output + 1, seed.value ^ full_basis({}).word(first_word));
      best = header;
      return;
    }

    const auto shift = first_bit(variable);
    const auto width = last_bit(variable) + 1 - shift;
    const auto contiguous_bytes = header + 1 + coefficient_bytes(width);
    if (width < 64 && contiguous_bytes < best) {
      Words values;
      for (std::size_t i = 0; i < kWords; ++i) values[i] = residual[i] >> shift;
      output[0] = static_cast<std::uint8_t>(constant_flag | kContiguous | width);
      output[1] = static_cast<std::uint8_t>(shift);
      if (constant) store_value(output + 2, seed.value ^ full_basis({}).word(first_word));
      store_coefficients(values, width, output + header + 1);
      best = contiguous_bytes;
    }

    constexpr auto contribution_bytes = kWordBytes + kWords / 8;
    const auto limit = static_cast<unsigned>((best - header - 1) / contribution_bytes);
    if (!limit || (width == 64 && projected_rank_exceeds(residual, limit))) return;
    Words basis, selections;
    const auto rank = basis_for(residual, limit, basis, selections);
    if (rank > limit) return;
    output[0] = static_cast<std::uint8_t>(constant_flag | rank);
    if (constant) store_value(output + 1, seed.value ^ full_basis({}).word(first_word));
    for (std::size_t i = 0; i < rank; ++i) store_value(output + header + i * kWordBytes, basis[i]);
    store_coefficients(selections, static_cast<unsigned>(rank), output + header + rank * kWordBytes);
    best = header + rank * contribution_bytes;
  }

  static std::size_t encode_tile(const std::uint8_t* input, Rule field, std::size_t first_word,
                                 std::size_t available, std::uint8_t* output) noexcept {
    Words words;
    for (std::size_t i = 0; i < kWords; ++i) words[i] = load_value(input + i * kWordBytes);
    // kTileBytes denotes a full tile. With a smaller budget, an unchanged
    // ceiling is strictly above the bytes the caller can still retain.
    auto size = available < kTileBytes ? available + 1 : kTileBytes;
    consider(words, field, first_word, false, output, size);
    if (field.generated() || words.front() != field.value)
      consider(words, Rule{words.front()}, first_word, true, output, size);
    return size;
  }

  static bool read_tile(const std::uint8_t* tile, std::size_t length, Rule field,
      std::size_t first_word, std::size_t offset, std::uint8_t* output, std::size_t count) noexcept {
    const auto tag = tile[0];
    const auto width = static_cast<unsigned>(tag & kWidthMask);
    const bool contiguous = tag & kContiguous, constant = tag & kConstant;
    const auto header = 1 + (contiguous ? 1 : 0) + (constant ? kWordBytes : 0);
    const auto vectors = contiguous ? std::size_t{0} : width * kWordBytes;
    if (length != header + vectors + coefficient_bytes(width)) return false;
    const auto shift = contiguous ? static_cast<unsigned>(tile[1]) : 0;
    if (shift + width > 64 || (contiguous && !width)) return false;
    if (constant) field = Rule{load_value(tile + 1 + (contiguous ? 1 : 0)) ^ full_basis({}).word(first_word)};
    if (!width) {
      field.read(first_word * kWordBytes + offset, output, count);
      return true;
    }
    const auto* basis = tile + header;
    const auto* codes = basis + vectors;
    while (count) {
      const auto word = offset / kWordBytes;
      const auto inside = offset % kWordBytes;
      const auto part = std::min(count, kWordBytes - inside);
      auto selected = coefficient(codes, width, word);
      auto result = field.word(first_word + word);
      if (contiguous) result ^= selected << shift;
      else while (selected) {
        result ^= load_value(basis + first_bit(selected) * kWordBytes);
        selected &= selected - 1;
      }
      store_value(output, result >> (8 * inside), part);
      offset += part;
      output += part;
      count -= part;
    }
    return true;
  }
};

}  // namespace cosmic_pc
