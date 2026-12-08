inline unsigned Cpu::try_bitmap_zero_scan(unsigned budget) {
  // The fast path covers only bytes with all bits clear before the terminal
  // byte. Set bits and the end of the bitmap retain the original branches.
  static constexpr std::array<std::uint8_t, kBitmapZeroScanBytes> pattern{
      0x45,0x0f,0xb6,0x11, 0x4d,0x8d,0x49,0x01, 0x3b,0xc6, 0x0f,0x84,0xdf,0x00,0x00,0x00,
      0x45,0x84,0xd2, 0x75,0x72, 0x41,0x83,0xc3,0x08, 0x4c,0x8b,0x7c,0x24,0x68,
      0xff,0xc0, 0x83,0xc3,0x08, 0x3b,0xc7, 0x72,0xd9};
  constexpr unsigned steps_per_byte = 12;
  constexpr unsigned page_bytes = MemoryFabric::kPageSize;
  const auto position = regs[R9];
  const auto index = std::uint32_t(regs[EAX]);
  const auto last = std::uint32_t(regs[ESI]);
  const auto limit = std::uint32_t(regs[EDI]);
  if (!can_cache_translations() || !(cr0 & 0x80000000U) || (dr7_ & 0xffU) ||
      index >= last || index >= limit || !canonical(cursor_) || regs[ESP] > UINT64_MAX - 0x68)
    return 0;
  const auto maximum = std::min({budget / steps_per_byte, last - index, limit - index - 1,
      page_bytes - unsigned(position % page_bytes)});
  if (maximum < 2 || position > UINT64_MAX - maximum) return 0;

  byte_range_scan::Prefix prefix{};
  std::uint64_t saved;
  try {
    const auto code = counted_loop_ram_address(CS, eip, pattern.size(), Access::Execute);
    if (!code || memory.intersects_quantum_bytes(*code, pattern.size())) return 0;
    std::array<std::uint8_t, pattern.size()> actual;
    memory.read_block(*code, actual.data(), actual.size());
    if (actual != pattern) return 0;
    const auto input = counted_loop_ram_address(DS, position, maximum, Access::Read);
    if (!input || memory.intersects_quantum_bytes(*input, maximum)) return 0;

    std::array<std::uint8_t, page_bytes> copy;
    const auto* bytes = memory.resident_ram_span(*input, maximum);
    if (!bytes) {
      memory.read_block(*input, copy.data(), maximum);
      bytes = copy.data();
    }
    prefix = byte_range_scan::below(bytes, maximum, 1);
    if (prefix.bytes < 2) return 0;
    const auto stack = counted_loop_ram_address(SS, regs[ESP] + 0x68, 8, Access::Read);
    if (!stack || memory.intersects_quantum_bytes(*stack, 8)) return 0;
    saved = read_ram_span(*stack, 8);
  } catch (const std::exception&) {
    return 0; // The interpreter owns faults and page-table updates.
  }

  const auto count = prefix.bytes;
  put_reg(EAX, 4, index + count);
  put_reg(EBX, 4, std::uint32_t(regs[EBX]) + 8U * count);
  put_reg(R11, 4, std::uint32_t(regs[R11]) + 8U * count);
  regs[R9] = position + count;
  regs[R10] = 0;
  regs[R15] = saved;
  (void)alu(7, index + count, limit, 4); // The taken JB keeps the last CMP's flags.
  const auto steps = count * steps_per_byte;
  retire_guest_work(steps);
  bitmap_zero_scan_steps_ += steps;
  scan_loop_iterations_ += count;
  scan_loop_neon_bytes_ += prefix.neon_bytes;
  return steps;
}
