#include "../pc_machine.hpp"

#include <fstream>
#include <iostream>
#include <random>
#include <stdexcept>

using cosmic_pc::Cpu;
using cosmic_pc::PcMachine;
using cosmic_pc::StepResult;
namespace sha = cosmic_pc::sha256_loop;

namespace {

constexpr std::uint64_t code = 0xa734;
constexpr std::uint64_t input = 0x28000;

void check(bool valid, const char* message) {
  if (!valid) throw std::runtime_error(message);
}

#if defined(MUNDO_X_PC_STATE_RAM) && MUNDO_X_PC_STATE_RAM
struct UnresolvedByte final : cosmic_pc::EtherStateRam::QuantumAuthority {
  explicit UnresolvedByte(std::uint64_t at) : address(at) {}
  std::uint64_t address;
  bool contains(std::uint64_t at) const noexcept override { return at==address; }
  std::vector<std::uint64_t> bound_addresses(std::uint64_t at,std::size_t n) const override {
    if (at<=address && address-at<n) return {address};
    return {};
  }
  std::uint8_t read(std::uint64_t) const override { throw std::runtime_error("unexpected quantum read"); }
  void write(const std::vector<std::pair<std::uint64_t,std::uint8_t>>&) override {
    throw std::runtime_error("unexpected quantum write");
  }
  std::uint64_t revision() const noexcept override { return 0; }
  std::size_t state_bytes() const noexcept override { return 1; }
  void reset() noexcept override {}
};
#endif

template<std::size_t size>
auto read_at(std::ifstream& image, std::streamoff offset) {
  std::array<std::uint8_t, size> bytes;
  image.seekg(offset);
  image.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
  check(bool(image), "cannot read the original winload fixture");
  return bytes;
}

struct Fixture {
  std::array<std::uint8_t, sha::code_size> body;
  std::array<std::uint8_t, sizeof(sha::Schedule)> constants;
  std::array<std::uint8_t, sha::byte_swap_mask.size()> mask;
  std::uint64_t entry=code, k=code+sha::constants_offset, shuffle=code+sha::shuffle_offset;
};

void prepare(PcMachine& pc, const Fixture& fixture, std::uint64_t start,
             unsigned blocks, std::uint32_t seed) {
  pc.boot_long_mode_demo();
  pc.run(4000);
  auto& cpu = pc.cpu;
  check(cpu.is_long_mode() && cpu.halted && !cpu.fault, "long mode boot failed");
  cpu.enable_page_translation_cache();
  cpu.memory.enable_code_page_versions(true);
  cpu.cr4 |= 0x200U;
  cpu.memory.write_block(fixture.entry, fixture.body.data(), fixture.body.size());
  cpu.memory.write_block(fixture.k, fixture.constants.data(), fixture.constants.size());
  cpu.memory.write_block(fixture.shuffle, fixture.mask.data(), fixture.mask.size());
  std::mt19937 random(seed);
  std::vector<std::uint8_t> data(sha::block_bytes * blocks);
  for (auto& byte : data) byte = static_cast<std::uint8_t>(random());
  cpu.memory.write_block(start, data.data(), data.size());
  for (auto& reg : cpu.xmm)
    for (auto& byte : reg) byte = static_cast<std::uint8_t>(random());
  cpu.regs[Cpu::EDX] = blocks;
  cpu.regs[Cpu::R10] = start;
  cpu.eip = fixture.entry + sha::code_size - sha::backedge.size();
  cpu.halted = false;
  cpu.eflags = 2 | Cpu::DF | Cpu::CF | Cpu::OF;
  check(cpu.step() == StepResult::Executed && cpu.sha256_loop_batch_candidate(),
        "fixture did not establish the real SHA backedge");
}

void compare(const Cpu& native, const Cpu& scalar) {
  check(native.eip == scalar.eip && native.regs == scalar.regs && native.eflags == scalar.eflags &&
        native.xmm == scalar.xmm && native.last_decoded_bytes() == scalar.last_decoded_bytes() &&
        native.instructions == scalar.instructions && native.clock_cycles() == scalar.clock_cycles(),
        "batched SHA differs from the original 156 instructions per block");
}

void remap_input(Cpu& cpu, std::uint64_t physical_second, bool present) {
  constexpr std::uint64_t pt = 0x6000;
  const auto set_entry = [&](std::uint64_t address, std::uint64_t entry) {
    std::array<std::uint8_t,8> wire{};
    for(unsigned i=0;i<8;++i) wire[i]=static_cast<std::uint8_t>(entry>>(8*i));
    cpu.memory.write_block(address,wire.data(),wire.size());
  };
  for(unsigned i=0;i<512;++i) set_entry(pt+8*i,std::uint64_t(i)*4096+0x23);
  set_entry(pt+8*(input/4096+1),present?physical_second+0x23:0);
  set_entry(0x3000,pt+0x23);
  cpu.memory.invalidate_page_tables();
}
void crossing_cases(const Fixture& fixture) {
  const auto deadline=Cpu::EtherLoopWork::Clock::time_point::max();
  const auto first_reject = [](const Cpu& cpu, Cpu::RamProbeReject why, const char* operand,
                               std::uint64_t linear) {
    const auto& stats=cpu.sha256_loop_stats();
    const auto& sample=stats.first_memory_reject;
    std::uint64_t sum=0;
    for (auto n:stats.memory_reject_counts) sum+=n;
    std::cout<<"SHA_GUARD expected="<<Cpu::ram_reject_names[unsigned(why)]
             <<" actual="<<Cpu::ram_reject_names[unsigned(sample.reason)]
             <<" operand="<<(sample.operand?sample.operand:"none")
             <<" rip=0x"<<std::hex<<sample.rip<<" linear=0x"<<sample.linear<<std::dec<<'\n';
    check(sum==1 && stats.memory_rejects==sum && stats.memory_reject_counts[unsigned(why)]==1 &&
          sample.reason==why && sample.rip==cpu.eip && sample.linear==linear && sample.operand &&
          std::string_view(sample.operand)==operand,"SHA reject classification/operand mismatch");
  };
  std::uint64_t host_native_ns=0,host_scalar_ns=0,compared_steps=0;
  for(unsigned tail=1;tail<64;++tail) {
    PcMachine accelerated,scalar;
    const auto start=input+4096-tail;
    for(auto* m:{&accelerated,&scalar}) {
      prepare(*m,fixture,start,4,100+tail);
      remap_input(m->cpu,0x45000,true);
      std::array<std::uint8_t,256> data{};
      for(unsigned i=0;i<data.size();++i)data[i]=static_cast<std::uint8_t>(i^tail);
      m->cpu.memory.write_block(0x45000,data.data(),data.size());
    }
    auto t=Cpu::EtherLoopWork::Clock::now();
    const auto retired=accelerated.cpu.try_sha256_loop_batch(624,deadline);
    host_native_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(Cpu::EtherLoopWork::Clock::now()-t).count();
    check(retired==624,"missing retirement across noncontiguous pages");
    t=Cpu::EtherLoopWork::Clock::now();
    for(unsigned i=0;i<retired;++i)check(scalar.cpu.step()==StepResult::Executed,"scalar crossing fault");
    host_scalar_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(Cpu::EtherLoopWork::Clock::now()-t).count();
    compare(accelerated.cpu,scalar.cpu);
    const auto& stats=accelerated.cpu.sha256_loop_stats();
    check(stats.memory_rejects==0 && stats.cross_page_blocks==1,"crossing telemetry mismatch");
    compared_steps+=retired;
  }
  PcMachine unavailable,scalar,device;
  for(auto* m:{&unavailable,&scalar,&device})prepare(*m,fixture,input+4096-32,4,99);
  remap_input(unavailable.cpu,0,false);remap_input(scalar.cpu,0,false);
  check(!unavailable.cpu.try_sha256_loop_batch(624,deadline),"unmapped second page accepted");
  first_reject(unavailable.cpu,Cpu::RamProbeReject::PageNotPresent,"input",input+4096);
  compare(unavailable.cpu,scalar.cpu);
  for(unsigned i=0;i<12&&!scalar.cpu.fault;++i) {
    auto expected=scalar.cpu.step();
    check(unavailable.cpu.step()==expected,"fallback exception differs");
  }
  check(unavailable.cpu.cr2==input+4096 && scalar.cpu.cr2==unavailable.cpu.cr2,
        "faulting MOVDQU did not report the missing page");
  compare(unavailable.cpu,scalar.cpu);
  device.cpu.mmio_claim_hook=[](std::uint64_t a){return a==input+4096;};
  device.cpu.mmio_range_claim_hook=[](std::uint64_t a,std::size_t n){return a<=input+4096 && input+4096-a<n;};
  const auto prior=device.cpu.instructions;
  check(!device.cpu.try_sha256_loop_batch(624,deadline) && device.cpu.instructions==prior &&
        device.cpu.sha256_loop_stats().memory_rejects==1,"MMIO crossing must fall back");
  first_reject(device.cpu,Cpu::RamProbeReject::Mmio,"input",input+4096);

  PcMachine fresh,nx,reserved,prefix;
  for(auto* m:{&fresh,&nx,&reserved,&prefix}) {
    prepare(*m,fixture,input+4096-32,4,99);
    remap_input(m->cpu,0x45000,true);
  }
  constexpr auto input_pte=0x6000+8*(input/4096+1), code_pte=0x6000+8*(code/4096);
  fresh.cpu.write64(input_pte,0x45003);
  fresh.cpu.memory.invalidate_page_tables();
  check(!fresh.cpu.try_sha256_loop_batch(624,deadline),"speculation set the accessed bit");
  first_reject(fresh.cpu,Cpu::RamProbeReject::PageAccessedBitClear,"input",input+4096);
  check(!(fresh.cpu.read64(input_pte)&0x20),"speculation touched the guest PTE");
  for(unsigned i=0;i<4*156 && !(fresh.cpu.read64(input_pte)&0x20);++i)
    check(fresh.cpu.step()==StepResult::Executed,"scalar fallback did not read the input page");
  check(fresh.cpu.read64(input_pte)&0x20,"scalar read failed to set the accessed bit");
  nx.cpu.efer |= 0x800;
  nx.cpu.write64(code_pte,nx.cpu.read64(code_pte)|(UINT64_C(1)<<63));
  nx.cpu.memory.invalidate_page_tables();
  check(!nx.cpu.try_sha256_loop_batch(624,deadline),"executed NX code");
  first_reject(nx.cpu,Cpu::RamProbeReject::PageProtection,"code",code);
  reserved.cpu.efer &= ~UINT64_C(0x800);
  reserved.cpu.write64(input_pte,reserved.cpu.read64(input_pte)|(UINT64_C(1)<<63));
  reserved.cpu.memory.invalidate_page_tables();
  check(!reserved.cpu.try_sha256_loop_batch(624,deadline),"accepted reserved PTE");
  first_reject(reserved.cpu,Cpu::RamProbeReject::ReservedPte,"input",input+4096);
  prefix.cpu.regs[Cpu::R10]=input+4096-64;
  remap_input(prefix.cpu,0,false);
  check(prefix.cpu.try_sha256_loop_batch(624,deadline)==156 &&
        !prefix.cpu.sha256_loop_stats().memory_rejects,"a committed prefix counted as a rejection");
  check(!prefix.cpu.try_sha256_loop_batch(468,deadline),"accepted the uncommitted suffix");
  first_reject(prefix.cpu,Cpu::RamProbeReject::PageNotPresent,"input",input+4096);
  // Relocate the same code and its RIP-relative constants as a unit. Change
  // only the physical mapping of the second constants page.
  for (unsigned tail=16;tail<sizeof(sha::Schedule);tail+=16) {
    auto layout=fixture;
    const auto slide=4096-tail-layout.k%4096;
    layout.entry+=slide;
    layout.k+=slide;
    layout.shuffle+=slide;
    PcMachine fast,reference;
    const auto second_page=layout.k+tail;
    const auto pte=0x6000+8*(second_page/4096);
    for(auto* m:{&fast,&reference}) {
      prepare(*m,layout,input,2,tail);
      remap_input(m->cpu,input+4096,true);
      m->cpu.memory.write_block(0x45000,layout.constants.data()+tail,layout.constants.size()-tail);
      m->cpu.write64(pte,0x45023);
      m->cpu.memory.invalidate_page_tables();
    }
    check(fast.cpu.try_sha256_loop_batch(312,deadline)==312,"second constants page not batched");
    for(unsigned i=0;i<312;++i) check(reference.cpu.step()==StepResult::Executed,"scalar constants fault");
    compare(fast.cpu,reference.cpu);
    if (tail==16) {
      prepare(fast,layout,input,2,tail);
      remap_input(fast.cpu,input+4096,true);
      fast.cpu.write64(pte,0);
      fast.cpu.memory.invalidate_page_tables();
      const auto prior=fast.cpu.instructions;
      check(!fast.cpu.try_sha256_loop_batch(312,deadline) && fast.cpu.instructions==prior,
            "missing constants page retired work");
      first_reject(fast.cpu,Cpu::RamProbeReject::PageNotPresent,"constants",second_page);
#if defined(MUNDO_X_PC_STATE_RAM) && MUNDO_X_PC_STATE_RAM
      prepare(reference,layout,input,2,tail);
      reference.cpu.memory.attach_quantum_authority(std::make_shared<UnresolvedByte>(second_page));
      check(!reference.cpu.try_sha256_loop_batch(312,deadline),"consumed unresolved constants");
      first_reject(reference.cpu,Cpu::RamProbeReject::QuantumBytes,"constants",second_page);
#endif
    }
  }
  std::cout<<"CROSS_PAGE_SHA cpu_pairs=63 blocks=252 cross_page_blocks=63 memory_rejects=0 native_guest_steps="
           <<compared_steps<<" scalar_guest_steps="<<compared_steps<<" native_host_ns="<<host_native_ns
           <<" scalar_host_ns="<<host_scalar_ns<<" unmapped_and_mmio=pass\n";
}

}  // namespace

int main(int argc, char** argv) {
  try {
    check(argc == 2 || argc == 4, "pass winload.efi [bootx64.efi bootmgr.efi] from the original ISO");
    std::ifstream image(argv[1], std::ios::binary);
    const Fixture fixture{read_at<sha::code_size>(image, 0x103b34),
                          read_at<sizeof(sha::Schedule)>(image, 0x18e200),
                          read_at<sha::byte_swap_mask.size()>(image, 0x195b60)};
    check(fixture.mask == sha::byte_swap_mask &&
          sha::digest_code(fixture.body.data()) == sha::code_digest, "wrong winload revision");

    std::uint64_t accelerated_blocks = 0, arm_blocks = 0;
    for (unsigned seed = 1; seed <= 30; ++seed) {
      const auto blocks = seed % 2 ? 17U : 71U;
      const unsigned budget_blocks = seed % 3 == 0 ? 3 : blocks;
      const auto start = input + (seed % 5 == 0 ? 4096 - 128 : 0);
      PcMachine accelerated, scalar;
      // Preserve semantics even when the guest round constants differ.
      auto alternative = fixture;
      if (seed % 7 == 0) alternative.constants[seed] ^= 0x3b;
      prepare(accelerated, alternative, start, blocks, seed);
      prepare(scalar, alternative, start, blocks, seed);
      const auto retired = accelerated.cpu.try_sha256_loop_batch(
          budget_blocks * sha::steps_per_block + 13, Cpu::EtherLoopWork::Clock::time_point::max());
      check(retired == budget_blocks * sha::steps_per_block, "SHA grant or page span shortened unexpectedly");
      for (unsigned step = 0; step < retired; ++step)
        check(scalar.cpu.step() == StepResult::Executed, "original SHA instruction faulted");
      compare(accelerated.cpu, scalar.cpu);
      const auto& stats = accelerated.cpu.sha256_loop_stats();
      check(stats.steps == retired && stats.blocks == retired / sha::steps_per_block && stats.batches == 1,
            "SHA retirement telemetry mismatch");
      accelerated_blocks += stats.blocks;
      arm_blocks += stats.arm_sha2_blocks;
    }

    const auto deadline = Cpu::EtherLoopWork::Clock::time_point::max();
    PcMachine changed_code, changed_mask;
    prepare(changed_code, fixture, input, 4, 31);
    check(!changed_code.cpu.try_sha256_loop_batch(155, deadline), "accepted an incomplete device grant");
    check(!changed_code.cpu.try_sha256_loop_batch(624, {}), "batch ignored an expired deadline");
    check(changed_code.cpu.try_sha256_loop_batch(156, deadline) == 156, "could not seed a verified signature");
    changed_code.cpu.write8(code + 12, fixture.body[12] ^ 1);
    check(!changed_code.cpu.try_sha256_loop_batch(624, deadline), "code modification reused a stale signature");
    prepare(changed_mask, fixture, input, 4, 32);
    changed_mask.cpu.write8(code + sha::shuffle_offset, 0);
    check(!changed_mask.cpu.try_sha256_loop_batch(624, deadline), "accepted a different shuffle mask");
    if(argc==4) {
      for(unsigned variant=0;variant<2;++variant) {
        std::ifstream efi(argv[2+variant],std::ios::binary);
        const bool bootx64=variant==0;
        Fixture layout{read_at<sha::code_size>(efi,bootx64?0xde358:0xd9f08),
                       read_at<sizeof(sha::Schedule)>(efi,bootx64?0x15200:0x14200),
                       read_at<sha::byte_swap_mask.size()>(efi,bootx64?0x1e960:0x1d970),
                       bootx64?0xdef58u:0xdab08u,bootx64?0x15e00u:0x14e00u,bootx64?0x1f560u:0x1e570u};
        PcMachine accelerated,scalar;
        for(auto* m:{&accelerated,&scalar})prepare(*m,layout,input+4096-31,4,42);
        check(accelerated.cpu.try_sha256_loop_batch(2*156,deadline)==2*156,"real EFI opcodes rejected");
        for(unsigned i=0;i<2*156;++i)check(scalar.cpu.step()==StepResult::Executed,"scalar EFI fault");
        compare(accelerated.cpu,scalar.cpu);
        const auto& stats=accelerated.cpu.sha256_loop_stats();
        std::cout<<(bootx64?"BOOTX64":"BOOTMGR")<<" steps="<<stats.steps<<" blocks="<<stats.blocks
                 <<" memory_rejects="<<stats.memory_rejects<<" signature_rejects="<<stats.signature_rejects
                 <<" arm_sha2_blocks="<<stats.arm_sha2_blocks<<'\n';
        const auto offset=bootx64?630u:67u;
        accelerated.cpu.write8(layout.entry+offset,layout.body[offset]^1);
        check(!accelerated.cpu.try_sha256_loop_batch(156,deadline) &&
              stats.signature_rejects==1,"code write on either page or changed operand topology overlooked");
      }
    }
    crossing_cases(fixture);
    std::cout << "WINLOAD_SHA256_BATCH_PASS cases=30 blocks=" << accelerated_blocks
              << " arm_sha2_blocks=" << arm_blocks << '\n';
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
