#include "../long_mode_guest.hpp"
#include "../x86_cpu.hpp"

#include <array>
#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
using cosmic_pc::Cpu;
using cosmic_pc::FaultCode;
using cosmic_pc::StepResult;

constexpr std::uint32_t kEfer = 0xc0000080U;
constexpr std::uint32_t kApicBase = 0x1bU;
constexpr std::uint32_t kStar = 0xc0000081U;
constexpr std::uint32_t kLstar = 0xc0000082U;
constexpr std::uint32_t kCstar = 0xc0000083U;
constexpr std::uint32_t kFmask = 0xc0000084U;
constexpr std::uint32_t kGsBase = 0xc0000101U;
constexpr std::uint32_t kKernelGsBase = 0xc0000102U;
constexpr std::uint64_t kKernel = 0xa000, kUser = 0x11000, kStack = 0x1afe00;
constexpr std::uint64_t kUserGs = 0x18000, kKernelGs = 0x19000;
constexpr std::uint64_t kStarValue = (0x20ULL << 48) | (0x38ULL << 32);
constexpr std::uint64_t kNoncanonical = 0x0000800000000000ULL;
unsigned checks = 0;

void check(bool ok, const char* reason) {
  ++checks;
  if (!ok) throw std::runtime_error(reason);
}

void write(Cpu& cpu, std::uint64_t address, std::initializer_list<std::uint8_t> code) {
  cpu.memory.write_block(address, code.begin(), code.size());
}

void program(Cpu& cpu, std::initializer_list<std::uint8_t> code, std::uint64_t address = kKernel) {
  write(cpu, address, code);
  cpu.eip = address;
  cpu.halted = false;
  cpu.fault.reset();
}

void step(Cpu& cpu) {
  if (cpu.step() != StepResult::Executed)
    throw std::runtime_error(cpu.fault ? cpu.fault->describe() : "unexpected halt");
}

void fault(Cpu& cpu, FaultCode code, const char* reason) {
  const auto regs = cpu.regs;
  const auto segments = cpu.segments;
  const auto flags = cpu.eflags;
  const auto ip = cpu.eip;
  check(cpu.step() == StepResult::Faulted && cpu.fault && cpu.fault->code == code, reason);
  check(cpu.regs == regs && cpu.segments == segments && cpu.eflags == flags && cpu.eip == ip,
        "fault did not preserve architectural state");
}

void boot(Cpu& cpu, std::string_view desired = "long64") {
  const auto disk = cosmic_pc::long_mode_boot_disk();
  cpu.reset();
  cpu.memory.write_block(0x7c00, disk.data(), disk.size());
  cpu.interrupt_hook = [](Cpu& guest, std::uint8_t vector) {
    if (vector != 0x15 || guest.reg16(Cpu::EAX) != 0x2401)
      guest.fail("unexpected BIOS interrupt");
    guest.a20_enabled = true;
    guest.set_reg8(4, 0);
    guest.set_flag(Cpu::CF, false);
    return true;
  };
  for (unsigned i = 0; i < 4000; ++i) {
    if (cpu.mode_name() == desired && cpu.segments[Cpu::SS] == 0x10) {
      cpu.idtr = {0, 0}; // Report the original fault directly in negative cases.
      if (desired == "long64") {
        cpu.write64(0x1000, 0x2007);
        cpu.write64(0x2000, 0x3007);
        cpu.write64(0x3000, 0x0087);
      }
      return;
    }
    step(cpu);
  }
  throw std::runtime_error("did not reach requested mode");
}

void write_msr(Cpu& cpu, std::uint32_t number, std::uint64_t value) {
  program(cpu, {0x0f, 0x30});
  cpu.regs[Cpu::ECX] = number;
  cpu.regs[Cpu::EDX] = value >> 32;
  cpu.regs[Cpu::EAX] = std::uint32_t(value);
  step(cpu);
}

std::uint64_t read_msr(Cpu& cpu, std::uint32_t number) {
  program(cpu, {0x0f, 0x32});
  cpu.regs[Cpu::ECX] = number;
  step(cpu);
  return (cpu.regs[Cpu::EDX] << 32) | cpu.regs[Cpu::EAX];
}

void configure(Cpu& cpu) {
  boot(cpu);
  write_msr(cpu, kStar, kStarValue);
  write_msr(cpu, kLstar, kKernel);
  write_msr(cpu, kCstar, kKernel + 0x100);
  write_msr(cpu, kFmask, Cpu::IF | Cpu::DF);
  write_msr(cpu, kEfer, cpu.efer | 1U);
  write_msr(cpu, kGsBase, kUserGs);
  write_msr(cpu, kKernelGsBase, kKernelGs);
  check(read_msr(cpu, kStar) == kStarValue && read_msr(cpu, kLstar) == kKernel &&
            read_msr(cpu, kCstar) == kKernel + 0x100 &&
            read_msr(cpu, kFmask) == (Cpu::IF | Cpu::DF) && (read_msr(cpu, kEfer) & 1U),
        "MSRs must round-trip through actual guest WRMSR/RDMSR");
}

void call_and_return() {
  Cpu cpu(4U << 20);
  configure(cpu);
  cpu.gdtr.limit = 0; // STAR uses fixed hidden attributes irrespective of descriptor availability.
  constexpr auto saved_flags = Cpu::IF | Cpu::DF | Cpu::CF | 2U;
  program(cpu, {0x48, 0x0f, 0x07}, kKernel + 0x200); // SYSRETQ to user.
  write(cpu, kUser, {0x0f, 0x05, 0x90});             // SYSCALL, NOP.
  write(cpu, kKernel, {
      0x0f, 0x01, 0xf8,                               // SWAPGS.
      0x65, 0x48, 0x8b, 0x04, 0x25, 0, 0, 0, 0,     // MOV RAX,GS:[0].
      0x0f, 0x01, 0xf8,                               // SWAPGS.
      0x48, 0x0f, 0x07});                             // SYSRETQ.
  constexpr auto marker = 0x97d35af41b2c5608ULL;
  cpu.write64(kKernelGs, marker);
  cpu.regs[Cpu::ECX] = kUser;
  cpu.regs[Cpu::ESP] = kStack;
  cpu.regs[Cpu::R11] = saved_flags | 0x30000U; // SYSRET clears RF and VM.
  step(cpu);
  check(cpu.cpl() == 3 && cpu.eip == kUser && cpu.segments[Cpu::CS] == 0x33 &&
            cpu.segments[Cpu::SS] == 0x2b && cpu.eflags == saved_flags,
        "SYSRETQ must restore RIP, flags and fixed ring-three selectors");

  step(cpu);
  check(cpu.cpl() == 0 && cpu.eip == kKernel && cpu.segments[Cpu::CS] == 0x38 &&
            cpu.segments[Cpu::SS] == 0x40, "SYSCALL must enter the STAR/LSTAR kernel");
  check(cpu.regs[Cpu::ECX] == kUser + 2 && cpu.regs[Cpu::R11] == saved_flags &&
            cpu.eflags == (Cpu::CF | 2U), "SYSCALL must save the caller and apply FMASK");
  check(cpu.regs[Cpu::ESP] == kStack, "SYSCALL must leave RSP with the caller's value");

  step(cpu); step(cpu);
  check(cpu.gs_base == kKernelGs && cpu.regs[Cpu::EAX] == marker,
        "kernel GS memory reference must use the base installed by SWAPGS");
  step(cpu);
  check(cpu.gs_base == kUserGs, "second SWAPGS must restore the original GS base");
  step(cpu);
  check(cpu.cpl() == 3 && cpu.eip == kUser + 2 && cpu.regs[Cpu::ESP] == kStack &&
            cpu.eflags == saved_flags, "system-call round trip must restore caller state");
  step(cpu);
  check(cpu.eip == kUser + 3, "caller must execute its next instruction");
}

void compatibility_and_invalid_modes() {
  Cpu cpu(4U << 20);
  configure(cpu);
  program(cpu, {0x0f, 0x07});
  write(cpu, kUser, {0x0f, 0x05, 0x0f, 0x07, 0x0f, 0x01, 0xf8});
  cpu.regs[Cpu::ECX] = 0xfedcba9800000000ULL | kUser;
  cpu.regs[Cpu::ESP] = 0x1234567800000000ULL | kStack;
  cpu.regs[Cpu::R11] = 2;
  step(cpu);
  check(std::string_view(cpu.mode_name()) == "compat32" && cpu.cpl() == 3 &&
            cpu.eip == kUser && cpu.segments[Cpu::CS] == 0x23 && cpu.segments[Cpu::SS] == 0x2b &&
            cpu.regs[Cpu::ESP] == (0x1234567800000000ULL | kStack),
        "SYSRET without REX.W must enter 32-bit compatibility without changing RSP");
  fault(cpu, FaultCode::InvalidInstruction, "compatibility SYSCALL must raise #UD");
  program(cpu, {0x0f, 0x07}, kUser + 2);
  fault(cpu, FaultCode::InvalidInstruction, "compatibility SYSRET must raise #UD");
  program(cpu, {0x0f, 0x01, 0xf8}, kUser + 4);
  fault(cpu, FaultCode::InvalidInstruction, "compatibility SWAPGS must raise #UD");
}

void privilege_canonical_reset() {
  Cpu cpu(4U << 20);
  configure(cpu);
  for (const auto number : {kLstar, kKernelGsBase}) {
    const auto old = read_msr(cpu, number);
    program(cpu, {0x0f, 0x30});
    cpu.regs[Cpu::ECX] = number;
    cpu.regs[Cpu::EDX] = kNoncanonical >> 32;
    cpu.regs[Cpu::EAX] = 0;
    fault(cpu, FaultCode::ProtectionFault, "noncanonical address MSR write must raise #GP");
    check(read_msr(cpu, number) == old, "faulting WRMSR must preserve prior value");
  }
  program(cpu, {0x48, 0x0f, 0x07});
  cpu.regs[Cpu::ECX] = kNoncanonical;
  fault(cpu, FaultCode::ProtectionFault, "SYSRETQ to noncanonical RCX must raise #GP");

  program(cpu, {0x48, 0x0f, 0x07});
  cpu.regs[Cpu::ECX] = kUser;
  cpu.regs[Cpu::R11] = 2;
  step(cpu);
  program(cpu, {0x0f, 0x01, 0xf8}, kUser);
  fault(cpu, FaultCode::ProtectionFault, "ring-three SWAPGS must raise #GP");
  check(cpu.gs_base == kUserGs, "rejected SWAPGS changed GS");
  program(cpu, {0x48, 0x0f, 0x07}, kUser);
  fault(cpu, FaultCode::ProtectionFault, "ring-three SYSRET must raise #GP");
  program(cpu, {0xf0, 0x0f, 0x05}, kUser);
  fault(cpu, FaultCode::InvalidInstruction, "LOCK SYSCALL must raise #UD");

  boot(cpu);
  check((read_msr(cpu, kEfer) & 1U) == 0 && read_msr(cpu, kKernelGsBase) == 0 &&
            read_msr(cpu, kLstar) == 0 && read_msr(cpu, kCstar) == 0 &&
            read_msr(cpu, kFmask) == 0 && read_msr(cpu, kStar) == 0,
        "CPU reset must clear system-call and kernel GS MSRs");
  program(cpu, {0x0f, 0x05});
  fault(cpu, FaultCode::InvalidInstruction, "disabled SYSCALL must raise #UD");
}

void apic_msr() {
  Cpu cpu(4U << 20);
  boot(cpu);
  constexpr std::uint64_t base = Cpu::kLocalApicAddress;
  constexpr std::uint64_t bsp = 1U << 8, enabled = 1U << 11;
  check(read_msr(cpu, kApicBase) == (base | bsp | enabled) && cpu.apic_global_enabled(),
        "the bootstrap CPU must reset with its local APIC at the board's MMIO base and enabled");
  write_msr(cpu, kApicBase, base);
  check(read_msr(cpu, kApicBase) == base && !cpu.apic_global_enabled(),
        "WRMSR must clear the writable BSP and global-enable bits");
  write_msr(cpu, kApicBase, base | enabled);
  check(read_msr(cpu, kApicBase) == (base | enabled) && cpu.apic_global_enabled(),
        "WRMSR must re-enable xAPIC without rewriting the BSP bit");
  for (const auto invalid : {base | enabled | (1U << 10), base | 1, base | (std::uint64_t{1} << 32)}) {
    program(cpu, {0x0f, 0x30});
    cpu.regs[Cpu::ECX] = kApicBase;
    cpu.regs[Cpu::EDX] = invalid >> 32;
    cpu.regs[Cpu::EAX] = std::uint32_t(invalid);
    fault(cpu, FaultCode::ProtectionFault, "the guest MSR must reject x2APIC and reserved bits");
    check(read_msr(cpu, kApicBase) == (base | enabled), "rejected WRMSR changed APIC state");
  }
  program(cpu, {0x0f, 0x30});
  cpu.regs[Cpu::ECX] = kApicBase;
  cpu.regs[Cpu::EAX] = 0xfee01800U;
  cpu.regs[Cpu::EDX] = 0;
  fault(cpu, FaultCode::UnsupportedState, "the virtual board does not relocate its APIC MMIO page");
  check(read_msr(cpu, kApicBase) == (base | enabled), "rejected APIC relocation changed the base");

  // A warm CPU reset restores the default even after software disables xAPIC.
  write_msr(cpu, kApicBase, base);
  configure(cpu);
  check(read_msr(cpu, kApicBase) == (base | bsp | enabled),
        "CPU reset did not restore xAPIC enable and bootstrap status");
  program(cpu, {0x48, 0x0f, 0x07});
  cpu.regs[Cpu::ECX] = kUser;
  cpu.regs[Cpu::R11] = 2;
  step(cpu);
  program(cpu, {0x0f, 0x32}, kUser);
  cpu.regs[Cpu::ECX] = kApicBase;
  fault(cpu, FaultCode::ProtectionFault, "APIC_BASE RDMSR requires CPL0");
  program(cpu, {0x0f, 0x30}, kUser);
  cpu.regs[Cpu::ECX] = kApicBase;
  fault(cpu, FaultCode::ProtectionFault, "APIC_BASE WRMSR requires CPL0");

  const auto apic_cpuid = [&] {
    program(cpu, {0x0f, 0xa2});
    cpu.regs[Cpu::EAX] = 1;
    step(cpu);
    check(!(cpu.regs[Cpu::ECX] & (1U << 21)), "x2APIC must remain unadvertised");
    return (cpu.regs[Cpu::EDX] & (1U << 9)) != 0;
  };
  boot(cpu);
  check(!apic_cpuid(), "CPU without a board must leave APIC unadvertised");
  cpu.set_local_apic_present(true);
  check(apic_cpuid(), "CPU must announce the attached and enabled xAPIC");
  write_msr(cpu, kApicBase, base | bsp);
  check(!apic_cpuid(), "globally disabled xAPIC must disappear from CPUID");
  boot(cpu);
  check(apic_cpuid(), "reset must preserve the board and restore global enable");
  cpu.set_local_apic_present(false);
  check(!apic_cpuid(), "CPUID must stop announcing the detached xAPIC");
}

void tsc_deadline_msr() {
  constexpr std::uint32_t tsc = 0x10, deadline_msr = 0x6e0;
  constexpr auto deadline_bit = 1U << 24;
  constexpr std::uint64_t target = 0x01234567fedcba98ULL;
  Cpu cpu(4U << 20);
  configure(cpu);
  cpu.set_local_apic_present(true);
  const auto advertises_deadline = [&] {
    program(cpu, {0x0f, 0xa2});
    cpu.regs[Cpu::EAX] = 1;
    step(cpu);
    return (cpu.regs[Cpu::ECX] & deadline_bit) != 0;
  };
  const auto reject_deadline_msr = [&](std::uint8_t opcode) {
    program(cpu, {0x0f, opcode});
    cpu.regs[Cpu::ECX] = deadline_msr;
    fault(cpu, FaultCode::ProtectionFault, "unavailable or unprivileged deadline MSR must fault");
    check(cpu.fault->error_code == 0, "deadline MSR faults must be #GP(0)");
  };
  check(!advertises_deadline(), "a boardless deadline must not be advertised");
  reject_deadline_msr(0x30);
  reject_deadline_msr(0x32);

  std::uint64_t deadline = 0, clock_cycles = 500, timestamp_at_write = 0;
  unsigned timestamp_syncs = 0, deadline_writes = 0;
  cpu.set_shared_clock(&clock_cycles);
  cpu.before_timestamp_read_hook = [&] { ++timestamp_syncs; };
  cpu.after_timestamp_write_hook = [&] { timestamp_at_write = cpu.sampled_tsc(); };
  cpu.tsc_deadline_read_hook = [&] { return deadline; };
  check(!advertises_deadline(), "a read hook alone cannot expose the deadline MSR");
  reject_deadline_msr(0x32);
  cpu.tsc_deadline_write_hook = [&](std::uint64_t value) {
    ++deadline_writes;
    deadline = value;
  };
  check(advertises_deadline(), "the complete APIC deadline must be advertised");
  write_msr(cpu, deadline_msr, target);
  check(read_msr(cpu, deadline_msr) == target && deadline_writes == 1,
        "deadline hooks must round-trip the full 64-bit value");
  write_msr(cpu, deadline_msr, 0);
  check(read_msr(cpu, deadline_msr) == 0 && deadline_writes == 2,
        "zero must reach the APIC disarm callback");

  check(cpu.sampled_tsc() == clock_cycles * Cpu::kTscTicksPerCycle && timestamp_syncs == 0,
        "a board sample must not recurse into a timing callback");
  write_msr(cpu, tsc, target);
  check(timestamp_at_write == target && timestamp_syncs == 1,
        "the timestamp write callback must see the offset after synchronization");
  clock_cycles += 9;
  check(read_msr(cpu, tsc) == target + 9 * Cpu::kTscTicksPerCycle && timestamp_syncs == 2,
        "the guest and the board must sample the same TSC with its offset");
  program(cpu, {0x0f, 0x31}); // RDTSC.
  step(cpu);
  check((cpu.regs[Cpu::EDX] << 32 | cpu.regs[Cpu::EAX]) == cpu.sampled_tsc() && timestamp_syncs == 3,
        "RDTSC must use the same synchronized clock as the deadline");

  cpu.set_local_apic_present(false);
  check(!advertises_deadline(), "deadline capability requires an attached local APIC");
  reject_deadline_msr(0x30);
  cpu.set_local_apic_present(true);
  program(cpu, {0x48, 0x0f, 0x07});
  cpu.regs[Cpu::ECX] = kUser;
  cpu.regs[Cpu::R11] = 2;
  step(cpu); // SYSRETQ to ring three.
  program(cpu, {0x0f, 0x30}, kUser);
  cpu.regs[Cpu::ECX] = deadline_msr;
  fault(cpu, FaultCode::ProtectionFault, "deadline WRMSR requires CPL0");
  program(cpu, {0x0f, 0x32}, kUser);
  cpu.regs[Cpu::ECX] = deadline_msr;
  fault(cpu, FaultCode::ProtectionFault, "deadline RDMSR requires CPL0");
  check(deadline_writes == 2, "a rejected deadline write must not reach the APIC");
}

void windows_cache_and_topology_enumeration() {
  Cpu cpu(4U << 20);
  boot(cpu);
  const auto query = [&](unsigned leaf, unsigned index = 0) {
    program(cpu, {0x0f, 0xa2});
    cpu.regs[Cpu::EAX] = leaf;
    cpu.regs[Cpu::ECX] = index;
    step(cpu);
    return std::array<std::uint64_t, 4>{
        cpu.regs[Cpu::EAX], cpu.regs[Cpu::EBX], cpu.regs[Cpu::ECX], cpu.regs[Cpu::EDX]};
  };
  const std::array<std::uint64_t, 4> empty{};
  check(query(2) == empty && query(4) == empty, "generic profile cache enumeration");
  check(query(0)[0] == 7 && query(0x0b) == empty && query(0x1f) == empty,
        "generic profile single-CPU topology must remain unchanged");
  cpu.configure_topology({3, 2}, 5);
  check(query(0)[0] == 0x0b && query(0x1f) == empty &&
        query(0x0b, 1) == std::array<std::uint64_t, 4>{3, 6, 0x201, 5},
        "generic profile SMP topology must remain unchanged");

  struct TopologyCase {
    cosmic_pc::CpuTopology topology;
    unsigned package_shift;
  };
  constexpr TopologyCase cases[] = {
      {{1, 1}, 0}, {{1, 2}, 1}, {{3, 1}, 2}, {{3, 2}, 3}, {{8, 2}, 4}};
  cpu.use_windows_x64_profile();
  for (const auto& [topology, package_shift] : cases) {
    const auto logical = topology.logical_processors();
    const unsigned smt_shift = topology.threads_per_core == 2;
    for (unsigned id = 0; id < logical; ++id) {
      cpu.configure_topology(topology, id);
      check(query(0)[0] >= 0x1f && query(2)[0] == 0xff01, "topology and cache discoverability");
      const auto version = query(1);
      check(version[1] >> 24 == id && ((version[1] >> 16) & 0xff) == logical &&
            bool(version[3] & (1U << 28)) == (logical > 1) && !(version[2] & (1U << 21)),
            "legacy CPUID topology and x2APIC capability");
      for (const unsigned leaf : {0x0b, 0x1f}) {
        check(query(leaf) == std::array<std::uint64_t, 4>{smt_shift, topology.threads_per_core, 0x100, id},
              "SMT level shift, count, type and APIC ID");
        check(query(leaf, 1) == std::array<std::uint64_t, 4>{package_shift, logical, 0x201, id},
              "core level shift, count, type and APIC ID");
        check(query(leaf, 2) == std::array<std::uint64_t, 4>{0, 0, 2, id} &&
              query(leaf, 0x100) == std::array<std::uint64_t, 4>{0, 0, 0, id} &&
              query(leaf, UINT32_MAX) == std::array<std::uint64_t, 4>{0, 0, 255, id},
              "topology terminators preserve APIC ID and only echo the low subleaf byte");
      }
      const auto clflush_bytes = ((version[1] >> 8) & 0xff) * 8;
      for (unsigned index = 0; index < 3; ++index) {
        const auto [eax, ebx, ecx, edx] = query(4, index);
        check((eax & 31) == index + 1 && ((eax >> 5) & 7) == (index == 2 ? 2U : 1U),
              "expected L1 data, L1 instruction and unified L2");
        check(((eax >> 14) & 0xfff) + 1 == topology.threads_per_core &&
              (eax >> 26) + 1 == topology.cores, "cache sharing disagrees with topology");
        const auto line_bytes = (ebx & 0xfff) + 1;
        const auto partitions = ((ebx >> 12) & 0x3ff) + 1;
        const auto ways = (ebx >> 22) + 1;
        check(line_bytes == 64 && line_bytes == clflush_bytes && partitions == 1 && ways == 8 &&
              line_bytes * partitions * ways * (ecx + 1) == (index == 2 ? 256U : 32U) * 1024,
              "cache dimensions disagree");
        check((eax & 0x3f00) == 0x100 && edx == 0, "cache flags and reserved fields");
      }
      check(query(4, 3) == empty && query(4, UINT32_MAX) == empty, "cache enumeration terminator");
      check(query(0x80000006U) == std::array<std::uint64_t, 4>{0, 0, 0x01006040U, 0},
            "extended cache geometry agrees with deterministic L2");
      check(query(0x20, 1) == query(0x1f, 1) && query(0x80000009U) == query(0x1f) &&
            query(UINT32_MAX, 2) == query(0x1f, 2),
            "inputs above either CPUID range select the highest basic leaf and honor ECX");
      check(query(3) == empty && query(0x40000000U) == empty && query(0x4fffffffU) == empty,
            "empty leaves and reserved software namespace do not claim unsupported features");
    }
  }
  std::cout << "WINDOWS_CACHE_ENUMERATION_PASS topologies=5 logical_cpu_cases=28 cpuid_0b_1f=1\n";
}

void sysenter_registers() {
  constexpr std::uint32_t cs = 0x174, esp = 0x175, eip = 0x176;
  constexpr std::uint64_t kernel_stack = 0xfffff80160004000ULL;
  constexpr std::uint64_t kernel_entry = 0xfffff80110001000ULL;
  Cpu cpu(4U << 20);
  cpu.use_windows_x64_profile();
  boot(cpu);
  write_msr(cpu, cs, 0x123456789abc0010ULL);
  write_msr(cpu, esp, kernel_stack);
  write_msr(cpu, eip, kernel_entry);
  check(read_msr(cpu, cs) == 0x9abc0010U && read_msr(cpu, esp) == kernel_stack &&
            read_msr(cpu, eip) == kernel_entry, "SYSENTER MSRs must preserve the architecturally readable bits");

  for (auto number : {esp, eip}) {
    program(cpu, {0x0f, 0x30});
    cpu.regs[Cpu::ECX] = number;
    cpu.regs[Cpu::EAX] = std::uint32_t(kNoncanonical);
    cpu.regs[Cpu::EDX] = kNoncanonical >> 32;
    fault(cpu, FaultCode::ProtectionFault, "WRMSR must reject a noncanonical SYSENTER pointer");
    check(read_msr(cpu, number) == (number == esp ? kernel_stack : kernel_entry),
          "failed WRMSR changed the SYSENTER pointer");
  }

  // The real x64 boot writes zero to CS, EIP and ESP in this order.
  program(cpu, {0x33, 0xc0, 0x33, 0xd2,
                0xb9, 0x74, 0x01, 0, 0, 0x0f, 0x30,
                0xb9, 0x76, 0x01, 0, 0, 0x0f, 0x30,
                0xb9, 0x75, 0x01, 0, 0, 0x0f, 0x30});
  for (unsigned i = 0; i < 8; ++i) step(cpu);
  check(cpu.eip == kKernel + 25 && read_msr(cpu, cs) == 0 && read_msr(cpu, esp) == 0 &&
            read_msr(cpu, eip) == 0, "the kernel must be able to clear all three SYSENTER MSRs");

  program(cpu, {0x0f, 0xa2});
  cpu.regs[Cpu::EAX] = 1;
  step(cpu);
  check(!(cpu.regs[Cpu::EDX] & (1U << 11)), "register storage alone must not advertise SEP");
  write_msr(cpu, cs, 0x10);
  write_msr(cpu, esp, kernel_stack);
  write_msr(cpu, eip, kernel_entry);
  boot(cpu);
  check(read_msr(cpu, cs) == 0 && read_msr(cpu, esp) == 0 && read_msr(cpu, eip) == 0,
        "CPU reset must clear SYSENTER MSRs");
}

void cache_writeback() {
  Cpu cpu(4U << 20);
  constexpr auto data = 0x10000;
  constexpr auto marker = 0x78563412U;
  const auto verify = [&] {
    program(cpu, {0x0f, 0x09, 0x90});
    cpu.write32(data, marker);
    cpu.regs[Cpu::EAX] = 0x9abcdef0U;
    cpu.eflags |= Cpu::CF | Cpu::DF;
    const auto registers = cpu.regs;
    const auto flags = cpu.eflags;
    const auto count = cpu.instructions;
    step(cpu);
    check(cpu.eip == kKernel + 2 && cpu.instructions == count + 1 &&
              cpu.regs == registers && cpu.eflags == flags && cpu.read32(data) == marker,
          "WBINVD must retire once and preserve guest RAM, registers and flags");
    step(cpu);
    check(cpu.eip == kKernel + 3, "execution did not continue after WBINVD");
  };
  verify();
  configure(cpu);
  verify();

  program(cpu, {0xf0, 0x0f, 0x09});
  fault(cpu, FaultCode::InvalidInstruction, "LOCK WBINVD must raise #UD even in ring zero");
  program(cpu, {0x48, 0x0f, 0x07}); // SYSRETQ to ring three.
  cpu.regs[Cpu::ECX] = kUser;
  cpu.regs[Cpu::R11] = 2;
  step(cpu);
  program(cpu, {0x0f, 0x09}, kUser);
  fault(cpu, FaultCode::ProtectionFault, "ring-three WBINVD must raise #GP(0)");
  check(cpu.fault->error_code == 0, "WBINVD #GP must have error code zero");
}
} // namespace

int main() {
  try {
    call_and_return();
    compatibility_and_invalid_modes();
    privilege_canonical_reset();
    apic_msr();
    tsc_deadline_msr();
    windows_cache_and_topology_enumeration();
    sysenter_registers();
    cache_writeback();
    Cpu debug_cpu(4U << 20);
    boot(debug_cpu);
    program(debug_cpu, {0x41,0x0f,0x23,0xc0, 0x41,0x0f,0x21,0xc1, 0x0f,0x21,0xfa});
    debug_cpu.regs[Cpu::R8] = 0x112233448abcdef0ULL;
    step(debug_cpu); // MOV DR0, R8.
    step(debug_cpu); // MOV R9, DR0.
    step(debug_cpu); // MOV RDX, DR7.
    check(debug_cpu.regs[Cpu::R9] == debug_cpu.regs[Cpu::R8] &&
          debug_cpu.regs[Cpu::EDX] == 0x400, "MOV DR retained virtual debug-register state");
    std::cout << "X86_SYSTEM64_PASS checks=" << checks
              << " syscall=1 sysret64=1 sysret32=1 swapgs=1 msr_roundtrip=1 sysenter_msrs=1 apic_base=1 tsc_deadline=1 wbinvd=1\n";
  } catch (const std::exception& error) {
    std::cerr << "X86_SYSTEM64_FAIL " << error.what() << '\n';
    return 1;
  }
}
