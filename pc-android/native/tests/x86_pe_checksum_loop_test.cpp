#include "../pc_machine.hpp"
#include <random>
#include <iostream>
#include <stdexcept>
#include <vector>
using cosmic_pc::Cpu;
using cosmic_pc::PcMachine;
using cosmic_pc::StepResult;
namespace pe = cosmic_pc::pe_checksum;
constexpr uint64_t code=0xa000, data=0x18000;
void check(bool yes,const char* msg){if(!yes) throw std::runtime_error(msg);}
void prepare(PcMachine& pc, const std::vector<uint8_t>& bytes, unsigned offset, uint32_t seed, unsigned limit,
             bool seed_backedge = true) {
  pc.boot_long_mode_demo(); pc.run(4000);
  auto& c=pc.cpu;
  check(c.is_long_mode()&&c.halted&&!c.fault,"fixture boot");
  c.enable_page_translation_cache();
  c.memory.write_block(code,pe::signature,sizeof(pe::signature));
  c.memory.write_block(data+offset,bytes.data(),bytes.size());
  c.eip=code;c.halted=false;c.eflags=2|Cpu::DF|Cpu::CF|Cpu::OF;
  c.regs[Cpu::EBX]=data;c.regs[Cpu::EDI]=offset;c.regs[Cpu::EDX]=limit;
  c.regs[Cpu::EBP]=0xabcdef0100000000ULL;c.regs[Cpu::R14]=0x8000000000000001ULL;c.regs[Cpu::R10]=seed;
  c.regs[Cpu::ECX]=~0ULL;c.regs[Cpu::EAX]=~0ULL;
  if (!seed_backedge) return;
  for(unsigned i=0;i<pe::steps_per_word;i++)check(c.step()==StepResult::Executed,"seed instruction");
  check(c.eip==code && c.pe_checksum_loop_batch_candidate(),"seed backedge");
}
void compare_state(const Cpu& a,const Cpu& b) {
  check(a.regs==b.regs,"register mismatch");check(a.eflags==b.eflags,"flags mismatch");
  check(a.eip==b.eip && a.instructions==b.instructions && a.clock_cycles()==b.clock_cycles(),"RIP/count mismatch");
  check(a.last_decoded_bytes()==b.last_decoded_bytes(),"decode mismatch");
  check(a.pe_checksum_loop_batch_candidate()==b.pe_checksum_loop_batch_candidate(),"dispatch mismatch");
}
int main(){try{
  std::mt19937 rng(0x1234);
  using Ket = mundo_x::InfiniteCore::JointRegister::Ket;
  static_assert(Ket::qubits == 1024 && sizeof(Ket) == 128 && alignof(Ket) == 32);
  mundo_x::InfiniteCore::Limits limits;
  limits.max_active_qubits = limits.max_component_qubits = Ket::qubits;
  limits.max_state_bytes = sizeof(Ket);
  mundo_x::InfiniteSession::Joint joint(limits);
  auto composed = mundo_x::InfiniteCore::make_joint_register(limits);
  const auto append = [](const std::uint8_t* input, unsigned words) noexcept {
    unsigned unused = 0;
    return pe::sum_words(input, words, unused);
  };
  unsigned arithmetic_cases=0, cpu_cases=0; uint64_t vector_bytes=0;
  std::vector<uint8_t> block(4098);
  for(unsigned i=0;i<20000;i++){
    unsigned n=1+rng()%2048, off=i%2;
    for(unsigned j=0;j<2*n;j++)block[off+j]=(i%7==0?0:i%7==1?255:rng());
    uint32_t acc=i%7==0?0:i%7==1?65535:rng()&65535, ax=0,cx=0;
    const auto seed=acc;
    for(unsigned j=0;j<n;j++){cx=uint32_t(block[off+2*j])+(uint32_t(block[off+2*j+1])<<8);const auto raw=acc+cx;ax=raw+(raw>>16);acc=ax&65535;}
    const auto r=pe::reduce(block.data()+off,n,seed);
    check(r.accumulator==acc&&r.rax==ax&&r.rcx==cx,"arithmetic mismatch");
    const auto* bytes = block.data() + off;
    unsigned neon_bytes = 0;
    const auto sum = joint.apply_basis_stream(bytes, 2 * n, seed,
        [&](const uint8_t* input, std::size_t size) {
          return pe::sum_words(input, unsigned(size / 2), neon_bytes);
        });
    const auto result = pe::finish(sum - cx, cx, neon_bytes);
    check(result.accumulator == acc && result.rax == ax && result.rcx == cx,
          "joint arithmetic mismatch");
    const auto ket = joint.basis_snapshot();
    Ket expected;
    const auto last = (2 * n - 1) / Ket::input_bytes * Ket::input_bytes;
    expected.load_words(bytes + last, 2 * n - last);
    expected.accumulator(seed + mundo_x::joint_detail::reduce_words(bytes, 2 * n));
    check(joint.state_bytes() == sizeof(Ket) && ket == expected && sum == ket.accumulator(),
          "joint committed state mismatch");
    const unsigned stride = 1 + i % 127;
    decltype(composed)::BasisStream stream(seed);
    for (unsigned first = 0; first < n;) {
      const auto span = std::min(stride, n - first);
      stream.append_words(bytes + 2 * first, span, append);
      first += span;
    }
    check(stream.sum() == sum && stream.last_word() == cx &&
          stream.commit(composed) == sum && composed.basis() == expected,
          "split Joint composition differs from one-shot transform");
    vector_bytes += neon_bytes;
    ++arithmetic_cases;
  }
  {
    decltype(composed)::BasisStream empty(42);
    empty.append_words(nullptr, 0, append);
    Ket expected;
    expected.accumulator(42);
    check(empty.commit(composed) == 42 && composed.basis() == expected,
          "empty composition did not clear the previous input block");
  }
  for(unsigned offset: {0U,1U,4088U,4090U})for(unsigned words: {3U,8U,9U,17U,129U,2049U,4097U}){
    PcMachine scalar(4U<<20), batch(4U<<20);
    std::vector<uint8_t> bytes(words*2);
    for(auto& b:bytes)b=rng();
    const auto seed=rng()&65535;
    const auto limit=offset+words*2-unsigned(words%2);
    prepare(scalar,bytes,offset,seed,limit);prepare(batch,bytes,offset,seed,limit);
    unsigned budget=words*14+5, count=batch.cpu.try_pe_checksum_loop_batch(budget);
    check(count>0 && count<=budget,"batch did not fire or exceeded grant");
    for(unsigned j=0;j<count;j++)check(scalar.cpu.step()==StepResult::Executed,"reference instruction");
    compare_state(scalar.cpu,batch.cpu);++cpu_cases;
    check(batch.cpu.pe_checksum_stats().bytes==count/14*2,"byte telemetry mismatch");
    check(batch.cpu.pe_checksum_stats().iterations==count/14+1 &&
          scalar.cpu.pe_checksum_stats().iterations==count/14+1,"iteration telemetry mismatch");
    check(batch.cpu.pe_checksum_stats().hits==1,"hit telemetry mismatch");
    if (count < 8 * pe::steps_per_word)
      check(batch.cpu.pe_checksum_stats().joint_transforms == 0, "short tail created Joint state");
  }
  for (const bool seeded : {false, true}) {
    PcMachine scalar(4U << 20), batch(4U << 20);
    for (auto* machine : {&scalar, &batch}) {
      if (seeded) machine->cpu.memory.configure_seeded_field(0, data, true);
      else machine->cpu.memory.configure_qram_packed();
    }
    // A single read-only grant moves through two proven pages. Each backend
    // must expose exactly the same bytes to the reducer as the interpreter.
    std::vector<uint8_t> bytes(8192, 0xff);
    prepare(scalar, bytes, 4088, 0xffff, 4088 + bytes.size());
    prepare(batch, bytes, 4088, 0xffff, 4088 + bytes.size());
    const auto count = batch.cpu.try_pe_checksum_loop_batch(8192);
    check(count > 3 * pe::steps_per_word, "accelerated RAM backend stopped at the first page");
    for (unsigned i = 0; i < count; ++i)
      check(scalar.cpu.step() == StepResult::Executed, "backend reference instruction");
    compare_state(scalar.cpu, batch.cpu);
    const auto& work = batch.cpu.pe_checksum_stats();
    check(work.pages == 2 && work.direct_bytes + work.copied_bytes == work.bytes,
          "RAM backend telemetry mismatch");
    check(work.joint_transforms == 1 && work.joint_bytes == work.bytes &&
          work.joint_spans == 2 && work.joint_max_spans == 2,
          "expected one committed Joint transform across two RAM windows");
    ++cpu_cases;
  }
  {
    constexpr auto bytes_per_batch = pe::max_batch_bytes;
    constexpr auto words_per_batch = bytes_per_batch / 2;
    constexpr auto budget = words_per_batch * pe::steps_per_word;
    std::vector<uint8_t> bytes(bytes_per_batch + 2, 0xff);
    bytes[bytes.size() - 2] = 1;
    bytes[bytes.size() - 1] = 2;
    constexpr uint32_t seed = 0x937b;
    uint32_t acc = seed, ax = 0, cx = 0;
    uint64_t raw_sum = seed;
    for (std::size_t i = 0; i < bytes.size(); i += 2) {
      cx = uint32_t(bytes[i]) + (uint32_t(bytes[i + 1]) << 8);
      raw_sum += cx;
      const auto raw = acc + cx;
      ax = raw + (raw >> 16);
      acc = ax & 65535;
    }
    check(raw_sum > UINT32_MAX, "4 MiB fixture does not exercise a wide sum");
    PcMachine pc(8U << 20);
    prepare(pc, bytes, 0, seed, bytes.size());
    auto& cpu = pc.cpu;
    // Map the rest of the input with already accessed 2 MiB identity pages.
    cpu.write64(0x3008, 0x002000a3);
    cpu.write64(0x3010, 0x004000a3);
    const auto before = cpu.instructions;
    const auto count = cpu.try_pe_checksum_loop_batch(budget + pe::steps_per_word);
    const auto& work = cpu.pe_checksum_stats();
    check(count == budget && cpu.instructions == before + budget && work.hits == 1 &&
          work.max_batch_bytes == bytes_per_batch && work.iterations == words_per_batch + 1 &&
          work.joint_transforms == 1 && work.joint_bytes == bytes_per_batch,
          "4 MiB checksum failed to retire in one batch");
    check(cpu.eip == code + sizeof(pe::signature) && cpu.regs[Cpu::EDI] == bytes.size() &&
          cpu.regs[Cpu::EAX] == ax && cpu.regs[Cpu::R10] == acc && cpu.regs[Cpu::ECX] == cx,
          "4 MiB checksum changed the guest's carry, registers or exit");
    check(cpu.eflags == (2 | Cpu::DF | Cpu::ZF | Cpu::PF),
          "4 MiB checksum did not reproduce the final equal CMP");
    check(work.neon_bytes <= bytes_per_batch &&
          (!MUNDO_X_PE_CHECKSUM_NEON || work.neon_bytes > bytes_per_batch - 32),
          "4 MiB checksum did not use the ARM64 vector prefix");
    std::cout << "large_batch_bytes=" << work.max_batch_bytes << " iterations=" << work.iterations
              << " joint_spans=" << work.joint_spans << " neon_bytes=" << work.neon_bytes
              << " host_ns=" << work.host_ns << '\n';
    ++cpu_cases;
  }
  {
    PcMachine pc(4U<<20);std::vector<uint8_t> bytes(256,0xff);prepare(pc,bytes,0,65535,256);
    auto& c=pc.cpu; auto regs=c.regs; auto ip=c.eip, inst=c.instructions;auto flags=c.eflags;
    check(!c.try_pe_checksum_loop_batch(27),"budget violation");
    check(!c.try_pe_checksum_loop_batch(140, Cpu::EtherLoopWork::Clock::time_point{}),
          "expired deadline violation");
    c.write8(code,0x90);check(!c.try_pe_checksum_loop_batch(140),"stale code accepted");c.write8(code,pe::signature[0]);
    c.regs[Cpu::EBP]=1;check(!c.try_pe_checksum_loop_batch(140),"rotate variant accepted");c.regs=regs;
    c.regs[Cpu::R14]=0;check(!c.try_pe_checksum_loop_batch(140),"unfolded variant accepted");c.regs=regs;
    c.step_trace_hook=[](const Cpu::StepTrace&){};check(!c.try_pe_checksum_loop_batch(140),"trace bypass");c.step_trace_hook={};
    c.mmio_claim_hook=[](uint64_t a){return a==data+6;};c.mmio_range_claim_hook=[](uint64_t a,size_t n){return a<=data+6&&data+6-a<n;};
    check(!c.try_pe_checksum_loop_batch(140),"MMIO accepted");
    check(c.regs==regs&&c.eip==ip&&c.instructions==inst&&c.eflags==flags,"failed batch committed state");
    check(c.pe_checksum_stats().signature_rejects>=1,"signature telemetry");
  }
  {
    constexpr unsigned words = 256;
    constexpr unsigned window = words * pe::steps_per_word;
    PcMachine scalar(4U << 20), pc(4U << 20);
    const std::vector<uint8_t> bytes(words * 2, 0x5a);
    prepare(scalar, bytes, 0, 7, bytes.size(), false);
    prepare(pc, bytes, 0, 7, bytes.size(), false);
    pc.cpu.enable_ether_arm64_blocks();
    unsigned stepped = 0;
    constexpr unsigned device_grant = 280;
    pc.device_step_hook = [&] { ++stepped; };
    pc.device_batch_limit_hook = [&](unsigned steps) {
      // The JIT intentionally skips cold blocks. Let it warm up on the
      // real loop before allowing a grant large enough for PE reduction.
      const auto grant = Cpu::ether_arm64_host() && stepped < 8 * pe::steps_per_word
          ? pe::steps_per_word : device_grant;
      return std::min(steps, grant);
    };
    pc.device_batch_advance_hook = [&](unsigned steps) {
      check(steps < device_grant, "dispatcher exceeded device grant");
      stepped += steps;
    };
    pc.enable_boot_acceleration();
    const auto before = pc.cpu.instructions;
    pc.run(window);
    for (unsigned i = 0; i < window; ++i)
      check(scalar.cpu.step() == StepResult::Executed, "dispatcher reference instruction");
    scalar.cpu.materialize_ether_flags();
    pc.cpu.materialize_ether_flags();
    compare_state(scalar.cpu, pc.cpu);
    const auto& work = pc.cpu.pe_checksum_stats();
    check(work.hits > 0, "dispatcher missed fast path");
    check(work.iterations == words && scalar.cpu.pe_checksum_stats().iterations == words,
          "dispatcher and scalar counted different checksum iterations");
    check(pc.cpu.instructions - before == stepped, "device clock and retired steps disagree");
    check(work.joint_transforms > 0 && work.joint_rejects == 0 && work.joint_bytes > 0 &&
          work.joint_bytes <= work.bytes && work.joint_active_qubits == 1024 && work.joint_state_bytes == 128,
          "dispatcher missed the 1024-qubit Joint path");
    check(work.joint_spans >= work.joint_transforms && work.joint_host_ns <= work.host_ns,
          "invalid Joint span or timing telemetry");
#if MUNDO_X_PE_CHECKSUM_NEON
    check(work.joint_neon_bytes > 0 && work.joint_neon_bytes <= work.neon_bytes,
          "ARM64 Joint dispatcher did not execute vector checksum");
    check(pc.cpu.ether_arm64_stats().steps > 0, "ARM64 dispatcher did not execute JIT blocks");
#endif
    std::cout << "dispatcher_hits=" << work.hits << " dispatcher_neon_bytes=" << work.neon_bytes
              << " ether_arm64_steps=" << pc.cpu.ether_arm64_stats().steps
              << " joint_transforms=" << work.joint_transforms << " joint_bytes=" << work.joint_bytes
              << " joint_neon_bytes=" << work.joint_neon_bytes << " joint_qubits=" << work.joint_active_qubits
              << " joint_state_bytes=" << work.joint_state_bytes << " joint_rejects=" << work.joint_rejects
              << " joint_host_ns=" << work.joint_host_ns << " joint_spans=" << work.joint_spans
              << " joint_max_spans=" << work.joint_max_spans << '\n';
  }
  std::cout<<"PASS arithmetic_cases="<<arithmetic_cases<<" cpu_cases="<<cpu_cases<<" rejection_cases=7 dispatcher=1 neon_bytes="<<vector_bytes<<"\n";
  return 0;
}catch(const std::exception& e){std::cerr<<"FAIL "<<e.what()<<"\n";return 1;}}
