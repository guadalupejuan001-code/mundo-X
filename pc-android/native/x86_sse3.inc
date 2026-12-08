  // SSE3 moves, and packed horizontal/alternating arithmetic. FISTTP is in
  // the x87 decoder. MONITOR/MWAIT have their own independent CPUID flag.
  bool try_sse3(unsigned opcode) {
    if (repeat_ == 0xf2 && !operand_override_ && opcode == 0xf0) { // LDDQU m128
      require_sse_state();
      const auto m = modrm();
      require_memory(m.rm);
      require_xmm(m.reg);
      xmm[m.reg] = read_xmm_operand(m.rm, false);
      return true;
    }
    if (!operand_override_ && ((opcode == 0x12 && repeat_) ||
                               (opcode == 0x16 && repeat_ == 0xf3))) {
      require_sse_state();
      const auto m = modrm();
      require_xmm(m.reg);
      if (repeat_ == 0xf2) { // MOVDDUP uses an m64 source.
        const auto low = sse64_source(m.rm);
        packed_set(xmm[m.reg], 0, 8, low);
        packed_set(xmm[m.reg], 8, 8, low);
      } else { // MOVSLDUP / MOVSHDUP
        const auto source = read_xmm_operand(m.rm, true);
        const unsigned first = opcode == 0x16 ? 4U : 0U;
        for (unsigned offset = 0; offset < 16; offset += 8) {
          const auto lane = packed_lane(source, offset + first, 4);
          packed_set(xmm[m.reg], offset, 4, lane);
          packed_set(xmm[m.reg], offset + 4, 4, lane);
        }
      }
      return true;
    }
    if (opcode != 0x7c && opcode != 0x7d && opcode != 0xd0) return false;
    if (!(repeat_ == 0xf2 && !operand_override_) && !(!repeat_ && operand_override_))
      fail("invalid SSE3 packed arithmetic prefix", FaultCode::InvalidInstruction);
    require_sse_state();
    const auto m = modrm();
    require_xmm(m.reg);
    const auto left = xmm[m.reg], right = read_xmm_operand(m.rm, true);
    const bool single = repeat_ == 0xf2;
    const unsigned bytes = single ? 4 : 8;
    std::array<std::uint8_t, 16> result{};
    std::uint32_t status = 0;
    for (unsigned offset = 0; offset < result.size(); offset += bytes) {
      std::uint64_t a, b;
      unsigned operation;
      if (opcode == 0xd0) { // ADDSUB alternates subtract, add.
        a = packed_lane(left, offset, bytes);
        b = packed_lane(right, offset, bytes);
        operation = offset % (2 * bytes) ? 0x58 : 0x5c;
      } else { // HADD/HSUB pair adjacent lanes in each source.
        const auto& source = offset < 8 ? left : right;
        const auto first = (offset % 8) * 2;
        a = packed_lane(source, first, bytes);
        b = packed_lane(source, first + bytes, bytes);
        operation = opcode == 0x7c ? 0x58 : 0x5c;
      }
      const auto value = single ? std::uint64_t(simd_float_op<float>(
          operation, std::uint32_t(a), std::uint32_t(b), status)) :
          simd_float_op<double>(operation, a, b, status);
      packed_set(result, offset, bytes, value);
    }
    simd_status(status);
    xmm[m.reg] = result;
    return true;
  }

  std::array<std::uint8_t, 16> ssse3_integer(unsigned opcode, unsigned bytes,
      const std::array<std::uint8_t, 16>& left, const std::array<std::uint8_t, 16>& right) {
    std::array<std::uint8_t, 16> result{};
    switch (opcode) {
      case 0x00: // PSHUFB
        for (unsigned i = 0; i < bytes; ++i)
          if (!(right[i] & 0x80U)) result[i] = left[right[i] & (bytes - 1)];
        break;
      case 0x01: case 0x02: case 0x03: case 0x05: case 0x06: case 0x07: {
        // Horizontal add/subtract, optionally saturating to signed words.
        const unsigned lane = (opcode & 3U) == 2 ? 4 : 2;
        const auto half = bytes / 2;
        for (unsigned offset = 0; offset < bytes; offset += lane) {
          const auto& source = offset < half ? left : right;
          const auto first = (offset % half) * 2;
          const auto a = signed_value(packed_lane(source, first, lane), lane);
          const auto b = signed_value(packed_lane(source, first + lane, lane), lane);
          auto value = opcode >= 5 ? a - b : a + b;
          if ((opcode & 3U) == 3) value = std::clamp(value, std::int64_t{-32768}, std::int64_t{32767});
          packed_set(result, offset, lane, std::uint64_t(value));
        }
        break;
      }
      case 0x04: // PMADDUBSW
        for (unsigned offset = 0; offset < bytes; offset += 2) {
          const auto value = left[offset] * signed_value(right[offset], 1) +
                             left[offset + 1] * signed_value(right[offset + 1], 1);
          packed_set(result, offset, 2,
              std::uint64_t(std::clamp(value, std::int64_t{-32768}, std::int64_t{32767})));
        }
        break;
      case 0x08: case 0x09: case 0x0a: { // PSIGNB/W/D
        const unsigned lane = 1U << (opcode - 0x08U);
        for (unsigned offset = 0; offset < bytes; offset += lane) {
          const auto value = packed_lane(left, offset, lane);
          const auto sign = signed_value(packed_lane(right, offset, lane), lane);
          packed_set(result, offset, lane, sign < 0 ? 0U - value : sign == 0 ? 0 : value);
        }
        break;
      }
      case 0x0b: // PMULHRSW, including the wrapping -32768 * -32768 case.
        for (unsigned offset = 0; offset < bytes; offset += 2) {
          const auto a = signed_value(packed_lane(left, offset, 2), 2);
          const auto b = signed_value(packed_lane(right, offset, 2), 2);
          packed_set(result, offset, 2, std::uint64_t(a * b + 0x4000) >> 15);
        }
        break;
      case 0x1c: case 0x1d: case 0x1e: { // PABSB/W/D
        const unsigned lane = 1U << (opcode - 0x1cU);
        for (unsigned offset = 0; offset < bytes; offset += lane) {
          const auto value = signed_value(packed_lane(right, offset, lane), lane);
          packed_set(result, offset, lane, std::uint64_t(value < 0 ? -value : value));
        }
        break;
      }
    }
    return result;
  }

  bool try_ssse3(unsigned opcode, bool immediate_form = false) {
    if (immediate_form ? opcode != 0x0f : opcode > 0x0b && (opcode < 0x1c || opcode > 0x1e))
      return false;
    if (repeat_) fail("invalid SSSE3 mandatory prefix", FaultCode::InvalidInstruction);
    const bool use_xmm = operand_override_;
    const unsigned bytes = use_xmm ? 16 : 8;
    if (use_xmm) require_sse_state();
    else require_mmx_state();
    const auto m = modrm();
    const auto offset = immediate_form ? unsigned(immediate(1)) : 0;
    if (use_xmm) require_xmm(m.reg);
    const auto left = use_xmm ? xmm[m.reg] : mmx_vector(mmx_read(m.reg));
    const auto right = use_xmm ? read_xmm_operand(m.rm, true) : mmx_vector(mmx_source(m.rm));
    std::array<std::uint8_t, 16> result{};
    if (immediate_form) { // PALIGNR shifts the concatenation by bytes.
      for (unsigned i = 0; i < bytes && offset + i < 2 * bytes; ++i) {
        const auto from = offset + i;
        result[i] = from < bytes ? right[from] : left[from - bytes];
      }
    } else result = ssse3_integer(opcode, bytes, left, right);
    if (use_xmm) xmm[m.reg] = result;
    else {
      mmx_write(m.reg, packed_lane(result, 0, 8));
      enter_mmx_state();
    }
    return true;
  }
