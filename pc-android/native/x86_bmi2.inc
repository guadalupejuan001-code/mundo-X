inline void Cpu::execute_bmi2(std::uint8_t vex, std::uint8_t map_and_registers) {
  // These are VEX-encoded GPR operations. They use no AVX/XMM state.
  const auto legacy_end = decoded_.end() - 2;
  if (vex != 0xc4 || is_real_mode() || operand_override_ || repeat_ || lock_prefix_ ||
      std::any_of(decoded_.begin(), legacy_end, [](auto b) { return (b & 0xf0U) == 0x40U; }))
    fail("invalid VEX encoding for BMI2", FaultCode::InvalidInstruction);

  const auto map = map_and_registers & 0x1fU;
  const auto vex_operands = fetch8();
  const auto prefix = vex_operands & 3U;
  const auto op = fetch8();
  const bool rotate = map == 3 && op == 0xf0 && prefix == 3;
  if ((vex_operands & 4U) || (rotate && (vex_operands & 0x78U) != 0x78U) ||
      (!rotate && (map != 2 || !((op == 0xf5 && prefix != 1) ||
                               (op == 0xf6 && prefix == 3) || (op == 0xf7 && prefix != 0)))))
    fail("invalid or unsupported BMI2 VEX opcode", FaultCode::InvalidInstruction);

  const bool long_mode = is_long_mode();
  const unsigned bytes = long_mode && (vex_operands & 0x80U) ? 8U : 4U;
  const unsigned bits = bytes * 8U;
  const unsigned vreg = ((~unsigned(vex_operands)) >> 3) & (long_mode ? 15U : 7U);
  // ModRM and SIB share the R/X/B extension layout with REX once inverted.
  rex_ = long_mode ? ((~unsigned(map_and_registers)) >> 5) & 7U : 0U;
  const auto m = modrm();

  if (rotate) {
    // Fetch the immediate before resolving a RIP-relative data operand.
    const auto count = fetch8() & (bits - 1);
    const auto value = get(m.rm, bytes);
    put_reg(m.reg, bytes, count ? (value >> count) | (value << (bits - count)) : value);
    return;
  }

  const auto value = get(m.rm, bytes);
  if (op == 0xf6) {
    const auto rhs = get_reg(EDX, bytes);
    const auto product = wide_integer::multiply(value, rhs);
    // Store the high half last, including when the destination registers alias.
    put_reg(vreg, bytes, product.low);
    put_reg(m.reg, bytes, bytes == 8 ? product.high : product.low >> 32);
    return;
  }

  const auto operand = get_reg(vreg, bytes);
  std::uint64_t result = 0;
  if (op == 0xf7) {
    const auto count = unsigned(operand & (bits - 1));
    if (prefix == 1) result = value << count; // SHLX
    else {
      result = value >> count; // SHRX, or the unsigned part of SARX.
      if (prefix == 2 && (value & sign_bit(bytes))) result |= mask(bytes) ^ (mask(bytes) >> count);
    }
  } else if (prefix == 0) { // BZHI
    const auto count = unsigned(operand & 0xffU);
    result = count < bits ? value & ((std::uint64_t{1} << count) - 1) : value;
    set_flag(CF, count >= bits);
    set_flag(OF, false);
    set_flag(SF, (result & sign_bit(bytes)) != 0);
    set_flag(ZF, result == 0);
    // AF and PF are architecturally undefined.
  } else {
    const bool deposit = prefix == 3; // PDEP uses F2, PEXT uses F3.
    std::uint64_t packed_bit = 1;
    for (auto remaining = value; remaining; remaining &= remaining - 1, packed_bit <<= 1) {
      const auto selected_bit = remaining & (std::uint64_t{0} - remaining);
      if (operand & (deposit ? packed_bit : selected_bit)) result |= deposit ? selected_bit : packed_bit;
    }
  }
  put_reg(m.reg, bytes, result);
}
