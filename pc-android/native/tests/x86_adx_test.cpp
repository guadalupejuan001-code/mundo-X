#include "../long_mode_guest.hpp"
#include "../x86_cpu.hpp"

#include <array>
#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string_view>

#if defined(__x86_64__) && defined(__linux__) && !defined(__ANDROID__) && \
    (defined(__GNUC__) || defined(__clang__))
#include <cpuid.h>
#define COSMIC_NATIVE_ADX 1
#else
#define COSMIC_NATIVE_ADX 0
#endif

namespace {
using cosmic_pc::Cpu;
using cosmic_pc::FaultCode;
using cosmic_pc::StepResult;

constexpr std::uint64_t kCode = 0xa000;
constexpr std::uint64_t kSource = 0xc200;
constexpr std::uint32_t kArithmetic = Cpu::CF | Cpu::PF | Cpu::AF |
                                      Cpu::ZF | Cpu::SF | Cpu::OF;
unsigned checks = 0, native_checks = 0;

void check(bool ok, const char* message) {
    ++checks;
    if (!ok) throw std::runtime_error(message);
}

void boot_to(Cpu& cpu, std::string_view mode) {
    const auto disk = cosmic_pc::long_mode_boot_disk();
    cpu.reset();
    cpu.memory.write_block(0x7c00, disk.data(), disk.size());
    cpu.interrupt_hook = [](Cpu& guest, std::uint8_t vector) {
        if (vector != 0x15 || guest.reg16(Cpu::EAX) != 0x2401)
            guest.fail("Unexpected BIOS call in ADX fixture");
        guest.a20_enabled = true;
        guest.set_reg8(4, 0);
        guest.set_flag(Cpu::CF, false);
        return true;
    };
    for (unsigned i = 0; i < 10000; ++i) {
        if (std::string_view(cpu.mode_name()) == mode && cpu.segments[Cpu::SS] == 0x10) return;
        if (cpu.step() == StepResult::Faulted) throw std::runtime_error(cpu.fault->describe());
    }
    throw std::runtime_error("ADX fixture did not reach the requested mode");
}

StepResult execute(Cpu& cpu, std::initializer_list<std::uint8_t> bytes) {
    cpu.memory.write_block(kCode, bytes.begin(), bytes.size());
    cpu.eip = kCode;
    cpu.halted = false;
    cpu.fault.reset();
    return cpu.step();
}

struct Result { std::uint64_t value; std::uint32_t flags; };

#if COSMIC_NATIVE_ADX
bool host_has_adx() {
    unsigned eax, ebx, ecx, edx;
    return __get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx) && (ebx & (1U << 19));
}

Result native(bool adox, bool wide, std::uint64_t left, std::uint64_t right,
              std::uint32_t flags) {
    std::uint64_t saved_flags;
    const auto initial_flags = std::uint64_t(flags);
    // Leave the Linux red zone intact. Load and capture the flags within
    // the same asm block so compiler-generated instructions cannot alter them.
#define COSMIC_ADX_ORACLE(mnemonic, width) \
    __asm__ __volatile__( \
        "leaq -128(%%rsp), %%rsp\n\t" \
        "pushq %[initial]\n\t" \
        "popfq\n\t" \
        mnemonic " %" width "[right], %" width "[left]\n\t" \
        "pushfq\n\t" \
        "popq %[flags]\n\t" \
        "leaq 128(%%rsp), %%rsp\n\t" \
        : [left] "+&r" (left), [flags] "=&r" (saved_flags) \
        : [right] "r" (right), [initial] "r" (initial_flags) \
        : "cc", "memory")
    if (adox && wide) COSMIC_ADX_ORACLE("adox", "");
    else if (adox) COSMIC_ADX_ORACLE("adox", "k");
    else if (wide) COSMIC_ADX_ORACLE("adcx", "");
    else COSMIC_ADX_ORACLE("adcx", "k");
#undef COSMIC_ADX_ORACLE
    return {left, std::uint32_t(saved_flags)};
}
#endif

void register_cases() {
    Cpu cpu(4U << 20);
    boot_to(cpu, "long64");
    constexpr std::array<std::uint64_t, 9> operands{{
        0, 1, 2, 0x7fffffff, 0xffffffff, 0x100000000ULL,
        0x7fffffffffffffffULL, 0x8000000000000000ULL, UINT64_MAX
    }};
#if COSMIC_NATIVE_ADX
    const bool native_available = host_has_adx();
#endif
    for (bool wide : {false, true}) {
        for (bool adox : {false, true}) {
            const auto selected = adox ? Cpu::OF : Cpu::CF;
            const std::uint8_t prefix = adox ? 0xf3 : 0x66;
            const auto max = wide ? UINT64_MAX : std::uint64_t(UINT32_MAX);
            for (auto lhs : operands) {
                for (auto rhs : operands) {
                    for (unsigned chain_bits = 0; chain_bits < 4; ++chain_bits) {
                        const auto initial = 2U | Cpu::AF | Cpu::SF | Cpu::ZF | Cpu::PF |
                            ((chain_bits & 1U) ? Cpu::CF : 0U) |
                            ((chain_bits & 2U) ? Cpu::OF : 0U);
                        const std::uint64_t a = lhs & max, b = rhs & max;
                        const auto carry_in = (initial & selected) != 0;
                        const auto folded_sum = (a + b + carry_in) & max;
                        const auto carry_out = b > max - a || (b == max - a && carry_in);
                        const auto expected_flags = (initial & ~selected) | (carry_out ? selected : 0U);
                        cpu.regs[Cpu::EAX] = lhs;
                        cpu.regs[Cpu::EBX] = rhs;
                        cpu.eflags = initial;
                        const auto result = wide
                            ? execute(cpu, {prefix, 0x48, 0x0f, 0x38, 0xf6, 0xc3})
                            : execute(cpu, {prefix,       0x0f, 0x38, 0xf6, 0xc3});
                        check(result == StepResult::Executed && cpu.eip == kCode + (wide ? 6 : 5),
                              "ADX register instruction did not retire");
                        check(cpu.regs[Cpu::EAX] == folded_sum && cpu.regs[Cpu::EBX] == rhs &&
                              cpu.eflags == expected_flags,
                              "ADX result, inactive carry chain, or unrelated flags changed");
#if COSMIC_NATIVE_ADX
                        if (native_available) {
                            const auto host = native(adox, wide, lhs, rhs, initial);
                            check(host.value == cpu.regs[Cpu::EAX] &&
                                  (host.flags & kArithmetic) == (cpu.eflags & kArithmetic),
                                  "ADX disagrees with native execution");
                            ++native_checks;
                        }
#endif
                    }
                }
            }
        }
    }

    cpu.regs[Cpu::R8] = UINT64_MAX;
    cpu.regs[Cpu::R9] = 1;
    cpu.eflags = 2 | Cpu::OF;
    check(execute(cpu, {0x66, 0x4d, 0x0f, 0x38, 0xf6, 0xc8}) == StepResult::Executed &&
          cpu.regs[Cpu::R9] == 0 && cpu.regs[Cpu::R8] == UINT64_MAX &&
          cpu.eflags == (2 | Cpu::CF | Cpu::OF), "REX.R/B ADCX destination and source");
    check(execute(cpu, {0xf3, 0x4d, 0x0f, 0x38, 0xf6, 0xc8}) == StepResult::Executed &&
          cpu.regs[Cpu::R9] == 0 && cpu.eflags == (2 | Cpu::CF | Cpu::OF),
          "ADOX carries independently after ADCX");
}

void modes_and_memory() {
    Cpu cpu(4U << 20);
    for (const auto* mode : {"real16", "protected32", "compat32"}) {
        if (std::string_view(mode) == "real16") cpu.reset();
        else boot_to(cpu, mode);
        cpu.regs[Cpu::EAX] = 0x11111111ffff0000ULL;
        cpu.regs[Cpu::EBX] = 0x00010000U;
        cpu.eflags = 2 | Cpu::OF;
        check(execute(cpu, {0x66, 0x0f, 0x38, 0xf6, 0xc3}) == StepResult::Executed &&
              cpu.regs[Cpu::EAX] == 0 && cpu.eflags == (2 | Cpu::CF | Cpu::OF),
              "ADX outside 64-bit code must use 32-bit operands");
    }

    boot_to(cpu, "long64");
    cpu.idtr = {0, 0};
    cpu.memory[kSource] = 2;
    cpu.regs[Cpu::EAX] = UINT64_MAX;
    cpu.regs[Cpu::EBX] = kSource;
    cpu.eflags = 2 | Cpu::OF | Cpu::ZF;
    check(execute(cpu, {0xf3, 0x48, 0x0f, 0x38, 0xf6, 0x03}) == StepResult::Executed &&
          cpu.regs[Cpu::EAX] == 2 && cpu.read64(kSource) == 2 &&
          cpu.eflags == (2 | Cpu::OF | Cpu::ZF), "ADOX 64-bit memory source is read-only");
    cpu.regs[Cpu::EBX] = (0x1357ULL << 32) | kSource;
    cpu.eflags = 2 | Cpu::CF;
    check(execute(cpu, {0x67, 0x66, 0x0f, 0x38, 0xf6, 0x03}) == StepResult::Executed &&
          cpu.regs[Cpu::EAX] == 5 && cpu.eflags == 2, "ADX with 32-bit address size");

    unsigned reads = 0;
    cpu.regs[Cpu::EBX] = kSource;
    cpu.mmio_claim_hook = [](auto address) { return address >= kSource && address < kSource + 4; };
    cpu.mmio_read32_hook = [&](auto address) -> std::optional<std::uint32_t> {
        check(address == kSource, "ADX read the wrong MMIO register");
        ++reads;
        return 7;
    };
    check(execute(cpu, {0xf3, 0x0f, 0x38, 0xf6, 0x03}) == StepResult::Executed &&
          reads == 1 && cpu.regs[Cpu::EAX] == 12, "ADX must issue exactly one MMIO dword read");

    const auto expect_fault = [&](std::initializer_list<std::uint8_t> code, FaultCode expected) {
        const auto regs = cpu.regs;
        const auto flags = cpu.eflags;
        const auto retired = cpu.instructions;
        check(execute(cpu, code) == StepResult::Faulted && cpu.fault && cpu.fault->code == expected &&
              cpu.eip == kCode && cpu.regs == regs && cpu.eflags == flags &&
              cpu.instructions == retired, "ADX fault must preserve architectural state");
    };
    expect_fault({0xf0, 0x66, 0x0f, 0x38, 0xf6, 0x03}, FaultCode::InvalidInstruction);
    expect_fault({0x0f, 0x38, 0xf6, 0x03}, FaultCode::InvalidInstruction);
    expect_fault({0xf2, 0x0f, 0x38, 0xf6, 0x03}, FaultCode::InvalidInstruction);
    check(reads == 1, "Invalid ADX encoding must not access MMIO");
    cpu.mmio_claim_hook = {};
    cpu.mmio_read32_hook = {};
    cpu.regs[Cpu::EBX] = 0x1ffffc;
    expect_fault({0x66, 0x48, 0x0f, 0x38, 0xf6, 0x03}, FaultCode::PageFault);
    check(cpu.cr2 == 0x200000 && cpu.fault->error_code == 0,
          "Split-page ADX read must fault at the first missing byte");
}
}

int main() {
    try {
        register_cases();
        modes_and_memory();
        std::cout << "ADX_PASS checks=" << checks << " native_cases=" << native_checks << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "ADX_FAIL " << error.what() << '\n';
        return 1;
    }
}
