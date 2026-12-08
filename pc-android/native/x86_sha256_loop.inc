inline unsigned Cpu::try_sha256_loop_batch(unsigned budget, EtherLoopWork::Clock::time_point deadline) {
  using namespace sha256_loop;
  using Clock = EtherLoopWork::Clock;
  if (budget < steps_per_block || !sha256_loop_batch_candidate() ||
      !can_cache_translations() || !(cr4 & 0x200U) || (cr0 & 0x0cU) ||
      fault || halted || transaction_ || interrupt_shadow_ || stack_segment_shadow_ ||
      (dr7_ & 0xffU) || (eflags & (TF | 0x10000U | 0x20000U)) ||
      eip > UINT64_MAX - code_size) return 0;
  constexpr unsigned page_bytes = MemoryFabric::kPageSize;
  const auto count = regs[EDX], input = regs[R10];
  const auto max_blocks = static_cast<unsigned>(std::min<std::uint64_t>({
      count, budget / steps_per_block, (UINT64_MAX - input) / block_bytes, 16'384}));
  const auto begin = Clock::now();
  if (!max_blocks || begin >= deadline) return 0;
  auto& m = sha256_loop_stats_;
  ++m.attempts;
  const auto load = [&](unsigned index) {
    Vector lanes;
    for (unsigned i = 0; i < lanes.size(); ++i)
      lanes[i] = static_cast<Word>(packed_lane(xmm[index], i * sizeof(Word), sizeof(Word)));
    return lanes;
  };
  const auto store = [&](unsigned index, const Vector& lanes) {
    for (unsigned i = 0; i < lanes.size(); ++i)
      packed_set(xmm[index], i * sizeof(Word), sizeof(Word), lanes[i]);
  };
  const auto left = load(11), right = load(12);
  State state{left[3],left[2],right[3],right[2],left[1],left[0],right[1],right[0]};
  State before, after;
  Schedule constants, schedule;
  unsigned done = 0;
  const auto compress = native_compressor();
  Sha256RejectSample probe{"code",RamProbeReject::TranslationUnavailable,eip,eip};
  const auto address = [&](const char* operand, unsigned segment,std::uint64_t linear,unsigned size,Access access) {
    probe.operand = operand;
    probe.linear = linear;
    probe.reason = RamProbeReject::TranslationUnavailable;
    return counted_loop_ram_address(segment,linear,size,access,&probe.reason);
  };
  const auto reject = [&]() -> unsigned {
    ++m.memory_reject_counts[unsigned(probe.reason)];
    if (!m.memory_rejects) m.first_memory_reject = probe;
    ++m.memory_rejects;
    return 0;
  };
  try {
    const auto first=std::min<unsigned>(code_size,page_bytes-unsigned(eip%page_bytes));
    const auto second=code_size-first;
    const auto page0=address("code",CS,eip,first,Access::Execute);
    if (!page0) return reject();
    std::array<std::uint64_t,2> physical{*page0,0},versions{memory.code_page_version(*page0),0};
    if (second) {
      const auto page1=address("code",CS,eip+first,second,Access::Execute);
      if (!page1) return reject();
      physical[1]=*page1;
      versions[1]=memory.code_page_version(*page1);
    }
    if (!versions[0] || (second&&!versions[1]) || sha256_code_.physical!=physical ||
        sha256_code_.version!=versions) {
      std::array<std::uint8_t,code_size> bytes;
      probe.linear=eip;
      memory.read_block(physical[0],bytes.data(),first);
      if (second) {
        probe.linear=eip+first;
        memory.read_block(physical[1],bytes.data()+first,second);
      }
      sha256_code_.physical=physical;
      sha256_code_.version={memory.watch_code_page(physical[0]),second?memory.watch_code_page(physical[1]):0};
      sha256_code_.matches=recognize(bytes,sha256_code_.offsets);
    }
    if (!sha256_code_.matches) { ++m.signature_rejects; return 0; }

    // x86-64 RIP-relative displacements use modulo-64 addition. Each resulting
    // segment operand is checked by counted_loop_ram_address before it is read.
    const auto constants_address=eip+std::uint64_t(sha256_code_.offsets.constants);
    const auto mask_address=eip+std::uint64_t(sha256_code_.offsets.shuffle);
    if ((constants_address | mask_address) & 15U) {
      probe.operand = (constants_address & 15U) ? "constants" : "shuffle_mask";
      probe.linear = (constants_address & 15U) ? constants_address : mask_address;
      probe.reason = RamProbeReject::Alignment;
      return reject();
    }
    // Each MOVDQA consumes an aligned 16-byte vector. The full schedule may
    // span two unrelated guest mappings. Validate both before reading either.
    const auto k_first=std::min<unsigned>(sizeof(constants),page_bytes-unsigned(constants_address%page_bytes));
    const auto k_second=sizeof(constants)-k_first;
    const auto k = address("constants",DS,constants_address,k_first,Access::Read);
    if (!k) return reject();
    std::optional<std::uint64_t> k_next;
    if (k_second) {
      k_next=address("constants",DS,constants_address+k_first,k_second,Access::Read);
      if (!k_next) return reject();
      probe.reason=RamProbeReject::QuantumBytes;
      if (memory.intersects_quantum_bytes(*k_next,k_second)) return reject();
      probe.linear=constants_address;
      if (memory.intersects_quantum_bytes(*k,k_first)) return reject();
    }
    const auto mask = address("shuffle_mask",DS,mask_address,byte_swap_mask.size(),Access::Read);
    if (!mask) return reject();
    std::array<std::uint8_t, byte_swap_mask.size()> actual_mask;
    memory.read_block(*mask, actual_mask.data(), actual_mask.size());
    if (actual_mask != byte_swap_mask) { ++m.signature_rejects; return 0; }
    std::array<std::uint8_t, sizeof(constants)> constant_bytes;
    probe.operand="constants";
    probe.linear=constants_address;
    memory.read_block(*k, constant_bytes.data(), k_first);
    if (k_second) {
      probe.linear=constants_address+k_first;
      memory.read_block(*k_next,constant_bytes.data()+k_first,k_second);
    }
    for (unsigned i = 0; i < constants.size(); ++i)
      constants[i] = static_cast<Word>(little_endian_word(constant_bytes.data() + 4 * i, 4));

    std::array<std::uint8_t, page_bytes> scratch;
    while (done < max_blocks) {
      if (Clock::now() >= deadline) {
        if (!done) { ++m.deadline_rejects; return 0; }
        break;
      }
      const auto linear = input + std::uint64_t(done) * block_bytes;
      const auto available = unsigned(page_bytes - linear % page_bytes);
      auto blocks = std::min(max_blocks - done, available / block_bytes);
      const std::uint8_t* data = nullptr;
      if (!blocks) {
        // The four guest MOVDQU reads permit unaligned input. Validate both
        // mappings before inspecting either half; GPA2 need not follow GPA1.
        const auto left = address("input",DS,linear,available,Access::Read);
        if (!left) break;
        const auto right = address("input",DS,linear+available,block_bytes-available,Access::Read);
        if (!right) break;
        probe.linear=linear;
        if (memory.intersects_quantum_bytes(*left, available)) {
          probe.reason=RamProbeReject::QuantumBytes;
          break;
        }
        if (memory.intersects_quantum_bytes(*right, block_bytes - available)) {
          probe.linear=linear+available;
          probe.reason=RamProbeReject::QuantumBytes;
          break;
        }
        memory.read_block(*left, scratch.data(), available);
        probe.linear=linear+available;
        memory.read_block(*right, scratch.data() + available, block_bytes - available);
        data = scratch.data();
        blocks = 1;
        ++m.cross_page_blocks;
      } else {
        const auto bytes = blocks * block_bytes;
        const auto source = address("input",DS,linear,bytes,Access::Read);
        if (!source) break;
        if (memory.intersects_quantum_bytes(*source, bytes)) {
          probe.reason=RamProbeReject::QuantumBytes;
          break;
        }
        data = memory.resident_ram_span(*source, bytes);
        if (!data) {
          memory.read_block(*source, scratch.data(), bytes);
          data = scratch.data();
        }
      }
      for (unsigned i = 0; i < blocks; ++i) {
        before = state;
        after = compress(state, data + i * block_bytes, constants, schedule);
        for (unsigned j = 0; j < state.size(); ++j) state[j] += after[j];
        ++done;
      }
    }
  } catch (const Trap& trap) {
    if (trap.code == FaultCode::PageFault) {
      probe.linear = trap.address;
      if (trap.error & 8U) probe.reason = RamProbeReject::ReservedPte;
      else if (trap.error & 1U) probe.reason = RamProbeReject::PageProtection;
      else probe.reason = RamProbeReject::PageNotPresent;
    } else probe.reason = RamProbeReject::GuestTrap;
  } catch (const std::exception&) {
    // Retire only the prefix whose pages and operands were validated.
    probe.reason = RamProbeReject::BackendException;
  }
  if (!done) return reject();

  const auto group = [&](unsigned index) {
    const auto* w = schedule.data() + index * 4;
    return Vector{w[0],w[1],w[2],w[3]};
  };
  auto last = group(15);
  for (unsigned i = 0; i < last.size(); ++i) last[i] += constants[60 + i];
  // Preserve the exact XMM scratch values at the guest backedge, including
  // XMM9 after round 62 (C, D, G, H of the final round hold those values).
  store(0, {last[2],last[3],last[0],last[0]});
  store(1, group(14));
  store(2, group(13));
  store(3, group(12));
  store(4, message1(schedule, 10));
  store(5, message1(schedule, 9));
  store(6, message1(schedule, 8));
  store(7, last);
  store(8, message1(schedule, 7));
  store(9, {after[7],after[6],after[3],after[2]});
  store(10, {before[5],before[4],before[1],before[0]});
  store(11, {state[5],state[4],state[1],state[0]});
  store(12, {state[7],state[6],state[3],state[2]});
  regs[R10] = input + std::uint64_t(done) * block_bytes;
  regs[EDX] = alu(5, count - done + 1, 1, 8);
  ip_written_ = regs[EDX] != 0;
  if (!ip_written_) eip = cursor_;
  eflags |= 2U;
  const auto steps = done * steps_per_block;
  retire_guest_work(steps);
  ++m.batches;
  m.blocks += done;
  m.steps += steps;
  if (compress != &compress_scalar) m.arm_sha2_blocks += done;
  m.host_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - begin).count();
  return steps;
}
