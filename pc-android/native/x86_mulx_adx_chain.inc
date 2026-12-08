// After MULX RBX:RAX := RDX * [RCX], combine seven limb results. The
// first pair of adds uses the already retired product. Keep CF and OF independent.
inline unsigned Cpu::try_mulx_adx_chain(unsigned budget) {
  constexpr unsigned limbs = 7, bytes = 12 + (limbs - 1) * 18, steps = kMulxAdxChainSteps;
  static_assert(steps == 2 + (limbs - 1) * 3);
  if (budget < steps || halted || fault || !mulx_adx_chain_candidate() || !can_cache_translations() ||
      !(cr0 & 0x80000000U) || (dr7_ & 0xffU) || (eflags & (TF | 0x10000U | 0x20000U)) || interrupt_shadow_ ||
      stack_segment_shadow_ || regs[ECX] > UINT64_MAX - limbs * 8)
    return 0;
  // A frequent MULX followed by unrelated code pays one byte check per
  // mapping/code version. A negative result may only select the scalar path.
  const auto& miss = mulx_adx_miss_;
  if (miss.version && miss.rip == eip && miss.cr3 == cr3 && miss.epoch &&
      miss.epoch == memory.page_table_epoch() && miss.version == memory.code_page_version(miss.physical))
    return 0;
  try {
    const auto code = counted_loop_ram_address(CS, eip, bytes, Access::Execute);
    if (!code) return 0;
    std::array<std::uint8_t, bytes> wire;
    if (!memory.try_read_present_ram_block(*code, wire.data(), bytes)) return 0;
    ++mulx_adx_code_checks_;
    const auto mismatch = [&] {
      mulx_adx_miss_ = {eip, *code, cr3, memory.page_table_epoch(), memory.watch_code_page(*code)};
      return 0U;
    };
    static constexpr std::array<unsigned, 8> accumulators{ESI, EBP, R10, R11, R12, R13, R14, R15};
    const unsigned first = ((wire[1] & 4U) << 1) | ((wire[5] >> 3) & 7U);
    const auto first_it = std::find(accumulators.begin(), accumulators.end(), first);
    if (first_it == accumulators.end()) return mismatch();
    const unsigned start = static_cast<unsigned>(first_it - accumulators.begin());
    unsigned pos = 0;
    const auto check_add = [&](unsigned prefix, unsigned dst, unsigned src) {
      const std::array<std::uint8_t, 6> insn{std::uint8_t(prefix),
                                             std::uint8_t(0x48U | ((dst >> 3) << 2)),
                                             0x0f,
                                             0x38,
                                             0xf6,
                                             std::uint8_t(0xc0U | ((dst & 7U) << 3) | src)};
      const bool equal = std::equal(insn.begin(), insn.end(), wire.begin() + pos);
      pos += insn.size();
      return equal;
    };
    for (unsigned i = 0; i < limbs; ++i) {
      if (i) {
        const std::array<std::uint8_t, 6> mulx{0xc4, 0xe2, 0xfb, 0xf6, 0x59, std::uint8_t(i * 8)};
        if (!std::equal(mulx.begin(), mulx.end(), wire.begin() + pos)) return mismatch();
        pos += mulx.size();
      }
      if (!check_add(0x66, accumulators[(start + i) & 7U], EAX) ||
          !check_add(0xf3, accumulators[(start + i + 1) & 7U], EBX))
        return mismatch();
    }
    constexpr unsigned input_bytes = (limbs - 1) * 8;
    const auto src = counted_loop_ram_address(DS, regs[ECX] + 8, input_bytes, Access::Read);
    if (!src) return 0;
    std::array<std::uint8_t, input_bytes> input;
    if (!memory.try_read_present_ram_block(*src, input.data(), input.size())) return 0;
    decoded_.reserve(6);
    bool cf = flag(CF), of = flag(OF);
    const auto add = [](std::uint64_t& acc, std::uint64_t word, bool& carry) {
      const auto sum = acc + word;
      const auto result = sum + unsigned(carry);
      carry = (sum < acc) || (result < sum);
      acc = result;
    };
    for (unsigned i = 0; i < limbs; ++i) {
      if (i) {
        const auto product =
            wide_integer::multiply(regs[EDX], little_endian_word(input.data() + (i - 1) * 8, 8));
        regs[EAX] = product.low;
        regs[EBX] = product.high;
      }
      add(regs[accumulators[(start + i) & 7]], regs[EAX], cf);
      add(regs[accumulators[(start + i + 1) & 7]], regs[EBX], of);
    }
    set_flag(CF, cf);
    set_flag(OF, of);
    start_ip_ = eip + bytes - 6;
    cursor_ = eip + bytes;
    eip = cursor_;
    decoded_.assign(wire.end() - 6, wire.end());
    opcode_ = 0x0f38;
    repeat_ = 0xf3;
    rex_ = wire[bytes - 5];
    operand_override_ = false;
    ++mulx_adx_chain_batches_;
    retire_guest_work(steps);
    return steps;
  } catch (const std::exception&) {
    return 0;
  }
}
