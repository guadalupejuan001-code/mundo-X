#include "../long_mode_guest.hpp"
#include "../x86_cpu.hpp"

#include <array>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <cpuid.h>
#define COSMIC_NATIVE_SSE42 1
#else
#define COSMIC_NATIVE_SSE42 0
#endif

namespace {
using cosmic_pc::Cpu;
using cosmic_pc::FaultCode;
using cosmic_pc::StepResult;
using Vector = std::array<std::uint8_t, 16>;
using Bytes = std::vector<std::uint8_t>;
constexpr std::uint64_t code_address = 0xa000, source_address = 0xc203;
constexpr std::uint64_t initial_index = 0x123456789abcdef0ULL;
constexpr std::uint32_t arithmetic = Cpu::CF | Cpu::PF | Cpu::AF | Cpu::ZF | Cpu::SF | Cpu::OF;
constexpr auto initial_flags = 2U | Cpu::DF | arithmetic;
constexpr auto mxcsr = 0x3fa4U;
unsigned checks = 0, native_checks = 0;

void check(bool ok, const char* message) {
  ++checks;
  if (!ok) throw std::runtime_error(message);
}

void set_long_mode(Cpu& cpu) {
  cpu.reset();
  cpu.use_windows_x64_profile();
  const auto disk = cosmic_pc::long_mode_boot_disk();
  cpu.memory.write_block(0x7c00, disk.data(), disk.size());
  cpu.interrupt_hook = [](Cpu& guest, std::uint8_t vector) {
    if (vector != 0x15 || guest.reg16(Cpu::EAX) != 0x2401)
      guest.fail("Unexpected BIOS interrupt in SSE4.2 fixture");
    guest.a20_enabled = true;
    guest.set_reg8(4, 0);
    guest.set_flag(Cpu::CF, false);
    return true;
  };
  for (unsigned i = 0; i < 10000; ++i) {
    if (std::string_view(cpu.mode_name()) == "long64") {
      cpu.cr4 |= 0x200;
      return;
    }
    if (cpu.step() == StepResult::Faulted) throw std::runtime_error(cpu.fault->describe());
  }
  throw std::runtime_error("SSE4.2 fixture did not enter long mode");
}

StepResult execute(Cpu& cpu, const Bytes& code) {
  cpu.eip = code_address;
  cpu.halted = false;
  cpu.fault.reset();
  cpu.memory.write_block(code_address, code.data(), code.size());
  return cpu.step();
}

void retire(Cpu& cpu, const Bytes& code) {
  const auto before = cpu.instructions;
  if (execute(cpu, code) == StepResult::Faulted)
    throw std::runtime_error(cpu.fault->describe());
  check(cpu.eip == code_address + code.size() && cpu.instructions == before + 1,
        "SSE4.2 instruction did not retire exactly once");
}

struct Inputs {
  Vector left, right;
  std::uint64_t left_length, right_length;
};
struct Result {
  Vector vector;
  std::uint64_t index;
  std::uint32_t flags;
};

Bytes string_code(unsigned opcode, unsigned control, bool wide, bool memory) {
  Bytes bytes{0x66};
  if (wide) bytes.push_back(0x48);
  bytes.insert(bytes.end(), {0x0f, 0x3a, std::uint8_t(opcode)});
  if (memory) {
    const auto displacement = source_address - (code_address + bytes.size() + 6);
    bytes.push_back(0x05); // RIP-relative, deliberately unaligned.
    for (unsigned i = 0; i < 4; ++i) bytes.push_back(std::uint8_t(displacement >> (8 * i)));
  } else {
    bytes.push_back(0xc1);
  }
  bytes.push_back(std::uint8_t(control));
  return bytes;
}

Result guest_strings(Cpu& cpu, const Inputs& data, unsigned opcode, unsigned control, bool wide, bool memory) {
  cpu.xmm[0] = data.left;
  cpu.xmm[1] = data.right;
  cpu.regs[Cpu::EAX] = data.left_length;
  cpu.regs[Cpu::EDX] = data.right_length;
  cpu.regs[Cpu::ECX] = initial_index;
  cpu.eflags = initial_flags;
  cpu.mxcsr = mxcsr;
  if (memory) cpu.memory.write_block(source_address, data.right.data(), data.right.size());
  retire(cpu, string_code(opcode, control, wide, memory));
  check(cpu.regs[Cpu::EAX] == data.left_length && cpu.regs[Cpu::EDX] == data.right_length &&
        cpu.xmm[1] == data.right && cpu.mxcsr == mxcsr && (cpu.eflags & ~arithmetic) == (2U | Cpu::DF),
        "PCMPxSTRx changed a source register, MXCSR, or an unrelated flag");
  return {cpu.xmm[0], cpu.regs[Cpu::ECX], cpu.eflags & arithmetic};
}

void same(const Result& actual, const Result& expected, const char* why) {
  check(actual.vector == expected.vector && actual.index == expected.index &&
        actual.flags == expected.flags, why);
}

void portable_string_cases(Cpu& cpu) {
  const Inputs terminated{{'a', 'b', 0, 'x'}, {'z', 'a', 'b', 'a', 0, 'x'}, 2, 4};
  const Vector mask_0e{0x0e};
  const Vector mask_02{0x02};
  const Vector lanes_0e{0, 0xff, 0xff, 0xff};
  const auto short_strings = Cpu::CF | Cpu::ZF | Cpu::SF;
  for (bool memory : {false, true}) {
    same(guest_strings(cpu, terminated, 0x62, 0, false, memory),
         {mask_0e, initial_index, short_strings}, "PCMPISTRM equal any bit mask");
    same(guest_strings(cpu, terminated, 0x60, 0x40, false, memory),
         {lanes_0e, initial_index, short_strings}, "PCMPESTRM equal any lane mask");
    same(guest_strings(cpu, terminated, 0x63, 0x0c, false, memory),
         {terminated.left, 1, short_strings}, "PCMPISTRI first matching substring");
    same(guest_strings(cpu, terminated, 0x61, 0x40, false, memory),
         {terminated.left, 3, short_strings}, "PCMPESTRI last match");
    same(guest_strings(cpu, terminated, 0x62, 0x0c, false, memory),
         {mask_02, initial_index, short_strings}, "PCMPISTRM ordered substring mask");
  }
  const Inputs wide{{'A'}, {'B'}, 0x100000000ULL, 1};
  same(guest_strings(cpu, wide, 0x61, 0x0c, false, false),
       {wide.left, 0, Cpu::CF | Cpu::ZF | Cpu::SF | Cpu::OF}, "EAX explicit length");
  same(guest_strings(cpu, wide, 0x61, 0x0c, true, false),
       {wide.left, 16, Cpu::ZF}, "REX.W RAX explicit length");
  const Inputs words{{0x00, 0xff, 0x01, 0x00}, {0x80, 0xff, 0xff, 0x00, 0x01, 0x00}, 2, 3};
  same(guest_strings(cpu, words, 0x60, 0x07, false, true),
       {Vector{0x05}, initial_index, short_strings | Cpu::OF}, "signed word inclusive range");
}

#if COSMIC_NATIVE_SSE42
bool host_has_sse42() {
  unsigned a, b, c, d;
  return __get_cpuid(1, &a, &b, &c, &d) && (c & (1U << 20));
}

template <unsigned Control>
Result native_strings(const Inputs& data, unsigned opcode, bool wide) {
  Result result{};
  std::uint64_t flags, index = initial_index;
  // Capture the flags and both potential outputs in the same asm block.
#define STRING_ORACLE(OPCODE, REX) \
  asm volatile("movdqu %[lhs], %%xmm0; movdqu %[rhs], %%xmm1\n\t" \
               ".byte 0x66," REX "0x0f,0x3a," OPCODE ",0xc1,%c[control]\n\t" \
               "movdqu %%xmm0, %[vector]\n\t" \
               "leaq -128(%%rsp), %%rsp; pushfq; popq %[flags]; leaq 128(%%rsp), %%rsp" \
      : [vector] "=m"(result.vector), [index] "+&c"(index), [flags] "=&r"(flags) \
      : [lhs] "m"(data.left), [rhs] "m"(data.right), [control] "i"(Control), \
        "a"(data.left_length), "d"(data.right_length) : "xmm0", "xmm1", "cc", "memory")
  switch (opcode) {
    case 0x60:
      if (wide) STRING_ORACLE("0x60", "0x48,");
      else STRING_ORACLE("0x60", "");
      break;
    case 0x61:
      if (wide) STRING_ORACLE("0x61", "0x48,");
      else STRING_ORACLE("0x61", "");
      break;
    case 0x62: STRING_ORACLE("0x62", ""); break;
    default: STRING_ORACLE("0x63", ""); break;
  }
#undef STRING_ORACLE
  result.index = index;
  result.flags = std::uint32_t(flags) & arithmetic;
  return result;
}

template <std::size_t... Controls>
auto string_oracles(std::index_sequence<Controls...>) {
  using Oracle = Result (*)(const Inputs&, unsigned, bool);
  return std::array<Oracle, sizeof...(Controls)>{native_strings<unsigned(Controls)>...};
}

void native_string_cases(Cpu& cpu) {
  if (!host_has_sse42()) return;
  const auto oracles = string_oracles(std::make_index_sequence<256>{});
  const std::array<std::uint64_t, 11> lengths{
      0, 1, 4, 7, 12, 16, 0x80000000ULL, 0xffffffffULL, 0x100000000ULL, 0x8000000000000000ULL, UINT64_MAX};
  std::uint32_t random = 0xa4c21137U;
  for (unsigned i = 0; i < 2 * lengths.size(); ++i) {
    Inputs data{};
    data.left_length = lengths[i % lengths.size()];
    data.right_length = lengths[(5 * i + 3) % lengths.size()];
    for (auto* vector : {&data.left, &data.right}) {
      for (auto& byte : *vector) {
        random = random * 1664525U + 1013904223U;
        byte = i % 2 ? std::uint8_t((random >> 16) % 4) : std::uint8_t(random >> 21);
      }
    }
    for (unsigned control = 0; control < oracles.size(); ++control) {
      for (unsigned opcode = 0x60; opcode <= 0x63; ++opcode) {
        for (unsigned wide = 0; wide < 1 + unsigned(opcode < 0x62); ++wide) {
          const auto expected = oracles[control](data, opcode, wide != 0);
          for (bool memory : {false, true}) {
            const auto actual = guest_strings(cpu, data, opcode, control, wide != 0, memory);
            if (actual.vector != expected.vector || actual.index != expected.index || actual.flags != expected.flags) {
              std::cerr << "operand set " << i << " opcode " << opcode << " control " << control
                        << " wide " << wide << " memory " << memory << '\n';
              same(actual, expected, "PCMPxSTRx disagrees with native execution");
            }
            ++native_checks;
          }
        }
      }
    }
  }
}
#endif

std::uint32_t crc_reference(std::uint32_t state, std::uint64_t data, unsigned bytes) {
  state ^= std::uint32_t(data & 0xffU);
  for (unsigned bit = 0; bit < 8 * bytes; ++bit) {
    state = (state >> 1) ^ ((state & 1U) ? 0x82f63b78U : 0);
    if (bit % 8 == 7 && bit + 1 < 8 * bytes) {
      data >>= 8;
      state ^= std::uint32_t(data & 0xffU);
    }
  }
  return state;
}

void comparison_and_crc_cases(Cpu& cpu) {
  const Vector left{0,0,0,0,0,0,0,0x80, 0xff,0xff,0xff,0xff,0xff,0xff,0xff,0x7f};
  const Vector right{1,0,0,0,0,0,0,0x80, 0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff};
  const Vector greater{0,0,0,0,0,0,0,0, 0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff};
  for (const auto& code : {Bytes{0x66,0x45,0x0f,0x38,0x37,0xe5}, Bytes{0x66,0x45,0x0f,0x38,0x37,0x23}}) {
    cpu.xmm[12] = left;
    cpu.xmm[13] = right;
    cpu.regs[Cpu::R11] = 0xc200;
    cpu.memory.write_block(0xc200, right.data(), right.size());
    cpu.eflags = initial_flags;
    cpu.mxcsr = mxcsr;
    retire(cpu, code);
    check(cpu.xmm[12] == greater && cpu.xmm[13] == right &&
          cpu.eflags == initial_flags && cpu.mxcsr == mxcsr, "PCMPGTQ signed comparison and flags");
  }
#if COSMIC_NATIVE_SSE42
  if (host_has_sse42()) {
    Vector native{};
    asm volatile("movdqu %1, %%xmm0; movdqu %2, %%xmm1; pcmpgtq %%xmm1, %%xmm0; movdqu %%xmm0, %0"
        : "=m"(native) : "m"(left), "m"(right) : "xmm0", "xmm1");
    check(native == greater, "PCMPGTQ result differs from native execution");
    ++native_checks;
  }
#endif
  constexpr std::uint64_t source = 0x123456789abcdeefULL;
  constexpr std::uint32_t seed = 0x01234567;
  const std::array<std::pair<unsigned, Bytes>, 5> forms{{
      {1, {0xf2,0x0f,0x38,0xf0,0xc1}},
      {2, {0x66,0xf2,0x0f,0x38,0xf1,0xc1}},
      {4, {0xf2,0x0f,0x38,0xf1,0xc1}},
      {8, {0xf2,0x48,0x0f,0x38,0xf1,0xc1}},
      {1, {0xf2,0x48,0x0f,0x38,0xf0,0xc1}},
  }};
  for (const auto& form : forms) {
    cpu.regs[Cpu::EAX] = 0xabcdef0000000000ULL | seed;
    cpu.regs[Cpu::ECX] = source;
    cpu.eflags = initial_flags;
    retire(cpu, form.second);
    check(cpu.regs[Cpu::EAX] == crc_reference(seed, source, form.first) &&
          cpu.regs[Cpu::ECX] == source && cpu.eflags == initial_flags, "CRC32 width, result or flags");
#if COSMIC_NATIVE_SSE42
    if (host_has_sse42()) {
      std::uint64_t native = seed;
      switch (form.first) {
        case 1: asm volatile("crc32b %1, %0" : "+r"(native) : "q"(std::uint8_t(source))); break;
        case 2: asm volatile("crc32w %w1, %k0" : "+r"(native) : "r"(source)); break;
        case 4: asm volatile("crc32l %k1, %k0" : "+r"(native) : "r"(source)); break;
        default: asm volatile("crc32q %1, %0" : "+r"(native) : "r"(source)); break;
      }
      check(cpu.regs[Cpu::EAX] == native, "CRC32 disagrees with native execution");
      ++native_checks;
    }
#endif
  }
}

void profile_and_fault_cases(Cpu& cpu) {
  const Bytes compare{0x66,0x0f,0x3a,0x63,0xc1,0};
  const auto fault = [&](const Bytes& code, FaultCode reason) {
    const auto vector = cpu.xmm;
    const auto regs = cpu.regs;
    const auto flags = cpu.eflags;
    const auto before = cpu.instructions;
    check(execute(cpu, code) == StepResult::Faulted && cpu.fault && cpu.fault->code == reason &&
          cpu.eip == code_address && cpu.instructions == before && cpu.xmm == vector &&
          cpu.regs == regs && cpu.eflags == flags, "wrong SSE4.2 fault or state change on fault");
  };
  for (bool enabled : {false, true}) {
    cpu.use_windows_x64_profile(enabled);
    cpu.regs[Cpu::EAX] = 1;
    retire(cpu, {0x0f,0xa2});
    check(bool(cpu.regs[Cpu::ECX] & (1U << 20)) == enabled, "incorrect CPUID SSE4.2 bit");
    if (!enabled) fault(compare, FaultCode::InvalidInstruction);
  }
  fault({0x0f,0x3a,0x63,0xc1,0}, FaultCode::InvalidInstruction);
  fault({0xf0,0x66,0x0f,0x3a,0x63,0xc1,0}, FaultCode::InvalidInstruction);
  cpu.cr4 &= ~0x200U;
  fault(compare, FaultCode::InvalidInstruction);
  cpu.cr4 |= 0x200U;
  cpu.cr0 |= 4;
  fault(compare, FaultCode::InvalidInstruction);
  cpu.cr0 &= ~4U;
  cpu.cr0 |= 8;
  fault(compare, FaultCode::DeviceNotAvailable);
  cpu.cr0 &= ~8U;
  cpu.regs[Cpu::EAX] = source_address;
  fault({0x66,0x0f,0x38,0x37,0x00}, FaultCode::ProtectionFault);
  cpu.regs[Cpu::EAX] = 0x1ffff9; // The last bytes of the 16-byte load are unmapped.
  fault({0x66,0x0f,0x3a,0x62,0x00,0}, FaultCode::PageFault);
}
}

int main() {
  try {
    Cpu cpu{4U << 20};
    set_long_mode(cpu);
    portable_string_cases(cpu);
#if COSMIC_NATIVE_SSE42
    native_string_cases(cpu);
#endif
    comparison_and_crc_cases(cpu);
    profile_and_fault_cases(cpu);
    std::cout << "X86_SSE42_PASS checks=" << checks << " native_oracles=" << native_checks << '\n';
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "X86_SSE42_FAIL: " << error.what() << '\n';
    return 1;
  }
}
