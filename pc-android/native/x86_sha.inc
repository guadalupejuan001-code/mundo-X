inline void Cpu::sha_extension(unsigned opcode_map, unsigned opcode) {
  if (operand_override_ || repeat_)
    fail("SHA instruction has an invalid mandatory prefix", FaultCode::InvalidInstruction);
  require_sse_state();
  const auto operands = modrm();
  require_xmm(operands.reg);
  // The immediate is part of RIP-relative addressing for SHA1RNDS4.
  const bool sha1_rounds = opcode_map == 0x3a;
  const unsigned function = sha1_rounds ? fetch8() & 3U : 0;
  const auto source = read_xmm_operand(operands.rm, true);
  auto& destination = xmm[operands.reg];
  using Word = std::uint32_t;
  using Lanes = std::array<Word, 4>;
  Lanes left, right, result;
  for (unsigned i = 0; i < 4; ++i) {
    left[i] = static_cast<Word>(packed_lane(destination, 4 * i, 4));
    right[i] = static_cast<Word>(packed_lane(source, 4 * i, 4));
  }
  const auto rotl = [](Word value, unsigned shift) { return (value << shift) | (value >> (32 - shift)); };
  const auto rotr = [](Word value, unsigned shift) { return (value >> shift) | (value << (32 - shift)); };

  if (sha1_rounds) {
    constexpr Lanes constants{0x5a827999U, 0x6ed9eba1U, 0x8f1bbcdcU, 0xca62c1d6U};
    auto [d, c, b, a] = left;
    Word e = 0; // The first input word already includes E for the first round.
    for (unsigned i = 0; i < 4; ++i) {
      const Word f = function == 0 ? ((b & c) | (~b & d)) :
                     function == 2 ? ((b & c) | (b & d) | (c & d)) : (b ^ c ^ d);
      const Word next = rotl(a, 5) + f + e + right[3 - i] + constants[function];
      e = d;
      d = c;
      c = rotl(b, 30);
      b = a;
      a = next;
    }
    result = {d, c, b, a};
  } else {
    switch (opcode) {
      case 0xc8: // SHA1NEXTE
        result = right;
        result[3] += rotl(left[3], 30);
        break;
      case 0xc9: // SHA1MSG1
        result = {left[0] ^ right[2], left[1] ^ right[3],
                  left[2] ^ left[0], left[3] ^ left[1]};
        break;
      case 0xca: // SHA1MSG2
        result[3] = rotl(left[3] ^ right[2], 1);
        result[2] = rotl(left[2] ^ right[1], 1);
        result[1] = rotl(left[1] ^ right[0], 1);
        result[0] = rotl(left[0] ^ result[3], 1);
        break;
      case 0xcb: { // SHA256RNDS2
        auto [h, g, d, c] = left;
        auto [f, e, b, a] = right;
        for (unsigned i = 0; i < 2; ++i) {
          const auto round_word = static_cast<Word>(packed_lane(xmm[0], 4 * i, 4));
          const Word choice = (e & f) | (~e & g);
          const Word majority = (a & b) | (a & c) | (b & c);
          const Word sum_a = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
          const Word sum_e = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
          const Word t1 = h + sum_e + choice + round_word;
          const Word t2 = sum_a + majority;
          h = g;
          g = f;
          f = e;
          e = d + t1;
          d = c;
          c = b;
          b = a;
          a = t1 + t2;
        }
        result = {f, e, b, a};
        break;
      }
      case 0xcc: // SHA256MSG1
        for (unsigned i = 0; i < 4; ++i) {
          const Word next = i < 3 ? left[i + 1] : right[0];
          result[i] = left[i] + (rotr(next, 7) ^ rotr(next, 18) ^ (next >> 3));
        }
        break;
      case 0xcd: // SHA256MSG2
        for (unsigned i = 0; i < 4; ++i) {
          const Word next = i < 2 ? right[i + 2] : result[i - 2];
          result[i] = left[i] + (rotr(next, 17) ^ rotr(next, 19) ^ (next >> 10));
        }
        break;
      default: fail("unknown SHA instruction", FaultCode::InvalidInstruction);
    }
  }
  for (unsigned i = 0; i < result.size(); ++i) packed_set(destination, 4 * i, 4, result[i]);
}
