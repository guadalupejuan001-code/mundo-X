inline unsigned Cpu::try_byte_range_scan(unsigned budget) {
  // CMP BYTE [RAX],11h; JAE rejection; INC ECX; INC RAX; CMP ECX,ESI; JB loop.
  static constexpr std::array<std::uint8_t, kByteRangeScanBytes> pattern{
      0x80,0x38,0x11, 0x0f,0x83,0x30,0x02,0,0, 0xff,0xc1,
      0x48,0xff,0xc0, 0x3b,0xce, 0x72,0xee};
  constexpr unsigned steps_per_byte = 6;
  constexpr unsigned page_bytes = MemoryFabric::kPageSize;
  const auto position = regs[EAX];
  const auto index = std::uint32_t(regs[ECX]);
  const auto limit = std::uint32_t(regs[ESI]);
  if (!can_cache_translations() || !(cr0 & 0x80000000U) || (dr7_ & 0xffU) ||
      stack_segment_shadow_ || (eflags & 0x10000U) || index >= limit || !canonical(cursor_)) return 0;
  const auto maximum = std::min({budget / steps_per_byte, limit - index,
      page_bytes - unsigned(position % page_bytes)});
  if (maximum < 2 || position > UINT64_MAX - maximum) return 0;

  byte_range_scan::Prefix prefix{};
  try {
    const auto code = counted_loop_ram_address(CS, eip, pattern.size(), Access::Execute);
    if (!code || memory.intersects_quantum_bytes(*code, pattern.size())) return 0;
    std::array<std::uint8_t, pattern.size()> actual;
    if (!memory.try_read_present_ram_block(*code, actual.data(), actual.size()) ||
        actual != pattern) return 0;

    const auto input = counted_loop_ram_address(DS, position, maximum, Access::Read);
    if (!input || memory.intersects_quantum_bytes(*input, maximum)) return 0;
    std::array<std::uint8_t, page_bytes> copy;
    const auto* bytes = memory.resident_ram_span(*input, maximum);
    if (!bytes) {
      if (!memory.try_read_present_ram_block(*input, copy.data(), maximum)) return 0;
      bytes = copy.data();
    }
    prefix = byte_range_scan::below(bytes, maximum, pattern[2]);
  } catch (const std::exception&) {
    return 0;
  }
  if (prefix.bytes < 2) return 0;

  const auto next = index + prefix.bytes;
  put_reg(ECX, 4, next);
  regs[EAX] = position + prefix.bytes;
  (void)alu(7, next, limit, 4);
  // The original CMP/JAE handles the first invalid byte. Taking the loop
  // exit here is only valid once all ESI bytes have passed the comparison.
  ip_written_ = next != limit;
  if (!ip_written_) eip = cursor_;
  const auto steps = prefix.bytes * steps_per_byte;
  retire_guest_work(steps);
  byte_range_scan_steps_ += steps;
  byte_range_scan_neon_bytes_ += prefix.neon_bytes;
  scan_loop_iterations_ += prefix.bytes;
  scan_loop_neon_bytes_ += prefix.neon_bytes;
  return steps;
}
