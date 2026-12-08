namespace aes_ni {
using Bytes = std::array<std::uint8_t, 16>;
constexpr auto byte_ones = UINT64_C(0x0101010101010101);
constexpr auto low_seven = byte_ones * 0x7f;

inline std::uint64_t double_bytes(std::uint64_t bytes) noexcept {
  // Reduce each GF(2^8) lane independently by x^8 + x^4 + x^3 + x + 1.
  return ((bytes & low_seven) << 1) ^ (((bytes >> 7) & byte_ones) * 0x1b);
}

inline std::uint64_t multiply_bytes(std::uint64_t left, std::uint64_t right) noexcept {
  std::uint64_t product = 0;
  for (unsigned bit = 0; bit < 8; ++bit) {
    product ^= left & ((right & byte_ones) * 0xff);
    left = double_bytes(left);
    right = (right >> 1) & low_seven;
  }
  return product;
}

inline std::uint64_t invert_bytes(std::uint64_t value) noexcept {
  // Fermat inversion, including zero -> zero. Fixed operations avoid secret-indexed tables.
  const auto square = [](std::uint64_t x) { return multiply_bytes(x, x); };
  const auto a2 = square(value);
  const auto a3 = multiply_bytes(a2, value);
  const auto a6 = square(a3);
  const auto a12 = square(a6);
  const auto a15 = multiply_bytes(a12, a3);
  const auto a240 = square(square(square(square(a15))));
  return multiply_bytes(multiply_bytes(a240, a12), a2);
}

inline std::uint64_t rotate_bytes(std::uint64_t value, unsigned bits) noexcept {
  const auto low = byte_ones * ((1U << bits) - 1U);
  return ((value << bits) & ~low) | ((value >> (8 - bits)) & low);
}

inline std::uint64_t substitute(std::uint64_t value, bool inverse) noexcept {
  if (inverse) {
    const auto affine = rotate_bytes(value, 1) ^ rotate_bytes(value, 3) ^
                        rotate_bytes(value, 6) ^ (byte_ones * 0x05);
    return invert_bytes(affine);
  }
  const auto reciprocal = invert_bytes(value);
  return reciprocal ^ rotate_bytes(reciprocal, 1) ^ rotate_bytes(reciprocal, 2) ^
         rotate_bytes(reciprocal, 3) ^ rotate_bytes(reciprocal, 4) ^ (byte_ones * 0x63);
}

inline void mix_columns(Bytes& state, bool inverse) noexcept {
  const auto twice = [](unsigned byte) { return unsigned(double_bytes(byte)); };
  for (unsigned offset = 0; offset < state.size(); offset += 4) {
    unsigned a = state[offset], b = state[offset + 1];
    unsigned c = state[offset + 2], d = state[offset + 3];
    if (inverse) {
      // InvMixColumns equals MixColumns after adding 4(a+c) and 4(b+d) to opposing rows.
      const auto ac = twice(twice(a ^ c)), bd = twice(twice(b ^ d));
      a ^= ac; c ^= ac;
      b ^= bd; d ^= bd;
    }
    const auto sum = a ^ b ^ c ^ d;
    state[offset] = std::uint8_t(a ^ sum ^ twice(a ^ b));
    state[offset + 1] = std::uint8_t(b ^ sum ^ twice(b ^ c));
    state[offset + 2] = std::uint8_t(c ^ sum ^ twice(c ^ d));
    state[offset + 3] = std::uint8_t(d ^ sum ^ twice(d ^ a));
  }
}
} // namespace aes_ni

inline void Cpu::aes_extension(unsigned opcode_map, unsigned opcode) {
  if (!windows_x64_profile_ || !operand_override_ || repeat_)
    fail("AES-NI is unavailable or has an invalid mandatory prefix", FaultCode::InvalidInstruction);
  require_sse_state();
  const auto operands = modrm();
  require_xmm(operands.reg);
  // Fetch the immediate before resolving a RIP-relative memory source.
  const bool keygen = opcode_map == 0x3a;
  const unsigned rcon = keygen ? fetch8() : 0;
  const auto source = read_xmm_operand(operands.rm, true);
  aes_ni::Bytes result{};
  if (keygen) {
    const auto words = packed_lane(source, 4, 4) | (packed_lane(source, 12, 4) << 32);
    const auto substituted = aes_ni::substitute(words, false);
    for (unsigned i = 0; i < 2; ++i) {
      const auto word = std::uint32_t(substituted >> (32 * i));
      const auto rotated = (word >> 8) | (word << 24);
      packed_set(result, 8 * i, 4, word);
      packed_set(result, 8 * i + 4, 4, rotated ^ rcon);
    }
  } else if (opcode == 0xdb) { // AESIMC
    result = source;
    aes_ni::mix_columns(result, true);
  } else {
    const bool inverse = opcode == 0xde || opcode == 0xdf;
    const bool last = opcode == 0xdd || opcode == 0xdf;
    const auto& state = xmm[operands.reg];
    const unsigned direction = inverse ? 3 : 1;
    for (unsigned column = 0; column < 4; ++column)
      for (unsigned row = 0; row < 4; ++row)
        result[4 * column + row] = state[4 * ((column + row * direction) & 3U) + row];
    for (unsigned offset = 0; offset < result.size(); offset += 8)
      packed_set(result, offset, 8, aes_ni::substitute(packed_lane(result, offset, 8), inverse));
    if (!last) aes_ni::mix_columns(result, inverse);
    for (unsigned i = 0; i < result.size(); ++i) result[i] ^= source[i];
  }
  xmm[operands.reg] = result;
}
