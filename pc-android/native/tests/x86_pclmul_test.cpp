#include "../long_mode_guest.hpp"
#include "../x86_cpu.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <random>
#include <stdexcept>
#include <utility>
#include <vector>

#if defined(__x86_64__) && !defined(__ANDROID__) && (defined(__GNUC__) || defined(__clang__))
#include <cpuid.h>
#include <immintrin.h>
#define X86_NATIVE_PCLMUL
#endif

namespace {
using cosmic_pc::Cpu;
using cosmic_pc::FaultCode;
using cosmic_pc::StepResult;
using Lanes = std::array<std::uint64_t, 2>;
using Vector = std::array<std::uint8_t, 16>;

constexpr std::uint64_t entry = 0xa000, data = 0xb100;
constexpr unsigned flags = Cpu::CF | Cpu::PF | Cpu::AF | Cpu::ZF | Cpu::SF | Cpu::OF | 2U;
constexpr unsigned mxcsr = 0x5fbc;
constexpr Lanes left{UINT64_MAX, 1ULL << 63}, right{3, 1ULL << 63};
constexpr std::array<Lanes, 4> expected{{
    {1, 1}, {1ULL << 63, 1}, {1ULL << 63, (1ULL << 63) - 1}, {0, 1ULL << 62}}};

void check(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}

Vector packed(const Lanes& lanes) {
  Vector bytes{};
  for (unsigned i = 0; i < bytes.size(); ++i)
    bytes[i] = std::uint8_t(lanes[i / 8] >> (8 * (i % 8)));
  return bytes;
}

StepResult instruction(Cpu& cpu, const std::vector<std::uint8_t>& code) {
  cpu.memory.write_block(entry, code.data(), code.size());
  cpu.eip = entry;
  cpu.halted = false;
  cpu.fault.reset();
  return cpu.step();
}

void execute(Cpu& cpu, const std::vector<std::uint8_t>& code) {
  if (instruction(cpu, code) != StepResult::Executed || cpu.fault)
    throw std::runtime_error(cpu.fault ? cpu.fault->describe() : "PCLMULQDQ did not retire");
  check(cpu.eip == entry + code.size() && cpu.eflags == flags && cpu.mxcsr == mxcsr,
        "PCLMULQDQ changed RIP, RFLAGS or MXCSR incorrectly");
}

void fault(Cpu& cpu, const std::vector<std::uint8_t>& code, FaultCode expected_code) {
  cpu.idtr = {};
  const auto xmm_before = cpu.xmm;
  const auto regs_before = cpu.regs;
  const auto retired = cpu.instructions;
  check(instruction(cpu, code) == StepResult::Faulted && cpu.fault && cpu.fault->code == expected_code,
        "Unexpected fault from PCLMULQDQ");
  check(cpu.eip == entry && cpu.eflags == flags && cpu.mxcsr == mxcsr && cpu.xmm == xmm_before &&
        cpu.regs == regs_before && cpu.instructions == retired,
        "Faulting PCLMULQDQ changed architectural state");
}

std::vector<std::uint8_t> encode(std::uint8_t immediate, bool memory) {
  // XMM9 is the first input and destination, with either XMM10 or [R10] as the other input.
  return {0x66, 0x45, 0x0f, 0x3a, 0x44, std::uint8_t(memory ? 0x0a : 0xca), immediate};
}

void boot_long_mode(Cpu& cpu) {
  const auto disk = cosmic_pc::long_mode_boot_disk();
  cpu.reset();
  cpu.memory.write_block(0x7c00, disk.data(), disk.size());
  cpu.interrupt_hook = [](Cpu& c, std::uint8_t vector) {
    if (vector != 0x15 || c.reg16(Cpu::EAX) != 0x2401) return false;
    c.a20_enabled = true;
    c.set_reg8(4, 0);
    c.set_flag(Cpu::CF, false);
    return true;
  };
  for (unsigned i = 0; i < 10000 && !cpu.halted; ++i)
    check(cpu.step() != StepResult::Faulted, "Failed to boot the x64 PCLMULQDQ fixture");
  check(cpu.halted && cpu.is_long_mode(), "PCLMULQDQ fixture did not enter long mode");
  cpu.cr4 |= 0x200;
  cpu.eflags = flags;
  cpu.mxcsr = mxcsr;
}

void fixed_cases(Cpu& cpu) {
  cpu.regs[Cpu::EAX] = 1;
  execute(cpu, {0x0f, 0xa2});
  check(!(cpu.regs[Cpu::ECX] & 2U), "Legacy profile advertised PCLMULQDQ");
  cpu.use_windows_x64_profile();
  cpu.regs[Cpu::EAX] = 1;
  execute(cpu, {0x0f, 0xa2});
  check(cpu.regs[Cpu::ECX] & 2U, "Windows profile omitted PCLMULQDQ");

  cpu.regs[Cpu::R10] = data;
  const auto right_bytes = packed(right);
  cpu.memory.write_block(data, right_bytes.data(), right_bytes.size());
  for (unsigned i = 0; i < 256; ++i) {
    const auto memory = (i & 2U) != 0;
    cpu.xmm[9] = packed(left);
    cpu.xmm[10] = right_bytes;
    execute(cpu, encode(std::uint8_t(i), memory));
    check(cpu.xmm[9] == packed(expected[(i & 1U) | ((i >> 3) & 2U)]) && cpu.xmm[10] == right_bytes,
          "PCLMULQDQ selected the wrong lane or used reserved immediate bits");
  }

  cpu.xmm[9] = packed(left);
  execute(cpu, {0x66, 0x45, 0x0f, 0x3a, 0x44, 0xc9, 0x11}); // XMM9, XMM9.
  check(cpu.xmm[9] == packed(expected[3]), "Aliased PCLMULQDQ result is incorrect");

  cpu.xmm[9] = packed(left);
  execute(cpu, {0x66, 0x44, 0x0f, 0x3a, 0x44, 0x0d, 0xf5, 0x10, 0, 0, 0x10});
  check(cpu.xmm[9] == packed(expected[2]), "RIP-relative addressing omitted the PCLMULQDQ immediate");

  for (const auto prefix : {0xf0, 0xf2, 0xf3})
    fault(cpu, {std::uint8_t(prefix), 0x66, 0x0f, 0x3a, 0x44, 0xc1, 0}, FaultCode::InvalidInstruction);
  fault(cpu, {0x0f, 0x3a, 0x44, 0xc1, 0}, FaultCode::InvalidInstruction);
  cpu.regs[Cpu::R10] = data + 1;
  fault(cpu, encode(0, true), FaultCode::ProtectionFault);
  cpu.regs[Cpu::R10] = 0x200000;
  fault(cpu, encode(0, true), FaultCode::PageFault);
  check(cpu.cr2 == 0x200000, "PCLMULQDQ did not record the source fault address");
  cpu.cr0 |= 8U;
  fault(cpu, encode(0, true), FaultCode::DeviceNotAvailable);
  cpu.cr0 &= ~8U;
  cpu.cr0 |= 4U;
  fault(cpu, encode(0, false), FaultCode::InvalidInstruction);
  cpu.cr0 &= ~4U;
  cpu.cr4 &= ~0x200U;
  fault(cpu, encode(0, false), FaultCode::InvalidInstruction);
  cpu.cr4 |= 0x200U;
}

void real_mode_case() {
  Cpu cpu(2U << 20);
  cpu.reset(0, entry);
  cpu.cr4 |= 0x200U;
  cpu.eflags = flags;
  cpu.mxcsr = mxcsr;
  cpu.xmm[0] = packed(left);
  cpu.xmm[1] = packed(right);
  execute(cpu, {0x66, 0x0f, 0x3a, 0x44, 0xc1, 0x10});
  check(cpu.xmm[0] == packed(expected[2]), "Real-mode PCLMULQDQ result is incorrect");
}

#ifdef X86_NATIVE_PCLMUL
template <std::size_t Immediate>
Lanes native(const Lanes& left_input, const Lanes& right_input, bool memory) {
  __m128i lhs, rhs;
  std::memcpy(&lhs, left_input.data(), sizeof(lhs));
  std::memcpy(&rhs, right_input.data(), sizeof(rhs));
  if (memory)
    asm volatile("pclmulqdq %2, %1, %0" : "+x" (lhs) : "m" (rhs), "i" (Immediate));
  else
    asm volatile("pclmulqdq %2, %1, %0" : "+x" (lhs) : "x" (rhs), "i" (Immediate));
  Lanes result;
  std::memcpy(result.data(), &lhs, sizeof(lhs));
  return result;
}

template <std::size_t... Immediate>
constexpr auto native_operations(std::index_sequence<Immediate...>) {
  return std::array{&native<Immediate>...};
}

unsigned compare_native(Cpu& cpu) {
  unsigned eax, ebx, ecx, edx;
  if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx) || !(ecx & 2U)) return 0;
  static constexpr auto oracle = native_operations(std::make_index_sequence<256>{});
  std::mt19937_64 random(0xc098f5d3U);
  unsigned comparisons = 0;
  cpu.regs[Cpu::R10] = data;
  for (unsigned immediate = 0; immediate < oracle.size(); ++immediate) {
    for (unsigned i = 0; i < 16; ++i) {
      const Lanes lhs{random(), random()}, rhs{random(), random()};
      const auto rhs_bytes = packed(rhs);
      cpu.memory.write_block(data, rhs_bytes.data(), rhs_bytes.size());
      for (const bool memory : {false, true}) {
        cpu.xmm[9] = packed(lhs);
        cpu.xmm[10] = rhs_bytes;
        execute(cpu, encode(std::uint8_t(immediate), memory));
        check(cpu.xmm[9] == packed(oracle[immediate](lhs, rhs, memory)) && cpu.xmm[10] == rhs_bytes,
              "PCLMULQDQ result differs from the host instruction");
        ++comparisons;
      }
    }
  }
  return comparisons;
}
#endif
} // namespace

int main() try {
  Cpu cpu(4U << 20);
  boot_long_mode(cpu);
  fixed_cases(cpu);
  real_mode_case();
  unsigned comparisons = 0;
#ifdef X86_NATIVE_PCLMUL
  comparisons = compare_native(cpu);
#endif
  std::cout << "X86_PCLMUL_PASS immediate_values=256 native_comparisons=" << comparisons << '\n';
  return 0;
} catch (const std::exception& error) {
  std::cerr << "X86_PCLMUL_FAIL " << error.what() << '\n';
  return 1;
}
