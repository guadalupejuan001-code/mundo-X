#include "../long_mode_guest.hpp"
#include "../x86_cpu.hpp"

#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
using cosmic_pc::Cpu;
using cosmic_pc::FaultCode;
using cosmic_pc::StepResult;

constexpr std::uint32_t kTscMsr = 0x10;
constexpr std::uint32_t kTscAuxMsr = 0xc0000103;
constexpr std::uint32_t kRdtscpFeature = 1U << 27;
constexpr std::uint64_t kEntry = 0xa000;

void check(bool value, const char* reason) {
  if (!value) throw std::runtime_error(reason);
}

void emit(Cpu& cpu, std::initializer_list<std::uint8_t> code, std::uint64_t ip = kEntry) {
  cpu.memory.write_block(ip, code.begin(), code.size());
  cpu.eip = ip;
  cpu.fault.reset();
}

void step(Cpu& cpu) {
  if (cpu.step() != StepResult::Executed)
    throw std::runtime_error(cpu.fault ? cpu.fault->describe() : "unexpected halt");
}

void fault(Cpu& cpu, FaultCode error, const char* reason) {
  const auto registers = cpu.regs;
  const auto flags = cpu.eflags;
  const auto ip = cpu.eip;
  const auto instructions = cpu.instructions;
  check(cpu.step() == StepResult::Faulted && cpu.fault && cpu.fault->code == error, reason);
  check(cpu.regs == registers && cpu.eflags == flags && cpu.eip == ip &&
        cpu.instructions == instructions, "fault changed architectural state");
}

bool advertises_rdtscp(Cpu& cpu) {
  emit(cpu, {0x0f, 0xa2});
  cpu.regs[Cpu::EAX] = 0x80000001U;
  step(cpu);
  return cpu.regs[Cpu::EDX] & kRdtscpFeature;
}

void set_msr_operands(Cpu& cpu, std::uint32_t number, std::uint64_t value) {
  cpu.regs[Cpu::ECX] = number;
  cpu.regs[Cpu::EDX] = value >> 32;
  cpu.regs[Cpu::EAX] = std::uint32_t(value);
}

void wrmsr(Cpu& cpu, std::uint32_t number, std::uint64_t value) {
  emit(cpu, {0x0f, 0x30});
  set_msr_operands(cpu, number, value);
  step(cpu);
}

std::uint64_t timestamp(const Cpu& cpu) {
  return (cpu.regs[Cpu::EDX] << 32) | std::uint32_t(cpu.regs[Cpu::EAX]);
}

std::uint64_t rdmsr(Cpu& cpu, std::uint32_t number) {
  emit(cpu, {0x0f, 0x32});
  cpu.regs[Cpu::ECX] = number;
  step(cpu);
  return timestamp(cpu);
}

void boot_long(Cpu& cpu) {
  cpu.reset();
  const auto disk = cosmic_pc::long_mode_boot_disk();
  cpu.memory.write_block(0x7c00, disk.data(), disk.size());
  cpu.interrupt_hook = [](Cpu& guest, std::uint8_t vector) {
    check(vector == 0x15 && guest.reg16(Cpu::EAX) == 0x2401, "unexpected boot interrupt");
    guest.a20_enabled = true;
    guest.set_reg8(4, 0);
    guest.set_flag(Cpu::CF, false);
    return true;
  };
  for (unsigned i = 0; i < 4000; ++i) {
    if (std::string_view(cpu.mode_name()) == "long64" && cpu.segments[Cpu::SS] == 0x10) {
      cpu.idtr = {0, 0};
      cpu.write64(0x1000, 0x2007);
      cpu.write64(0x2000, 0x3007);
      cpu.write64(0x3000, 0x0087); // Make the existing identity mapping accessible at CPL3.
      return;
    }
    step(cpu);
  }
  throw std::runtime_error("fixture did not reach long64");
}

void profile_and_cpu_local_state() {
  std::uint64_t shared_cycles = 42;
  Cpu bsp(4U << 20);
  Cpu ap(bsp.memory);
  bsp.set_shared_clock(&shared_cycles);
  ap.set_shared_clock(&shared_cycles);
  bsp.reset();
  ap.reset();
  bsp.idtr = {0, 0};
  check(!advertises_rdtscp(bsp), "default CPUID advertised RDTSCP");
  emit(bsp, {0x0f, 0x01, 0xf9});
  fault(bsp, FaultCode::InvalidInstruction, "default profile accepted RDTSCP");
  emit(bsp, {0x0f, 0x32});
  bsp.regs[Cpu::ECX] = kTscAuxMsr;
  fault(bsp, FaultCode::UnsupportedState, "default profile accepted IA32_TSC_AUX");

  bsp.use_windows_x64_profile();
  ap.use_windows_x64_profile();
  check(advertises_rdtscp(bsp), "Windows CPUID did not advertise RDTSCP");
  check(rdmsr(bsp, kTscAuxMsr) == 0 && rdmsr(ap, kTscAuxMsr) == 0,
        "IA32_TSC_AUX did not start at zero");
  constexpr std::uint32_t bsp_aux = 0xfedcba98, ap_aux = 0x76543210;
  wrmsr(bsp, kTscAuxMsr, bsp_aux);
  wrmsr(ap, kTscAuxMsr, ap_aux);
  check(rdmsr(bsp, kTscAuxMsr) == bsp_aux && rdmsr(ap, kTscAuxMsr) == ap_aux,
        "IA32_TSC_AUX failed to retain full, CPU-local values");
  for (auto* cpu : {&bsp, &ap}) {
    emit(*cpu, {0x0f, 0x01, 0xf9});
    step(*cpu);
    check(timestamp(*cpu) == shared_cycles * 64 && cpu->regs[Cpu::ECX] == (cpu == &bsp ? bsp_aux : ap_aux),
          "RDTSCP did not pair the shared clock with local IA32_TSC_AUX");
  }
  emit(bsp, {0x0f, 0x30});
  set_msr_operands(bsp, kTscAuxMsr, 0x100000000ULL);
  fault(bsp, FaultCode::ProtectionFault, "WRMSR accepted reserved high bits of IA32_TSC_AUX");
  check(rdmsr(bsp, kTscAuxMsr) == bsp_aux, "faulting WRMSR altered IA32_TSC_AUX");

  bsp.reset();
  check(rdmsr(bsp, kTscAuxMsr) == 0 && rdmsr(ap, kTscAuxMsr) == ap_aux,
        "CPU reset did not clear only the resetting CPU's IA32_TSC_AUX");
}

// Exercise architectural timestamp instructions against a shared platform
// clock. WRMSR changes the addressed processor's offset, never that clock or
// another processor's offset. In particular, writing zero is a valid rebase.
void shared_tsc_rebase_and_wrap() {
  std::uint64_t shared_cycles = 42;
  Cpu bsp(4U << 20);
  Cpu ap(bsp.memory);
  for (auto* cpu : {&bsp, &ap}) {
    cpu->use_windows_x64_profile();
    cpu->set_shared_clock(&shared_cycles);
    boot_long(*cpu);
  }
  constexpr std::uint32_t bsp_aux = 0x11223344, ap_aux = 0xaabbccdd;
  wrmsr(bsp, kTscAuxMsr, bsp_aux);
  wrmsr(ap, kTscAuxMsr, ap_aux);

  const auto check_views = [&](Cpu& cpu, std::uint64_t expected, std::uint32_t aux) {
    const auto flags = cpu.eflags;
    for (unsigned view = 0; view < 3; ++view) {
      cpu.regs[Cpu::EAX] = cpu.regs[Cpu::EDX] = UINT64_MAX;
      cpu.regs[Cpu::ECX] = view == 2 ? kTscMsr : UINT64_MAX;
      if (view == 0) emit(cpu, {0x0f, 0x31});
      else if (view == 1) emit(cpu, {0x0f, 0x01, 0xf9});
      else emit(cpu, {0x0f, 0x32});
      step(cpu);
      check(timestamp(cpu) == expected, "timestamp instruction used a different clock or offset");
      check(cpu.regs[Cpu::EAX] <= UINT32_MAX && cpu.regs[Cpu::EDX] <= UINT32_MAX,
            "timestamp instruction did not clear upper register halves");
      check(cpu.regs[Cpu::ECX] == (view == 1 ? aux : view == 2 ? kTscMsr : UINT64_MAX),
            "timestamp instruction changed ECX incorrectly");
      check(cpu.eflags == flags, "timestamp instruction changed EFLAGS");
    }
  };

  constexpr std::uint64_t initial_bsp = 0xfedcba9876543210ULL;
  constexpr std::uint64_t initial_ap = 0x0123456789abcdefULL;
  wrmsr(bsp, kTscMsr, initial_bsp);
  wrmsr(ap, kTscMsr, initial_ap);
  check(shared_cycles == 42, "WRMSR IA32_TSC changed the shared clock");
  check_views(bsp, initial_bsp, bsp_aux);
  check_views(ap, initial_ap, ap_aux);
  shared_cycles += 7;
  check_views(bsp, initial_bsp + 448, bsp_aux);
  check_views(ap, initial_ap + 448, ap_aux);

  wrmsr(bsp, kTscMsr, 0);
  check(shared_cycles == 49, "WRMSR IA32_TSC zero reset the platform clock");
  check_views(bsp, 0, bsp_aux);
  check_views(ap, initial_ap + 448, ap_aux);
  wrmsr(bsp, kTscMsr, UINT64_MAX - 31);
  ++shared_cycles;
  check_views(bsp, 32, bsp_aux);
  check_views(ap, initial_ap + 512, ap_aux);

  // The shared cycle counter and the 64-bit architectural TSC can wrap.
  // Both processors must advance by 64, retaining their distinct offsets.
  shared_cycles = UINT64_MAX;
  wrmsr(bsp, kTscMsr, 100);
  wrmsr(ap, kTscMsr, 200);
  shared_cycles = 0;
  check_views(bsp, 164, bsp_aux);
  check_views(ap, 264, ap_aux);

  // Refresh before establishing the offset, and notify the platform only
  // after the exact requested TSC is visible to a deadline implementation.
  unsigned reads = 0, writes = 0;
  std::uint64_t notified_tsc = 0;
  bsp.before_timestamp_read_hook = [&] { ++reads; shared_cycles += 3; };
  bsp.after_timestamp_write_hook = [&] { ++writes; notified_tsc = bsp.sampled_tsc(); };
  constexpr std::uint64_t requested = 0x23456789abcdef01ULL;
  wrmsr(bsp, kTscMsr, requested);
  check(reads == 1 && writes == 1 && notified_tsc == requested,
        "WRMSR IA32_TSC refreshed or notified in the wrong order");
  check(ap.sampled_tsc() == 456, "WRMSR IA32_TSC changed another CPU's offset");
  for (unsigned view = 0; view < 3; ++view) {
    if (view == 0) emit(bsp, {0x0f, 0x31});
    else if (view == 1) emit(bsp, {0x0f, 0x01, 0xf9});
    else { emit(bsp, {0x0f, 0x32}); bsp.regs[Cpu::ECX] = kTscMsr; }
    step(bsp);
    check(timestamp(bsp) == requested + 192 * (view + 1) && reads == view + 2,
          "timestamp instruction did not refresh the platform clock exactly once");
  }
  check(writes == 1, "timestamp read invoked the timestamp-write notification");
}

void startup_reset_preserves_timestamp_state() {
  std::uint64_t shared_cycles = 42;
  Cpu bsp(4U << 20);
  Cpu ap(bsp.memory);
  for (auto* cpu : {&bsp, &ap}) {
    cpu->use_windows_x64_profile();
    cpu->set_shared_clock(&shared_cycles);
    boot_long(*cpu);
  }
  constexpr std::uint64_t bsp_tsc = 0x123456789abcdef0ULL;
  constexpr std::uint64_t ap_tsc = 0xfedcba9876543210ULL;
  constexpr std::uint32_t bsp_aux = 0x1234abcd, ap_aux = 0x76543210;
  wrmsr(bsp, kTscMsr, bsp_tsc);
  wrmsr(ap, kTscMsr, ap_tsc);
  wrmsr(bsp, kTscAuxMsr, bsp_aux);
  wrmsr(ap, kTscAuxMsr, ap_aux);

  unsigned clock_reads = 0, timestamp_writes = 0;
  bsp.before_timestamp_read_hook = [&] { ++clock_reads; };
  bsp.after_timestamp_write_hook = [&] { ++timestamp_writes; };
  // Run RDMSR at the real-mode CS:IP selected by the reset, rather than
  // assuming the long-mode fixture's zero CS base.
  const auto read_reset_aux = [](Cpu& cpu) {
    const std::uint8_t code[] = {0x0f, 0x32};
    const auto address = cpu.real_mode_segment_address(Cpu::CS, std::uint16_t(cpu.eip));
    cpu.memory.write_block(address, code, sizeof(code));
    cpu.regs[Cpu::ECX] = kTscAuxMsr;
    step(cpu);
    return timestamp(cpu);
  };

  bsp.regs[Cpu::EBX] = UINT64_MAX;
  bsp.reset_preserving_timestamp_state(0x800, 0x30);
  check(bsp.is_real_mode() && bsp.segments[Cpu::CS] == 0x800 && bsp.eip == 0x30 &&
        bsp.regs[Cpu::EBX] == 0 && bsp.cr4 == 0,
        "timestamp-preserving reset did not reset execution state");
  check(bsp.sampled_tsc() == bsp_tsc && read_reset_aux(bsp) == bsp_aux,
        "startup reset erased the processor's timestamp offset or AUX");
  check(shared_cycles == 42 && ap.sampled_tsc() == ap_tsc && rdmsr(ap, kTscAuxMsr) == ap_aux,
        "startup reset changed the shared clock or another processor");

  shared_cycles += 5;
  bsp.reset_preserving_timestamp_state(0x1234, 0x5678);
  check(bsp.segments[Cpu::CS] == 0x1234 && bsp.eip == 0x5678 &&
        bsp.sampled_tsc() == bsp_tsc + 320 && read_reset_aux(bsp) == bsp_aux,
        "successive startup reset failed to retain timestamp state as the clock advanced");
  check(shared_cycles == 47 && clock_reads == 0 && timestamp_writes == 0,
        "timestamp-preserving reset sampled or rebased the platform clock");

  // The power-on/reset path still clears local timestamp state. A shared
  // board clock is owned by the board, so Cpu::reset must not zero it.
  bsp.reset();
  check(bsp.sampled_tsc() == 47 * 64 && read_reset_aux(bsp) == 0,
        "ordinary reset no longer clears the timestamp offset and AUX");
  check(shared_cycles == 47 && ap.sampled_tsc() == ap_tsc + 320 &&
        rdmsr(ap, kTscAuxMsr) == ap_aux && clock_reads == 0 && timestamp_writes == 0,
        "ordinary reset changed another CPU, the board clock, or invoked timestamp hooks");
}

void clock_and_privilege() {
  Cpu cpu(4U << 20);
  cpu.use_windows_x64_profile();
  boot_long(cpu);

  constexpr std::uint32_t aux = 0x89abcdef;
  constexpr std::uint64_t tsc = 0x12345678ffffffe0ULL;
  constexpr std::uint32_t flags = 2 | Cpu::CF | Cpu::OF | Cpu::DF;
  constexpr std::uint32_t tsd = 1U << 2;
  emit(cpu, {0x0f, 0x22, 0xe0}); // MOV CR4,RAX.
  cpu.regs[Cpu::EAX] = cpu.cr4 | tsd;
  step(cpu);
  check(cpu.cr4 & tsd, "fixture did not let the guest enable CR4.TSD");
  wrmsr(cpu, kTscAuxMsr, aux);
  const auto rebase_instruction = cpu.instructions;
  wrmsr(cpu, kTscMsr, tsc);
  cpu.eflags = flags;
  cpu.regs[Cpu::EAX] = cpu.regs[Cpu::ECX] = cpu.regs[Cpu::EDX] = UINT64_MAX;
  cpu.regs[Cpu::EBX] = cpu.regs[9] = UINT64_MAX;
  emit(cpu, {0x66, 0x49, 0x0f, 0x01, 0xf9, 0x0f, 0x31});
  step(cpu);
  check(cpu.eip == kEntry + 5 && cpu.regs[Cpu::EDX] == 0x12345679 && cpu.regs[Cpu::EAX] == 0x20 &&
        cpu.regs[Cpu::ECX] == aux, "RDTSCP did not return zero-extended EDX:EAX and ECX");
  check(cpu.eflags == flags && cpu.regs[Cpu::EBX] == UINT64_MAX && cpu.regs[9] == UINT64_MAX,
        "RDTSCP changed flags or registers outside EAX, EDX and ECX");
  step(cpu);
  check(timestamp(cpu) == tsc + 128 && cpu.regs[Cpu::ECX] == aux,
        "RDTSC did not use the same clock or preserve ECX");
  emit(cpu, {0xf0, 0x0f, 0x01, 0xf9});
  fault(cpu, FaultCode::InvalidInstruction, "LOCK RDTSCP did not raise #UD");

  // Use the architectural SYSRET transition to execute at CPL3 in the same address space.
  wrmsr(cpu, 0xc0000081U, 0x20ULL << 48); // STAR.
  wrmsr(cpu, 0xc0000080U, cpu.efer | 1U); // EFER.SCE.
  cpu.regs[Cpu::ECX] = kEntry + 3;
  cpu.regs[11] = 2;
  emit(cpu, {0x48, 0x0f, 0x07, 0x0f, 0x01, 0xf9});
  step(cpu);
  check(cpu.cpl() == 3 && cpu.eip == kEntry + 3, "fixture did not reach CPL3");
  unsigned clock_reads = 0;
  cpu.before_timestamp_read_hook = [&] { ++clock_reads; };
  fault(cpu, FaultCode::ProtectionFault, "CPL3 RDTSCP with TSD set did not raise #GP");
  check(clock_reads == 0, "faulting RDTSCP sampled the clock");
  cpu.cr4 &= ~tsd; // Retry the same instruction with TSD clear.
  cpu.fault.reset();
  const auto expected_ticks = tsc + (cpu.instructions - rebase_instruction) * 64;
  step(cpu);
  check(cpu.regs[Cpu::ECX] == aux && timestamp(cpu) == expected_ticks && clock_reads == 1,
        "CPL3 RDTSCP with TSD clear failed to observe the current counter and AUX");
  emit(cpu, {0x0f, 0x32});
  cpu.regs[Cpu::ECX] = kTscAuxMsr;
  fault(cpu, FaultCode::ProtectionFault, "CPL3 RDMSR IA32_TSC_AUX did not raise #GP");
  emit(cpu, {0x0f, 0x30});
  fault(cpu, FaultCode::ProtectionFault, "CPL3 WRMSR IA32_TSC_AUX did not raise #GP");

  cpu.cr4 |= tsd;
  emit(cpu, {0x0f, 0x31});
  const auto reads_before_fault = clock_reads;
  fault(cpu, FaultCode::ProtectionFault, "CPL3 RDTSC with TSD set did not raise #GP");
  check(clock_reads == reads_before_fault, "faulting RDTSC sampled the clock");
  cpu.cr4 &= ~tsd;
  cpu.fault.reset();
  const auto expected_rdtsc = cpu.sampled_tsc();
  step(cpu);
  check(timestamp(cpu) == expected_rdtsc && clock_reads == reads_before_fault + 1,
        "CPL3 RDTSC with TSD clear did not read the timestamp");

  unsigned timestamp_writes = 0;
  cpu.after_timestamp_write_hook = [&] { ++timestamp_writes; };
  const auto denied_tsc = cpu.sampled_tsc();
  const auto reads_before_msr = clock_reads;
  emit(cpu, {0x0f, 0x32});
  cpu.regs[Cpu::ECX] = kTscMsr;
  fault(cpu, FaultCode::ProtectionFault, "CPL3 RDMSR IA32_TSC did not raise #GP");
  emit(cpu, {0x0f, 0x30});
  set_msr_operands(cpu, kTscMsr, 0);
  fault(cpu, FaultCode::ProtectionFault, "CPL3 WRMSR IA32_TSC did not raise #GP");
  check(cpu.sampled_tsc() == denied_tsc && clock_reads == reads_before_msr && timestamp_writes == 0,
        "faulting timestamp MSR access observed or changed the clock");

  emit(cpu, {0xf0, 0x0f, 0x31});
  fault(cpu, FaultCode::InvalidInstruction, "LOCK RDTSC did not raise #UD");
  check(clock_reads == reads_before_msr, "LOCK RDTSC sampled the clock before #UD");
}
} // namespace

int main() {
  try {
    profile_and_cpu_local_state();
    shared_tsc_rebase_and_wrap();
    startup_reset_preserves_timestamp_state();
    clock_and_privilege();
    std::cout << "RDTSCP_PASS profile=windows cpl=0,3 reserved_bits=checked shared_clock=1 cpu_local=1"
                 " tsc_rebase=forward,zero wrap=1 timestamp_views=3 fault_before_clock=1"
                 " startup_preserves_tsc_aux=1 cold_reset_clears=1\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "RDTSCP_FAIL " << error.what() << '\n';
    return 1;
  }
}
