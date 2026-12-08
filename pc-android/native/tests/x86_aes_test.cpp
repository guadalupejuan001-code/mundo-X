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

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <cpuid.h>
#include <immintrin.h>
#define AES_NATIVE_ORACLE 1
#else
#define AES_NATIVE_ORACLE 0
#endif

namespace {
using cosmic_pc::Cpu;
using cosmic_pc::FaultCode;
using cosmic_pc::StepResult;
using Bytes = std::array<std::uint8_t, 16>;
constexpr auto entry = 0xa000U;
constexpr auto source_address = 0xb100U;
constexpr auto flags = Cpu::CF | Cpu::PF | Cpu::AF | Cpu::SF | Cpu::OF | 2U;
constexpr auto mxcsr = 0x5fbcU;
constexpr auto aes_feature = 1U << 25;

enum Opcode : std::uint8_t { Imc = 0xdb, Enc, EncLast, Dec, DecLast, Keygen };
constexpr std::array<Opcode, 6> opcodes{Imc, Enc, EncLast, Dec, DecLast, Keygen};

constexpr Bytes make_bytes(std::uint64_t low, std::uint64_t high) {
  Bytes bytes{};
  for (unsigned i = 0; i < 8; ++i) {
    bytes[i] = std::uint8_t(low >> (8 * i));
    bytes[8 + i] = std::uint8_t(high >> (8 * i));
  }
  return bytes;
}

constexpr auto left = make_bytes(0x7766554433221100ULL, 0xffeeddccbbaa9988ULL);
constexpr auto right = make_bytes(0x319bf2ee78c6115aULL, 0xfd2c981d400afe33ULL);
// Fixed vectors obtained from legacy AES-NI on x86. These run on every host.
constexpr std::array<Bytes, 6> expected{
    make_bytes(0xc46a70689ffb0796ULL, 0x6b93a60abba91085ULL),
    make_bytes(0x4760951aa1206839ULL, 0x5ea673cfb436f89eULL),
    make_bytes(0xf2b31cf56e6aed39ULL, 0x171f1a56b5993ff7ULL),
    make_bytes(0x59a283ccb9c6f687ULL, 0x4d6d617ee33cf03bULL),
    make_bytes(0xcf0211687aa4d808ULL, 0x9bff613a3d9e13a4ULL),
    make_bytes(0x28c7147ac7148928ULL, 0xa45471b5547146a4ULL)
};

void check(bool ok, const char* reason) {
  if (!ok) throw std::runtime_error(reason);
}

StepResult instruction(Cpu& cpu, const std::vector<std::uint8_t>& code) {
  cpu.memory.write_block(entry, code.data(), code.size());
  cpu.eip = entry;
  cpu.halted = false;
  cpu.fault.reset();
  return cpu.step();
}

void execute(Cpu& cpu, const std::vector<std::uint8_t>& code) {
  if (instruction(cpu, code) != StepResult::Executed)
    throw std::runtime_error(cpu.fault ? cpu.fault->describe() : "AES did not retire");
  check(cpu.eip == entry + code.size() && cpu.eflags == flags && cpu.mxcsr == mxcsr,
        "AES must retire at the correct RIP and preserve FLAGS and MXCSR");
}

void expect_fault(Cpu& cpu, const std::vector<std::uint8_t>& code, FaultCode fault) {
  const auto before = cpu.xmm;
  const auto retired = cpu.instructions;
  check(instruction(cpu, code) == StepResult::Faulted && cpu.fault && cpu.fault->code == fault,
        "AES instruction raised the wrong fault");
  check(cpu.eip == entry && cpu.xmm == before && cpu.instructions == retired &&
        cpu.eflags == flags && cpu.mxcsr == mxcsr, "faulting AES instruction changed CPU state");
}

std::vector<std::uint8_t> encode(Opcode op, std::uint8_t modrm, bool upper = false,
                                 std::uint8_t immediate = 0xf3) {
  std::vector<std::uint8_t> code{0x66};
  if (upper) code.push_back(0x4d); // REX.W is ignored, REX.R and REX.B select the upper XMMs.
  const auto map = std::uint8_t(op == Keygen ? 0x3a : 0x38);
  code.insert(code.end(), {0x0f, map, op == Keygen ? std::uint8_t(0xdf) : std::uint8_t(op), modrm});
  if (op == Keygen) code.push_back(immediate);
  return code;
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
    check(cpu.step() != StepResult::Faulted, "could not boot the AES long-mode fixture");
  check(cpu.halted && cpu.is_long_mode(), "AES fixture failed to enter long mode");
  cpu.cr4 |= 0x200;
  cpu.eflags = flags;
  cpu.mxcsr = mxcsr;
  cpu.idtr = {};
}

void directed_vectors(Cpu& cpu) {
  cpu.regs[Cpu::EAX] = 1;
  execute(cpu, {0x0f, 0xa2});
  check(!(cpu.regs[Cpu::ECX] & aes_feature), "generic profile must leave AES unadvertised");
  expect_fault(cpu, encode(Enc, 0xca), FaultCode::InvalidInstruction);
  cpu.use_windows_x64_profile();
  cpu.regs[Cpu::EAX] = 1;
  execute(cpu, {0x0f, 0xa2});
  check((cpu.regs[Cpu::ECX] & aes_feature) && !(cpu.regs[Cpu::ECX] & (1U << 28)),
        "Windows CPU must announce legacy AES without AVX");

  cpu.memory.write_block(source_address, right.data(), right.size());
  for (unsigned i = 0; i < opcodes.size(); ++i) {
    cpu.xmm[9] = left;
    cpu.xmm[10] = right;
    execute(cpu, encode(opcodes[i], 0xca, true));
    check(cpu.xmm[9] == expected[i] && cpu.xmm[10] == right, "AES register known answer failed");
    cpu.xmm[1] = left;
    cpu.regs[Cpu::EDX] = source_address;
    execute(cpu, encode(opcodes[i], 0x0a));
    check(cpu.xmm[1] == expected[i], "AES memory operand known answer failed");
  }

  execute(cpu, {0x66, 0x0f, 0x3a, 0xdf, 0x0d, 0xf6, 0x10, 0, 0, 0xf3});
  check(cpu.xmm[1] == expected.back(), "AESKEYGENASSIST must include immediate in RIP-relative address");
  cpu.regs[Cpu::EDX] = source_address + 1;
  expect_fault(cpu, encode(Enc, 0x0a), FaultCode::ProtectionFault);
  cpu.regs[Cpu::EDX] = 0x200000;
  expect_fault(cpu, encode(Enc, 0x0a), FaultCode::PageFault);
  expect_fault(cpu, {0x0f, 0x38, 0xdc, 0xca}, FaultCode::InvalidInstruction);
  for (const auto prefix : {0xf0, 0xf2, 0xf3}) {
    auto code = encode(Enc, 0xca);
    code.insert(code.begin(), std::uint8_t(prefix));
    expect_fault(cpu, code, FaultCode::InvalidInstruction);
  }
  cpu.cr0 |= 8;
  expect_fault(cpu, encode(Enc, 0xca), FaultCode::DeviceNotAvailable);
  cpu.cr0 = (cpu.cr0 & ~8U) | 4U;
  expect_fault(cpu, encode(Enc, 0xca), FaultCode::InvalidInstruction);
  cpu.cr0 &= ~4U;
  cpu.cr4 &= ~0x200U;
  expect_fault(cpu, encode(Enc, 0xca), FaultCode::InvalidInstruction);
  cpu.cr4 |= 0x200;

  unsigned mmio_bytes = 0;
  cpu.mmio_claim_hook = [](std::uint64_t address) {
    return address >= source_address && address - source_address < right.size();
  };
  cpu.mmio_read_hook = [&](std::uint64_t address) -> std::optional<std::uint8_t> {
    ++mmio_bytes;
    return right[address - source_address];
  };
  cpu.regs[Cpu::EDX] = source_address;
  cpu.xmm[1] = left;
  execute(cpu, encode(Enc, 0x0a));
  check(cpu.xmm[1] == expected[1] && mmio_bytes == right.size(), "AES must read each MMIO byte once");
  cpu.mmio_claim_hook = {};
  cpu.mmio_read_hook = {};
}

#if AES_NATIVE_ORACLE
template <std::size_t Control>
__attribute__((target("aes"))) Bytes native_keygen(const Bytes& value) {
  __m128i input, output;
  std::memcpy(&input, value.data(), sizeof(input));
  output = _mm_aeskeygenassist_si128(input, Control);
  Bytes bytes;
  std::memcpy(bytes.data(), &output, sizeof(output));
  return bytes;
}

template <std::size_t... Controls>
auto keygen_oracles(std::index_sequence<Controls...>) {
  return std::array{&native_keygen<Controls>...};
}

__attribute__((target("aes"))) Bytes native_round(Opcode opcode, const Bytes& lhs, const Bytes& rhs) {
  __m128i a, b, result;
  std::memcpy(&a, lhs.data(), sizeof(a));
  std::memcpy(&b, rhs.data(), sizeof(b));
  switch (opcode) {
    case Imc: result = _mm_aesimc_si128(b); break;
    case Enc: result = _mm_aesenc_si128(a, b); break;
    case EncLast: result = _mm_aesenclast_si128(a, b); break;
    case Dec: result = _mm_aesdec_si128(a, b); break;
    case DecLast: result = _mm_aesdeclast_si128(a, b); break;
    default: throw std::logic_error("key generation needs an immediate oracle");
  }
  Bytes bytes;
  std::memcpy(bytes.data(), &result, sizeof(result));
  return bytes;
}

unsigned native_vectors(Cpu& cpu) {
  unsigned eax, ebx, ecx, edx;
  if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx) || !(ecx & aes_feature)) return 0;
  const auto keygen = keygen_oracles(std::make_index_sequence<256>{});
  std::mt19937 random(0x414553);
  const auto vector = [&] {
    Bytes data;
    for (auto& byte : data) byte = std::uint8_t(random());
    return data;
  };
  unsigned count = 0;
  for (unsigned i = 0; i < 1024; ++i) {
    const auto a = vector(), b = vector();
    for (const auto opcode : opcodes) {
      const bool alias = (i & 1U) != 0;
      const auto& source = alias ? a : b;
      const auto control = std::uint8_t(i / 2);
      const auto want = opcode == Keygen ? keygen[control](source) : native_round(opcode, a, source);
      cpu.xmm[1] = a;
      cpu.xmm[2] = b;
      execute(cpu, encode(opcode, alias ? 0xc9 : 0xca, false, control));
      check(cpu.xmm[1] == want && cpu.xmm[2] == b, "native AES comparison failed");
      ++count;
    }
  }
  return count;
}
#endif
} // namespace

int main() {
  try {
    Cpu cpu(4U << 20);
    boot_long_mode(cpu);
    directed_vectors(cpu);
    unsigned comparisons = 0;
#if AES_NATIVE_ORACLE
    comparisons = native_vectors(cpu);
#endif
    Cpu real_mode;
    real_mode.use_windows_x64_profile();
    real_mode.cr4 |= 0x200;
    real_mode.eflags = flags;
    real_mode.mxcsr = mxcsr;
    real_mode.xmm[1] = left;
    real_mode.xmm[2] = right;
    execute(real_mode, encode(Enc, 0xca));
    check(real_mode.xmm[1] == expected[1], "legacy AES must execute in real-address mode");
    std::cout << "X86_AES_NI_PASS opcodes=6 native_vectors=" << comparisons << '\n';
    return 0;
  } catch (const std::exception& failure) {
    std::cerr << "X86_AES_NI_FAIL " << failure.what() << '\n';
    return 1;
  }
}
