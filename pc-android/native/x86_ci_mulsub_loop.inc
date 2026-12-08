// ci!SymCryptFdefRawDivMod+0x19e .. +0x1d1 (CI.dll 10.0.19041, SHA-256
// 1f30a819...d1cd7af, RVA 0x190f6): the limb loop A -= q*M of the quotient
// correction. Every byte is matched before anything is counted; a loop that
// merely has the same length and backedge (memcmp+0x50..+0x81, for one) is foreign.
//
//   mov eax,[rdx+rbp]   M[i]              mov eax,r9d
//   mov ecx,[rdx]       A[i]              sub rcx,rax
//   imul rax,rbx        q*M[i]            shr r9,32      carry
//   add r9,rax          + carry           mov r8,rcx
//   mov eax,r8d                           mov [rdx],ecx  A[i]
//   sub rcx,rax         - borrow          shr r8,32
//   lea rdx,[rdx+4]     and r8d,1  borrow     sub r15,1     jne
namespace ci_mulsub32 {
inline constexpr std::array<std::uint8_t, 51> signature{
    0x8b,0x04,0x2a, 0x8b,0x0a, 0x48,0x0f,0xaf,0xc3, 0x4c,0x03,0xc8, 0x41,0x8b,0xc0,
    0x48,0x2b,0xc8, 0x41,0x8b,0xc1, 0x48,0x2b,0xc8, 0x49,0xc1,0xe9,0x20, 0x4c,0x8b,0xc1,
    0x89,0x0a, 0x49,0xc1,0xe8,0x20, 0x48,0x8d,0x52,0x04, 0x41,0x83,0xe0,0x01,
    0x49,0x83,0xef,0x01, 0x75,0xcd};
inline constexpr unsigned steps_per_limb = 16, limb_bytes = 4;
}

inline std::optional<bool> Cpu::verify_ci_mulsub32_loop(std::uint64_t start) {
  const auto physical = counted_loop_ram_address(CS, start, ci_mulsub32::signature.size(), Access::Execute);
  if (!physical) return std::nullopt;
  const auto version = memory.code_page_version(*physical);
  if (version && ci_mulsub32_code_.physical == *physical && ci_mulsub32_code_.version == version)
    return ci_mulsub32_code_.matches;
  std::array<std::uint8_t, ci_mulsub32::signature.size()> bytes{};
  memory.read_block(*physical, bytes.data(), bytes.size());
  const bool matches = bytes == ci_mulsub32::signature;
  ci_mulsub32_code_ = {*physical, memory.watch_code_page(*physical), matches};
  return matches;
}

inline unsigned Cpu::try_ci_mulsub32_loop_batch(unsigned budget) {
  using namespace ci_mulsub32;
  using Reject = CiMulSub32Stats::Reject;
  constexpr unsigned page_bytes = MemoryFabric::kPageSize;
  if (!ci_mulsub32_loop_shape()) return 0;
  auto& m = ci_mulsub32_stats_;
  // Identity first. Nothing below this block runs for another loop.
  try {
    const auto code = verify_ci_mulsub32_loop(eip);
    if (!code) { ++m.code_unreadable; return 0; }
    if (!*code) { ++m.foreign_loops; return 0; }
  } catch (const std::exception&) { ++m.code_unreadable; return 0; }
  ++m.attempts;
  const auto reject = [&](Reject why) { ++m.rejects[unsigned(why)]; return 0U; };
  if (budget < 2 * steps_per_limb) {
    m.largest_rejected_budget = std::max(m.largest_rejected_budget, budget);
    return reject(Reject::Budget);
  }
  if (!can_cache_translations() || !(cr0 & 0x80000000U) || fault || halted || transaction_ ||
      interrupt_shadow_ || stack_segment_shadow_ || (dr7_ & 0xffU) ||
      (eflags & (TF | 0x10000U | 0x20000U)) || (cpl() != 0 && cpl() != 3) ||
      step_trace_hook || irq_trace_hook)
    return reject(Reject::CpuState);
  // After any taken backedge the loop itself guarantees these ranges. A state
  // that reaches the loop head some other way belongs to the interpreter.
  if ((regs[EBX] >> 32) || (regs[R9] >> 32) || regs[R8] > 1) return reject(Reject::OperandRange);
  const auto remaining = regs[R15];
  if (remaining < 2) return reject(Reject::CounterShort);
  const auto target = regs[EDX], source = target + regs[EBP];
  const auto room = std::min<std::uint64_t>((page_bytes - target % page_bytes) / limb_bytes,
                                            (page_bytes - source % page_bytes) / limb_bytes);
  if (room < 2) return reject(Reject::PageEdge);
  const auto limbs = unsigned(std::min<std::uint64_t>({remaining, budget / steps_per_limb, room}));
  const unsigned bytes = limbs * limb_bytes;
  RamProbeReject why = RamProbeReject::BackendException;
  const auto memory_reject = [&](Reject kind) {
    ++m.memory_reasons[unsigned(why)];
    return reject(kind);
  };
  try {
    const auto code = counted_loop_ram_address(CS, eip, signature.size(), Access::Execute, &why);
    if (!code) return memory_reject(Reject::Memory);
    const auto from = counted_loop_ram_address(DS, source, bytes, Access::Read, &why);
    if (!from) return memory_reject(Reject::Memory);
    const auto to = counted_loop_ram_address(DS, target, bytes, Access::Write, &why);
    if (!to) return memory_reject(Reject::Memory);
    // The guest reads M[i] before it stores A[i]; any partial overlap, or a
    // store into the loop itself, changes later iterations.
    if ((*from != *to && *from < *to + bytes && *to < *from + bytes) ||
        (*to < *code + signature.size() && *code < *to + bytes))
      return reject(Reject::Alias);
    if (memory.may_touch_page_tables(*to, bytes)) return reject(Reject::PageTables);

    std::array<std::uint8_t, page_bytes> wire;
    std::array<std::uint32_t, page_bytes / limb_bytes> a, mod;
    const auto load = [&](std::uint64_t physical, std::uint32_t* words) {
      memory.read_block(physical, wire.data(), bytes);
      for (unsigned i = 0; i < limbs; ++i)
        words[i] = std::uint32_t(little_endian_word(wire.data() + i * limb_bytes, limb_bytes));
    };
    load(*from, mod.data());
    load(*to, a.data());  // also the M == A case: the row then sees M before its own stores

    if (!ci_mulsub32_joint_)
      ci_mulsub32_joint_.emplace(mundo_x::make_crypto_register(mundo_x::InfiniteCore::Limits{}));
    const auto row = mundo_x::crypto_detail::mulsub32_row_joint(
        *ci_mulsub32_joint_, a.data(), mod.data(), limbs, std::uint32_t(regs[EBX]),
        {std::uint32_t(regs[R9]), std::uint32_t(regs[R8])}, m.joint);
    if (!row) return reject(Reject::Joint);
    for (unsigned i = 0; i < limbs; ++i)
      for (unsigned b = 0; b < limb_bytes; ++b)
        wire[i * limb_bytes + b] = std::uint8_t(a[i] >> (8 * b));

    // Last faulting operation; architectural state changes only after it.
    {
      const auto pins = memory.pin_writes();
      memory.prepare_write(*to, bytes);
      memory.write_block(*to, wire.data(), bytes);
    }
    regs[EAX] = row->low;                 // mov eax,r9d of the last limb
    regs[ECX] = row->difference;          // 64-bit difference of the last limb
    regs[EDX] = target + bytes;
    regs[R8] = row->chains.borrow;
    regs[R9] = row->chains.carry;
    // SUB R15,1 of the last limb defines CF, PF, AF, ZF, SF and OF.
    regs[R15] = alu(5, remaining - limbs + 1, 1, 8);
    ip_written_ = regs[R15] != 0;
    if (!ip_written_) eip = cursor_;
    const auto steps = limbs * steps_per_limb;
    retire_guest_work(steps);
    ++m.hits;
    m.steps += steps;
    m.limbs += limbs;
    m.max_limbs = std::max(m.max_limbs, limbs);
    return steps;
  } catch (const std::exception&) {
    why = RamProbeReject::BackendException;
    return memory_reject(Reject::Memory);
  }
}
