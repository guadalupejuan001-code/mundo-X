inline unsigned Cpu::try_long_mode_fill_loop(unsigned step_budget) {
  // Two groups of four contiguous XMM stores, plus ADD to RCX, DEC RDX
  // and JNZ. Register fields may vary between stores.
  // The fence after the loop remains a separate guest instruction.
  static constexpr std::array<std::uint8_t, kStreamingFillLoopBytes> streaming_pattern{
      0x66,0x0f,0xe7,0x01, 0x66,0x0f,0xe7,0x41,0x10, 0x66,0x0f,0xe7,0x41,0x20, 0x66,0x0f,0xe7,0x41,0x30,
      0x48,0x03,0xc8, 0x66,0x0f,0xe7,0x41,0xc0, 0x66,0x0f,0xe7,0x41,0xd0,
      0x48,0xff,0xca, 0x66,0x0f,0xe7,0x41,0xe0, 0x66,0x0f,0xe7,0x41,0xf0, 0x75,0xd1};
  // Eight aligned MOVAPS stores, ADD RCX,128, DEC R9 and JNZ.
  static constexpr std::array<std::uint8_t, kAlignedFillLoopBytes> fill_pattern{
      0x0f,0x29,0x01, 0x0f,0x29,0x41,0x10, 0x48,0x81,0xc1,0x80,0,0,0,
      0x0f,0x29,0x41,0xa0, 0x0f,0x29,0x41,0xb0, 0x49,0xff,0xc9, 0x0f,0x29,0x41,0xc0,
      0x0f,0x29,0x41,0xd0, 0x0f,0x29,0x41,0xe0, 0x0f,0x29,0x41,0xf0, 0x75,0xd5};
  constexpr unsigned steps_per_iteration = 11;
  constexpr auto page_bytes = MemoryFabric::kPageSize;
  const bool aligned_fill = aligned_fill_loop_candidate();
  const auto* sig = aligned_fill ? fill_pattern.data() : streaming_pattern.data();
  const auto sig_bytes = aligned_fill ? fill_pattern.size() : streaming_pattern.size();
  const auto countdown = aligned_fill ? R9 : EDX;
  const auto destination = regs[ECX];
  const auto remaining = regs[countdown];
  if (!can_cache_translations() || !(cr0 & 0x80000000U) || (dr7_ & 0xffU) || destination % 16)
    return 0;
  const auto rounds = std::min({remaining, std::uint64_t(step_budget / steps_per_iteration),
      (page_bytes - destination % page_bytes) / kStreamingFillIterationBytes});
  const auto bytes = unsigned(rounds) * kStreamingFillIterationBytes;
  if (rounds < 2 || destination > UINT64_MAX - bytes || !canonical(cursor_)) return 0;

  bool zero_stream = false;
  try {
    require_sse_state();
    const auto code = counted_loop_ram_address(CS, eip, sig_bytes, Access::Execute);
    if (!code || memory.intersects_quantum_bytes(*code, sig_bytes)) return 0;
    std::array<std::uint8_t, std::max(streaming_pattern.size(), fill_pattern.size())> current;
    memory.read_block(*code, current.data(), sig_bytes);
    std::array<unsigned, 8> sources{};
    bool uniform_source = true;
    if (!std::equal(sig, sig + sig_bytes, current.data())) {
      if (aligned_fill) return 0;
      constexpr std::array<unsigned, 8> operands{3, 7, 12, 17, 25, 30, 38, 43};
      for (unsigned i = 0; i < operands.size(); ++i) {
        auto& modrm = current[operands[i]];
        sources[i] = (modrm >> 3) & 7U;
        modrm &= 0xc7U;
        uniform_source &= sources[i] == sources.front();
      }
      if (!std::equal(sig, sig + sig_bytes, current.data())) return 0;
    }

    const auto target = counted_loop_ram_address(DS, destination, bytes, Access::Write);
    if (!target || memory.may_touch_page_tables(*target, bytes) ||
        (*target < *code + sig_bytes && *code < *target + bytes) ||
        memory.intersects_quantum_bytes(*target, bytes))
      return 0;
    const auto& operand = xmm[sources.front()];
    if (uniform_source && std::equal(operand.begin(), operand.begin() + 8, operand.begin() + 8)) {
      const auto word = little_endian_word(operand.data(), 8);
      zero_stream = !aligned_fill && !word;
      mundo_x::ether_next::repeat_ram_value(memory, *target, word, word ? 8U : 1U, bytes);
    } else {
      std::array<std::uint8_t, page_bytes> buffer;
      const auto vectors = uniform_source ? 1U : unsigned(sources.size());
      for (unsigned i = 0; i < vectors; ++i) {
        const auto& source = xmm[sources[i]];
        std::copy(source.begin(), source.end(), buffer.begin() + i * source.size());
      }
      mundo_x::ether_next::repeat_byte_prefix(buffer.data(), vectors * operand.size(), bytes);
      memory.write_block(*target, buffer.data(), bytes);
    }
    if (bytes < page_bytes && *target % page_bytes + bytes == page_bytes)
      memory.compact_exact_repeating_page(*target);
  } catch (const std::exception&) {
    return 0;
  }

  regs[ECX] = destination + bytes;
  regs[countdown] = alu(5, remaining - rounds + 1, 1, 8);
  set_flag(CF, false); // The bounded ADD to RCX cannot carry, and DEC preserves CF.
  ip_written_ = remaining != rounds;
  if (!ip_written_) eip = cursor_;
  const auto steps = unsigned(rounds) * steps_per_iteration;
  retire_guest_work(steps);
  if (aligned_fill) aligned_fill_loop_steps_ += steps;
  else if (zero_stream) streaming_zero_loop_steps_ += steps;
  else streaming_pattern_fill_bytes_ += bytes;
  return steps;
}
