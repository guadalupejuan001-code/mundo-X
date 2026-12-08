inline std::optional<bool> Cpu::verify_pe_checksum_loop(std::uint64_t start) {
  const auto physical = counted_loop_ram_address(CS, start, sizeof(pe_checksum::signature), Access::Execute);
  if (!physical) return std::nullopt;
  const auto version = memory.code_page_version(*physical);
  if (version && pe_checksum_code_.physical == *physical && pe_checksum_code_.version == version)
    return pe_checksum_code_.matches;
  std::array<std::uint8_t,sizeof(pe_checksum::signature)> bytes{};
  memory.read_block(*physical, bytes.data(), bytes.size());
  const bool matches = std::equal(bytes.begin(), bytes.end(), pe_checksum::signature);
  pe_checksum_code_ = {*physical, memory.watch_code_page(*physical), matches};
  return matches;
}

inline void Cpu::observe_pe_checksum_loop_iterations(unsigned rounds) noexcept {
  if (decoded_.size() != 2 || decoded_[0] != 0x72 || decoded_[1] != 0xc9 ||
      cursor_ < sizeof(pe_checksum::signature) || start_ip_ != cursor_ - 2 || !is_long_mode()) return;
  try {
    if (verify_pe_checksum_loop(cursor_ - sizeof(pe_checksum::signature)).value_or(false))
      pe_checksum_stats_.iterations += rounds;
  } catch (const std::exception&) {
    // Diagnostic recognition never raises a guest exception.
  }
}

inline unsigned Cpu::try_pe_checksum_loop_batch(unsigned budget,
                                                EtherLoopWork::Clock::time_point deadline) {
  using namespace pe_checksum;
  using Clock = EtherLoopWork::Clock;
  constexpr unsigned page_bytes = MemoryFabric::kPageSize;
  static_assert(page_bytes == 4096);
  // A backedge is only a cheap candidate. Verify all executable bytes below.
  if (budget < 2*steps_per_word || !pe_checksum_loop_batch_candidate()) return 0;
  const bool timed = deadline != Clock::time_point::max();
  const auto begin_time = Clock::now();
  if (timed && begin_time >= deadline) return 0;
  auto& m = pe_checksum_stats_;
  ++m.attempts;
  if (!can_cache_translations() || !(cr0 & 0x80000000U) || fault || halted ||
      transaction_ || interrupt_shadow_ || stack_segment_shadow_ || (dr7_ & 0xffU) ||
      (eflags & (TF | 0x10000U | 0x20000U)) || (cpl()!=0 && cpl()!=3) ||
      std::uint32_t(regs[EBP]) || !std::uint32_t(regs[R14]) || regs[R10]>0xffffU) {
    ++m.state_rejects; return 0;
  }
  const auto index = std::uint32_t(regs[EDI]), end = std::uint32_t(regs[EDX]);
  if (index >= end || regs[EBX] > UINT64_MAX-index || !canonical(cursor_)) {
    ++m.state_rejects; return 0;
  }
  // Original scalar loop increments EDI by two. Never project across wrap.
  const auto max_words = unsigned(std::min<std::uint64_t>({
      (std::uint64_t(end)-index+1)/2, (UINT32_MAX-std::uint64_t(index))/2,
      budget/steps_per_word, max_batch_bytes/2}));
  if (max_words<2) { ++m.state_rejects; return 0; }
  using Register = mundo_x::InfiniteCore::JointRegister;
  using Ket = Register::Ket;
  Register::BasisStream stream(regs[R10]);
  unsigned done = 0, neon_bytes = 0, direct_bytes = 0, copied_bytes = 0, pages = 0;
  try {
    const auto code = verify_pe_checksum_loop(eip);
    if (!code) { ++m.memory_rejects; return 0; }
    if (!*code) { ++m.signature_rejects; return 0; }
    // Complete only proven ordinary RAM spans. Stop BEFORE a crossing word,
    // a missing mapping, MMIO or an unaccessed page. The scalar CPU owns faults.
    std::array<std::uint8_t,page_bytes> scratch;
    while (done<max_words) {
      if (timed && Clock::now() >= deadline) break;
      const auto offset = std::uint64_t(index)+2ULL*done;
      if (regs[EBX]>UINT64_MAX-offset) break;
      const auto address = regs[EBX]+offset;
      const auto words = std::min(max_words-done, unsigned((page_bytes-address%page_bytes)/2));
      if (!words) break;
      const auto span = counted_loop_ram_address(DS,address,2*words,Access::Read);
      if (!span) break;
      const auto* data = memory.resident_ram_span(*span,2*words);
      if (data) direct_bytes += 2*words;
      else {
        memory.read_block(*span,scratch.data(),2*words);
        data = scratch.data(); copied_bytes += 2*words;
      }
      stream.append_words(data, words, [&](const std::uint8_t* input, unsigned count) noexcept {
        return sum_words(input, count, neon_bytes);
      });
      done += words; ++pages;
    }
  } catch (const std::exception&) {
    // A speculative access does not commit a guest fault. A validated prefix
    // is still safe; the remaining iteration is left to the interpreter.
  }
  if (done<2) { ++m.memory_rejects; return 0; }
  auto sum = stream.sum();
  bool joint_committed = false;
  if (done >= 8) {
    try {
      if (!pe_checksum_joint_)
        pe_checksum_joint_.emplace(Ket::qubits, Ket::qubits, sizeof(Ket));
      sum = stream.commit(*pe_checksum_joint_);
      joint_committed = true;
    } catch (const std::exception&) {
      ++m.joint_rejects;
    }
  }
  // Fold the full 64-bit sum. Removing the last word before folding
  // reproduces RAX, including its carry out.
  const auto last = stream.last_word();
  const auto result = finish(sum - last, last, neon_bytes);
  const auto next = std::uint32_t(index+2*done);
  regs[EAX] = result.rax; regs[ECX] = result.rcx;
  regs[R10] = result.accumulator; regs[EDI] = next;
  (void)alu(7,next,end,4); // CMP EDI,EDX defines the final arithmetic flags.
  ip_written_ = next<end;
  if (!ip_written_) eip = cursor_;
  const auto retired = done*steps_per_word;
  retire_guest_work(retired);
  ++m.hits; m.steps += retired; m.bytes += done*2ULL;
  m.iterations += done;
  m.neon_bytes += neon_bytes; m.direct_bytes += direct_bytes;
  m.copied_bytes += copied_bytes; m.pages += pages;
  m.max_batch_bytes = std::max(m.max_batch_bytes,done*2U);
  const auto elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
      Clock::now()-begin_time).count();
  m.host_ns += elapsed_ns;
  if (joint_committed) {
    ++m.joint_transforms;
    m.joint_bytes += done * 2ULL;
    m.joint_neon_bytes += neon_bytes;
    m.joint_active_qubits = Ket::qubits;
    m.joint_state_bytes = sizeof(Ket);
    m.joint_spans += pages;
    m.joint_max_spans = std::max(m.joint_max_spans, pages);
    // Include validation and transport, which are part of this composition.
    m.joint_host_ns += elapsed_ns;
  }
  return retired;
}
