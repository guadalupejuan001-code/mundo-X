  void sse42_compare_qwords() {
    if (!windows_x64_profile_ || !operand_override_ || repeat_)
      fail("PCMPGTQ requires SSE4.2 and a 66 prefix", FaultCode::InvalidInstruction);
    require_sse_state();
    const auto operands = modrm();
    require_xmm(operands.reg);
    const auto source = read_xmm_operand(operands.rm, true);
    auto& dest = xmm[operands.reg];
    for (unsigned offset = 0; offset < dest.size(); offset += 8) {
      const auto left = signed_value(packed_lane(dest, offset, 8), 8);
      const auto right = signed_value(packed_lane(source, offset, 8), 8);
      packed_set(dest, offset, 8, left > right ? UINT64_MAX : 0);
    }
  }

  void sse42_compare_strings(unsigned opcode) {
    if (!windows_x64_profile_ || !operand_override_ || repeat_)
      fail("PCMPxSTRx requires SSE4.2 and a 66 prefix", FaultCode::InvalidInstruction);
    require_sse_state();
    const auto operands = modrm();
    require_xmm(operands.reg);
    const auto control = unsigned(immediate(1)); // RIP-relative operands follow the immediate.
    const auto left = xmm[operands.reg];
    const auto right = read_xmm_operand(operands.rm, false);
    const unsigned bytes = 1 + (control & 1U);
    const unsigned count = unsigned(left.size()) / bytes;
    const auto implicit_length = [bytes, count](const auto& value) {
      unsigned length = 0;
      while (length < count && packed_lane(value, length * bytes, bytes)) ++length;
      return length;
    };
    const auto explicit_length = [&](unsigned reg) {
      const unsigned width = (rex_ & 8U) ? 8 : 4;
      const auto length = signed_value(get_reg(reg, width), width);
      const auto limit = std::int64_t(count);
      // Clamp before negating so the minimum signed length is well-defined.
      const auto clamped = std::clamp(length, -limit, limit);
      return unsigned(clamped < 0 ? -clamped : clamped);
    };
    const bool implicit = (opcode & 2U) != 0;
    const unsigned left_length = implicit ? implicit_length(left) : explicit_length(EAX);
    const unsigned right_length = implicit ? implicit_length(right) : explicit_length(EDX);
    const auto lane = [bytes, control](const auto& value, unsigned i) {
      const auto bits = packed_lane(value, i * bytes, bytes);
      return (control & 2U) ? signed_value(bits, bytes) : std::int64_t(bits);
    };

    unsigned matches = 0;
    for (unsigned j = 0; j < count; ++j) {
      bool match = false;
      switch ((control >> 2) & 3U) {
        case 0: // Equal any.
          if (j < right_length)
            for (unsigned i = 0; i < left_length && !match; ++i)
              match = lane(left, i) == lane(right, j);
          break;
        case 1: // Inclusive ranges, with each valid pair defining one range.
          if (j < right_length)
            for (unsigned i = 0; i + 1 < left_length && !match; i += 2)
              match = lane(left, i) <= lane(right, j) && lane(right, j) <= lane(left, i + 1);
          break;
        case 2: // Equal each, including a match when both lanes are invalid.
          match = j < left_length && j < right_length
              ? lane(left, j) == lane(right, j)
              : j >= left_length && j >= right_length;
          break;
        case 3: // Equal ordered, allowing a partial match at the register end.
          match = true;
          for (unsigned i = 0; i < left_length && j + i < count && match; ++i)
            match = j + i < right_length && lane(left, i) == lane(right, j + i);
          break;
      }
      matches |= unsigned(match) << j;
    }
    if (control & 0x10U) {
      const auto negated_bits = (control & 0x20U) ? right_length : count;
      matches ^= (1U << negated_bits) - 1U;
    }

    const bool high = (control & 0x40U) != 0;
    if (opcode & 1U) {
      unsigned index = count;
      for (unsigned i = 0; i < count; ++i) {
        const unsigned candidate = high ? count - 1 - i : i;
        if (matches & (1U << candidate)) {
          index = candidate;
          break;
        }
      }
      put_reg(ECX, 4, index);
    } else {
      auto& output = xmm[0];
      output.fill(0);
      if (high) {
        for (unsigned i = 0; i < count; ++i)
          packed_set(output, i * bytes, bytes, (matches & (1U << i)) ? UINT64_MAX : 0);
      } else {
        packed_set(output, 0, 2, matches);
      }
    }
    set_flag(CF, matches != 0);
    set_flag(ZF, right_length < count);
    set_flag(SF, left_length < count);
    set_flag(OF, (matches & 1U) != 0);
    set_flag(AF, false);
    set_flag(PF, false);
  }
