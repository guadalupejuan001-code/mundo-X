#include "../long_mode_guest.hpp"
#include "../x86_cpu.hpp"

#include <array>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
using cosmic_pc::Cpu;
using cosmic_pc::FaultCode;
using cosmic_pc::StepResult;
using Bytes = std::vector<std::uint8_t>;
using Vector = std::array<std::uint8_t, 16>;

constexpr auto ip = 0xa000U;
constexpr auto flags = 2U | Cpu::CF | Cpu::AF | Cpu::ZF | Cpu::OF;
constexpr auto mxcsr = 0x3f80U;

unsigned checks = 0;
unsigned native_checks = 0;

void check(bool valid, const char* message) {
  ++checks;
  if (!valid) throw std::runtime_error(message);
}

Vector hex(std::string_view value) {
  Vector result{};
  constexpr std::string_view digits("0123456789abcdef");
  check(value.size() == result.size() * 2, "bad fixture width");
  for (unsigned i = 0; i < result.size(); ++i) {
    const auto high = digits.find(value[i * 2]), low = digits.find(value[i * 2 + 1]);
    check(high < 16 && low < 16, "bad hex digit");
    result[i] = static_cast<std::uint8_t>(16 * high + low);
  }
  return result;
}

template <typename Lane, unsigned Length>
Vector pack(const std::array<Lane, Length>& lanes) {
  static_assert(sizeof(lanes) == sizeof(Vector));
  Vector result{};
  for (unsigned i = 0; i < Length; ++i) {
    std::uint64_t lane = 0;
    if constexpr (sizeof(Lane) == 4) {
      std::uint32_t bits;
      std::memcpy(&bits, &lanes[i], sizeof(bits));
      lane = bits;
    } else std::memcpy(&lane, &lanes[i], sizeof(lane));
    for (unsigned byte = 0; byte < sizeof(Lane); ++byte)
      result[i * sizeof(Lane) + byte] = std::uint8_t(lane >> (8 * byte));
  }
  return result;
}

class Guest {
 public:
  Cpu cpu{2U << 20};

  void setup(const Vector& left = {}, const Vector& right = {}) {
    cpu.reset(0, ip);
    cpu.a20_enabled = true;
    cpu.cr4 = 0x600;
    cpu.eflags = flags;
    cpu.mxcsr = mxcsr;
    cpu.xmm[0] = left;
    cpu.xmm[1] = right;
    std::copy_n(left.begin(), 8, cpu.x87[0].begin());
    std::copy_n(right.begin(), 8, cpu.x87[1].begin());
  }

  void load(const Bytes& code) {
    cpu.eip = ip;
    cpu.halted = false;
    cpu.memory.write_block(ip, code.data(), code.size());
  }

  void execute(const Bytes& code) {
    load(code);
    const auto before = cpu.instructions;
    check(cpu.step() == StepResult::Executed && cpu.eip == ip + code.size() &&
            cpu.instructions == before + 1 && cpu.eflags == flags,
          "instruction did not retire exactly once or changed integer flags");
  }

  void fault(const Bytes& code, FaultCode reason) {
    load(code);
    const auto before = cpu.xmm[0];
    check(cpu.step() == StepResult::Faulted && cpu.fault->code == reason &&
          cpu.eip == ip && cpu.xmm[0] == before,
          "incorrect fault, or changed RIP or destination on fault");
  }
};

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#define SIMD_SSSE3_NATIVE 1
using NativeBinary = Vector (*)(const Vector&, const Vector&, bool);

template <unsigned Opcode>
Vector native_integer(const Vector& left, const Vector& right, bool xmm) {
  Vector out{};
  if (xmm) {
    if constexpr (Opcode == 0x0f) {
      asm volatile("movdqu %1, %%xmm0; movdqu %2, %%xmm1; palignr $5, %%xmm1, %%xmm0; movdqu %%xmm0, %0"
          : "=m"(out) : "m"(left), "m"(right) : "xmm0", "xmm1");
    } else {
      asm volatile("movdqu %1, %%xmm0; movdqu %2, %%xmm1; .byte 0x66,0x0f,0x38,%c3,0xc1; movdqu %%xmm0, %0"
          : "=m"(out) : "m"(left), "m"(right), "i"(Opcode) : "xmm0", "xmm1");
    }
  } else {
    if constexpr (Opcode == 0x0f) {
      asm volatile("movq %1, %%mm0; movq %2, %%mm1; palignr $5, %%mm1, %%mm0; movq %%mm0, %0; emms"
          : "+m"(out) : "m"(left), "m"(right) : "mm0", "mm1");
    } else {
      asm volatile("movq %1, %%mm0; movq %2, %%mm1; .byte 0x0f,0x38,%c3,0xc1; movq %%mm0, %0; emms"
          : "+m"(out) : "m"(left), "m"(right), "i"(Opcode) : "mm0", "mm1");
    }
  }
  return out;
}

template <unsigned Prefix, unsigned Opcode>
Vector native_sse3(const Vector& left, const Vector& right) {
  Vector out{};
  asm volatile("movdqu %1, %%xmm0; movdqu %2, %%xmm1; .byte %c3,0x0f,%c4,0xc1; movdqu %%xmm0, %0"
      : "=m"(out) : "m"(left), "m"(right), "i"(Prefix), "i"(Opcode) : "xmm0", "xmm1");
  return out;
}
#define SSSE3_CASE(OP, XMM, MMX) {OP, XMM, MMX, &native_integer<OP>}
#else
#define SIMD_SSSE3_NATIVE 0
#define SSSE3_CASE(OP, XMM, MMX) {OP, XMM, MMX}
#endif

void integer_cases(Guest& guest) {
  struct Case {
    std::uint8_t opcode;
    const char* xmm;
    const char* mmx;
#if SIMD_SSSE3_NATIVE
    NativeBinary oracle;
#endif
  };
  const Case cases[]{
      SSSE3_CASE(0x00, "000000a880000000000000800000a800", "00000000800000000000000000000000"),
      SSSE3_CASE(0x01, "0000ffff7f807d29ffff03007a010ffc", "0000ffffffff03000000000000000000"),
      SSSE3_CASE(0x02, "7f7f81807e007fa901800180d0febafe", "7f7f8180018001800000000000000000"),
      SSSE3_CASE(0x03, "0080ffffff7f0080ffff03007a010ffc", "0080ffffffff03000000000000000000"),
      SSSE3_CASE(0x04, "00c0803f7f000001b1cf00d580ffea0c", "00c0803f7f0000010000000000000000"),
      SSSE3_CASE(0x05, "0000fffe7f7f81d70100ffff26fef101", "0000fffe0100ffff0000000000000000"),
      SSSE3_CASE(0x06, "81807f7f80ff8157ff7ffd7fd0009b04", "81807f7fff7ffd7f0000000000000000"),
      SSSE3_CASE(0x07, "0000fffe7f7f81d70080ffff26fef101", "0000fffe0080ffff0000000000000000"),
      SSSE3_CASE(0x08, "008000807f008000018180000080fe58", "008000807f0080000000000000000000"),
      SSSE3_CASE(0x09, "008000807fff800001808000817f0257", "008000807fff80000000000000000000"),
      SSSE3_CASE(0x0a, "008000807fff8000ff7f8000817f0157", "008000807fff80000000000000000000"),
      SSSE3_CASE(0x0b, "0080018000000000d0ff0200ff000002", "00800180000000000000000000000000"),
      SSSE3_CASE(0x1c, "0080017f010002003001560100010f03", "0080017f010002000000000000000000"),
      SSSE3_CASE(0x1d, "0080ff7f010002003000aa010001f102", "0080ff7f010002000000000000000000"),
      SSSE3_CASE(0x1e, "0080ff7f01000200d0ffaa010001f002", "0080ff7f010002000000000000000000"),
      SSSE3_CASE(0x0f, "000200d0ffaa0100ff0ffd008000807f", "000200008000807f0000000000000000"),
  };
  const auto left = hex("008000807fff8000ff7f80007f80fea8");
  const auto right = hex("0080ff7f01000200d0ffaa0100ff0ffd");
  for (const auto& item : cases) {
    const bool alignment_op = item.opcode == 0x0f;
    for (bool xmm : {false, true}) {
      const auto expected = hex(xmm ? item.xmm : item.mmx);
#if SIMD_SSSE3_NATIVE
      if (__builtin_cpu_supports("ssse3")) {
        check(item.oracle(left, right, xmm) == expected, "SSSE3 native result differs from golden");
        ++native_checks;
      }
#endif
      for (bool memory : {false, true}) {
        guest.setup(left, right);
        auto& cpu = guest.cpu;
        cpu.memory.write_block(0x5000, right.data(), right.size());
        const auto right_mmx = cpu.x87[1];
        Bytes code;
        if (xmm) code.push_back(0x66);
        code.insert(code.end(), {0x0f, std::uint8_t(alignment_op ? 0x3a : 0x38), item.opcode});
        if (memory) code.insert(code.end(), {0x06, 0x00, 0x50});
        else code.push_back(0xc1);
        if (alignment_op) code.push_back(5);
        guest.execute(code);
        check(cpu.mxcsr == mxcsr && cpu.xmm[1] == right, "SSSE3 changed MXCSR or right operand");
        if (xmm) check(cpu.xmm[0] == expected, "SSSE3 XMM result differs from golden");
        else check(std::equal(expected.begin(), expected.begin() + 8, cpu.x87[0].begin()) &&
                   cpu.x87[0][8] == 0xff && cpu.x87[0][9] == 0xff && cpu.fpu_tags == 0 &&
                   cpu.x87[1] == right_mmx && cpu.xmm[0] == left,
                   "SSSE3 MMX result, register alias or x87 state incorrect");
      }
    }
  }
}

template <std::uint8_t Prefix, std::uint8_t Opcode>
void float_case(Guest& guest, const Vector& lhs, const Vector& rhs, const Vector& expected) {
#if SIMD_SSSE3_NATIVE
  if (__builtin_cpu_supports("sse3")) {
    check(native_sse3<Prefix, Opcode>(lhs, rhs) == expected, "SSE3 native result differs from golden");
    ++native_checks;
  }
#endif
  guest.setup(lhs, rhs);
  guest.execute({Prefix, 0x0f, Opcode, 0xc1});
  check(guest.cpu.xmm[0] == expected && guest.cpu.xmm[1] == rhs && guest.cpu.mxcsr == mxcsr,
        "SSE3 floating-point result, source, or MXCSR incorrect");
}

void sse3_cases(Guest& guest) {
  const auto left = pack<float, 4>({1, 4, -2, 8}), right = pack<float, 4>({2, -3, 5, -7});
  const auto left64 = pack<double, 2>({1, 4}), right64 = pack<double, 2>({2, -3});
  float_case<0xf2, 0x7c>(guest, left, right, pack<float, 4>({5, 6, -1, -2}));
  float_case<0xf2, 0x7d>(guest, left, right, pack<float, 4>({-3, -10, 5, 12}));
  float_case<0xf2, 0xd0>(guest, left, right, pack<float, 4>({-1, 1, -7, 1}));
  float_case<0x66, 0x7c>(guest, left64, right64, pack<double, 2>({5, -1}));
  float_case<0x66, 0x7d>(guest, left64, right64, pack<double, 2>({-3, 5}));
  float_case<0x66, 0xd0>(guest, left64, right64, pack<double, 2>({-1, 1}));
  float_case<0xf3, 0x12>(guest, left, right, pack<float, 4>({2, 2, 5, 5}));
  float_case<0xf3, 0x16>(guest, left, right, pack<float, 4>({-3, -3, -7, -7}));
  float_case<0xf2, 0x12>(guest, left64, right64, pack<double, 2>({2, 2}));

  auto& cpu = guest.cpu;
  guest.setup(left, right);
  cpu.memory.write_block(0x4ffd, right.data(), right.size());
  guest.execute({0xf2, 0x0f, 0xf0, 0x06, 0xfd, 0x4f});
  check(cpu.xmm[0] == right, "LDDQU did not load all 16 unaligned bytes");
  guest.setup(left64, right64);
  cpu.memory.write_block(0xfff8, right64.data(), 8);
  guest.execute({0xf2, 0x0f, 0x12, 0x06, 0xf8, 0xff});
  check(cpu.xmm[0] == pack<double, 2>({2, 2}), "MOVDDUP read beyond its m64 operand");

  guest.setup(left, right);
  guest.fault({0xf3, 0x0f, 0x16, 0x06, 1, 0x50}, FaultCode::ProtectionFault);
  guest.setup(left, right);
  guest.fault({0x66, 0x0f, 0x38, 0x00, 0x06, 1, 0x50}, FaultCode::ProtectionFault);
  guest.setup(left, right);
  guest.fault({0xf2, 0x0f, 0xf0, 0xc1}, FaultCode::InvalidInstruction);
  guest.setup(left, right);
  guest.fault({0xf0, 0x66, 0x0f, 0x38, 0x00, 0xc1}, FaultCode::InvalidInstruction);
  guest.setup(left, right);
  cpu.cr0 |= 8;
  guest.fault({0x66, 0x0f, 0x38, 0x00, 0xc1}, FaultCode::DeviceNotAvailable);

  guest.setup(pack<std::uint32_t, 4>({0x7f800001, 0, 0, 0}), right);
  cpu.mxcsr &= ~(1U << 7);
  guest.fault({0xf2, 0x0f, 0x7c, 0xc1}, FaultCode::SimdFloatingPoint);
  check((cpu.mxcsr & 1) != 0, "unmasked SSE3 exception must retain invalid sticky bit");

  for (const auto opcode : {0xdb, 0xdd, 0xdf}) {
    guest.setup();
    cpu.write64(0x5000, 0x400e000000000000ULL); // 3.75
    cpu.write64(0x5010, UINT64_MAX);
    guest.execute({0xdd, 0x06, 0x00, 0x50}); // FLD m64
    guest.execute({static_cast<std::uint8_t>(opcode), 0x0e, 0x10, 0x50}); // FISTTP
    const auto width_mask = opcode == 0xdb ? 0xffffffffU : opcode == 0xdd ? UINT64_MAX : 0xffffU;
    check(cpu.read64(0x5010) == (~width_mask | 3ULL) && cpu.fpu_tags == 0xffff,
          "FISTTP failed to truncate and pop or changed bytes outside the destination");
  }
}

void rex_register_case(Guest& guest) {
  guest.setup();
  auto& cpu = guest.cpu;
  const auto boot = cosmic_pc::long_mode_boot_disk();
  cpu.memory.write_block(0x7c00, boot.data(), boot.size());
  cpu.eip = 0x7c00;
  cpu.interrupt_hook = [](Cpu& c, std::uint8_t vector) {
    if (vector != 0x15 || c.reg16(Cpu::EAX) != 0x2401) return false;
    c.a20_enabled = true;
    c.set_reg8(4, 0);
    c.set_flag(Cpu::CF, false);
    return true;
  };
  for (unsigned i = 0; i < 10000 && !cpu.halted; ++i)
    check(cpu.step() != StepResult::Faulted, "long-mode bootstrap fault");
  check(cpu.halted && cpu.is_long_mode(), "did not enter long mode");
  cpu.cr4 |= 0x600;
  cpu.eflags = flags;
  cpu.xmm[8] = hex("000102030405060708090a0b0c0d0e0f");
  cpu.xmm[9] = hex("0f0e0d0c0b0a09080706050403020100");
  guest.execute({0x66, 0x45, 0x0f, 0x38, 0x00, 0xc1}); // PSHUFB XMM8,XMM9
  check(cpu.xmm[8] == cpu.xmm[9] && cpu.xmm[8][0] == 15, "SSSE3 ignored REX register bits");
}
} // namespace

int main() {
  try {
    Guest guest;
    integer_cases(guest);
    sse3_cases(guest);
    rex_register_case(guest);
    std::cout << "X86_SSE3_SSSE3_PASS checks=" << checks << " native_oracles=" << native_checks << '\n';
  } catch (const std::exception& error) {
    std::cerr << "X86_SSE3_SSSE3_FAIL " << error.what() << '\n';
    return 1;
  }
}
