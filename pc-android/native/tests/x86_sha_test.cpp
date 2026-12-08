#include "../long_mode_guest.hpp"
#include "../x86_cpu.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <random>
#include <stdexcept>
#include <vector>

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <cpuid.h>
#include <immintrin.h>
#define SHA_NATIVE_ORACLE 1
#else
#define SHA_NATIVE_ORACLE 0
#endif

namespace {
using cosmic_pc::Cpu;
using cosmic_pc::FaultCode;
using cosmic_pc::StepResult;
using Lanes = std::array<std::uint32_t, 4>;
using Vector = std::array<std::uint8_t, 16>;
constexpr auto entry = 0xa000U;
constexpr auto flags = Cpu::CF | Cpu::PF | Cpu::AF | Cpu::SF | Cpu::OF | 2U;
constexpr std::uint32_t mxcsr = 0x5fbc;
constexpr Lanes left{0xf0e1d2c3, 0x11223344, 0x55aa7711, 0xdeadbeef};
constexpr Lanes right{0x01020304, 0xffffffff, 0x77889900, 0x10203040};
constexpr Lanes rounds{0x31415926, 0x27182818, 0xabcdef01, 0x12345678};

struct Operation {
  std::uint8_t map, opcode, function;
};

constexpr std::array<Operation, 10> operations{{
    {0x38, 0xc8, 0}, {0x38, 0xc9, 0}, {0x38, 0xca, 0}, {0x38, 0xcb, 0},
    {0x38, 0xcc, 0}, {0x38, 0xcd, 0}, {0x3a, 0xcc, 0}, {0x3a, 0xcc, 1},
    {0x3a, 0xcc, 2}, {0x3a, 0xcc, 3}}};
// Fixed results from an x86 CPU with SHA instructions. Use these also on
// hosts without native SHA acceleration.
constexpr std::array<Lanes, 10> expected{{
    {0x01020304, 0xffffffff, 0x77889900, 0x07cb9ffb},
    {0x87694bc3, 0x01020304, 0xa54ba5d2, 0xcf8f8dab},
    {0x45573a39, 0x20406080, 0x54ab11dd, 0x524a4fdf},
    {0x78cfa5fd, 0xbe569c27, 0x8097747d, 0x8e413d1e},
    {0xf7b8d909, 0xc6fc82aa, 0x017d921c, 0x67910315},
    {0x509fa9d6, 0x2f4e355c, 0x77703cc7, 0xbabc00b2},
    {0xbc6f8ee5, 0x93f7bd7f, 0x5d6e1c77, 0x1b223831},
    {0x8246e41c, 0x2566dd85, 0xdf454383, 0x8e65fa97},
    {0x31a58f96, 0xc7de2cde, 0x66fe9f5a, 0xfd05f8ab},
    {0xd92919a9, 0x188fc4bd, 0xe9cce87d, 0xa729d741}}};

void require(bool value, const char* reason) {
  if (!value) throw std::runtime_error(reason);
}

Vector bytes(const Lanes& source) {
  Vector result{};
  for (unsigned lane = 0; lane < 4; ++lane) {
    for (unsigned byte = 0; byte < 4; ++byte)
      result[4 * lane + byte] = std::uint8_t(source[lane] >> (8 * byte));
  }
  return result;
}

StepResult instruction(Cpu& cpu, const std::vector<std::uint8_t>& program) {
  cpu.memory.write_block(entry, program.data(), program.size());
  cpu.eip = entry;
  cpu.halted = false;
  cpu.fault.reset();
  return cpu.step();
}

void execute(Cpu& cpu, const std::vector<std::uint8_t>& program) {
  if (instruction(cpu, program) != StepResult::Executed)
    throw std::runtime_error(cpu.fault ? cpu.fault->describe() : "SHA did not retire");
  require(cpu.eip == entry + program.size(), "SHA retired at an incorrect RIP");
  require(cpu.eflags == flags && cpu.mxcsr == mxcsr, "SHA changed flags or MXCSR");
}

void fault(Cpu& cpu, const std::vector<std::uint8_t>& program, FaultCode code) {
  const auto before = cpu.xmm;
  require(instruction(cpu, program) == StepResult::Faulted && cpu.fault && cpu.fault->code == code,
          "SHA raised the wrong fault");
  require(cpu.eip == entry && cpu.xmm == before && cpu.eflags == flags && cpu.mxcsr == mxcsr,
          "Faulting SHA instruction changed guest state");
}

std::vector<std::uint8_t> encode(Operation op, std::uint8_t operands, bool extended_regs = false) {
  std::vector<std::uint8_t> result;
  if (extended_regs) result.push_back(0x45); // REX.R and REX.B name XMM9 and XMM10.
  result.insert(result.end(), {0x0f, op.map, op.opcode, operands});
  if (op.map == 0x3a) result.push_back(std::uint8_t(op.function | 0xf0));
  return result;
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
    require(cpu.step() != StepResult::Faulted, "Failed to boot the SHA long-mode fixture");
  require(cpu.halted && cpu.is_long_mode(), "SHA fixture did not enter long mode");
  cpu.cr4 |= 0x200;
  cpu.eflags = flags;
  cpu.mxcsr = mxcsr;
}

void test_directed_vectors(Cpu& cpu) {
  for (unsigned i = 0; i < operations.size(); ++i) {
    cpu.xmm[0] = bytes(rounds);
    cpu.xmm[9] = bytes(left);
    cpu.xmm[10] = bytes(right);
    execute(cpu, encode(operations[i], 0xca, true));
    require(cpu.xmm[9] == bytes(expected[i]) && cpu.xmm[0] == bytes(rounds) &&
                cpu.xmm[10] == bytes(right), "SHA-NI known-answer mismatch");
  }

  const auto source = bytes(right);
  cpu.memory.write_block(0xb100, source.data(), source.size());
  cpu.regs[Cpu::EDX] = 0xb100;
  cpu.xmm[0] = bytes(rounds);
  cpu.xmm[1] = bytes(left);
  execute(cpu, {0x0f, 0x38, 0xcb, 0x0a}); // SHA256RNDS2 xmm1, [rdx].
  require(cpu.xmm[1] == bytes(expected[3]), "SHA m128 source mismatch");

  cpu.xmm[1] = bytes(left);
  // SHA1RNDS4 xmm1, [rip+0x10f7], 0xfe. The effective RIP includes the immediate.
  execute(cpu, {0x0f, 0x3a, 0xcc, 0x0d, 0xf7, 0x10, 0x00, 0x00, 0xfe});
  require(cpu.xmm[1] == bytes(expected[8]), "SHA1RNDS4 RIP-relative addressing or immediate mismatch");

  cpu.regs[Cpu::EDX] = 0xb101;
  fault(cpu, {0x0f, 0x38, 0xcb, 0x0a}, FaultCode::ProtectionFault);
  cpu.idtr = {};
  cpu.regs[Cpu::EDX] = 0x200000;
  fault(cpu, {0x0f, 0x38, 0xcb, 0x0a}, FaultCode::PageFault);
  for (const auto prefix : {0x66, 0xf2, 0xf3, 0xf0})
    fault(cpu, {std::uint8_t(prefix), 0x0f, 0x38, 0xcb, 0xca}, FaultCode::InvalidInstruction);
  cpu.cr0 |= 8;
  fault(cpu, {0x0f, 0x38, 0xcb, 0xca}, FaultCode::DeviceNotAvailable);
  cpu.cr0 &= ~8U;
  cpu.cr4 &= ~0x200U;
  fault(cpu, {0x0f, 0x38, 0xcb, 0xca}, FaultCode::InvalidInstruction);
  cpu.cr4 |= 0x200;
}

#if SHA_NATIVE_ORACLE
bool have_native_sha() {
  if (__get_cpuid_max(0, nullptr) < 7) return false;
  unsigned eax, ebx, ecx, edx;
  __cpuid_count(7, 0, eax, ebx, ecx, edx);
  return (ebx >> 29) & 1U;
}

__attribute__((target("sha"))) Vector native(Operation op, const Vector& left_input,
                                              const Vector& right_input, const Vector& round_input) {
  __m128i lhs, rhs, implicit, result;
  std::memcpy(&lhs, left_input.data(), sizeof(lhs));
  std::memcpy(&rhs, right_input.data(), sizeof(rhs));
  std::memcpy(&implicit, round_input.data(), sizeof(implicit));
  if (op.map == 0x3a) {
    switch (op.function) {
      case 0: result = _mm_sha1rnds4_epu32(lhs, rhs, 0); break;
      case 1: result = _mm_sha1rnds4_epu32(lhs, rhs, 1); break;
      case 2: result = _mm_sha1rnds4_epu32(lhs, rhs, 2); break;
      default: result = _mm_sha1rnds4_epu32(lhs, rhs, 3); break;
    }
  } else {
    switch (op.opcode) {
      case 0xc8: result = _mm_sha1nexte_epu32(lhs, rhs); break;
      case 0xc9: result = _mm_sha1msg1_epu32(lhs, rhs); break;
      case 0xca: result = _mm_sha1msg2_epu32(lhs, rhs); break;
      case 0xcb: result = _mm_sha256rnds2_epu32(lhs, rhs, implicit); break;
      case 0xcc: result = _mm_sha256msg1_epu32(lhs, rhs); break;
      default: result = _mm_sha256msg2_epu32(lhs, rhs); break;
    }
  }
  Vector output;
  std::memcpy(output.data(), &result, sizeof(result));
  return output;
}

unsigned test_native(Cpu& cpu) {
  if (!have_native_sha()) return 0;
  std::mt19937 random(0x534841);
  const auto vector = [&] {
    Vector data;
    for (auto& byte : data) byte = std::uint8_t(random());
    return data;
  };
  unsigned count = 0;
  for (auto op : operations) {
    for (unsigned iteration = 0; iteration < 128; ++iteration) {
      const auto a = vector(), b = vector(), c = vector();
      for (unsigned alias = 0; alias < 4; ++alias) {
        const unsigned dst = alias == 2 ? 0 : 1;
        const unsigned src = alias == 1 ? dst : alias == 3 ? 0 : 2;
        cpu.xmm[0] = c;
        cpu.xmm[1] = a;
        cpu.xmm[2] = b;
        const auto answer = native(op, cpu.xmm[dst], cpu.xmm[src], cpu.xmm[0]);
        execute(cpu, encode(op, std::uint8_t(0xc0 | (dst << 3) | src)));
        require(cpu.xmm[dst] == answer, "SHA-NI differs from native CPU");
        ++count;
      }
    }
  }
  return count;
}
#endif
}

int main() try {
  Cpu cpu(2U << 20);
  boot_long_mode(cpu);
  test_directed_vectors(cpu);
  unsigned native_checks = 0;
#if SHA_NATIVE_ORACLE
  native_checks = test_native(cpu);
#endif
  std::cout << "SHA-NI PASS opcodes=7 vector_cases=10 native_cases=" << native_checks << '\n';
  return 0;
} catch (const std::exception& error) {
  std::cerr << "SHA-NI FAIL " << error.what() << '\n';
  return 1;
}
