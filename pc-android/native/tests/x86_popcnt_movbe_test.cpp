#include "../pc_machine.hpp"

#include <array>
#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <random>
#include <stdexcept>

#if defined(__x86_64__) && defined(__linux__) && !defined(__ANDROID__) && \
    (defined(__GNUC__) || defined(__clang__))
#include <cpuid.h>
#define X86_NATIVE_POPCNT_MOVBE
#endif

namespace {
using cosmic_pc::Cpu;
using cosmic_pc::FaultCode;
using cosmic_pc::PcMachine;
using cosmic_pc::StepResult;

constexpr std::uint64_t entry = 0xa000;
constexpr std::uint64_t data = 0xb001;
constexpr unsigned status = Cpu::CF | Cpu::PF | Cpu::AF | Cpu::ZF | Cpu::SF | Cpu::OF;
constexpr unsigned features = (1U << 22) | (1U << 23);

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void load(Cpu& cpu, const std::uint8_t* code, std::size_t length) {
    cpu.memory.write_block(entry, code, length);
    cpu.eip = entry;
    cpu.halted = false;
    cpu.fault.reset();
}

void load(Cpu& cpu, std::initializer_list<std::uint8_t> code) {
    load(cpu, code.begin(), code.size());
}

void one(Cpu& cpu) {
    if (cpu.step() != StepResult::Executed || cpu.fault)
        throw std::runtime_error(cpu.fault ? cpu.fault->describe() : "unexpected halt");
}

void fault(Cpu& cpu, FaultCode code) {
    const auto regs = cpu.regs;
    const auto flags = cpu.eflags;
    const auto retired = cpu.instructions;
    cpu.idtr = {0, 0};
    check(cpu.step() == StepResult::Faulted && cpu.fault && cpu.fault->code == code &&
          cpu.eip == entry && cpu.regs == regs && cpu.eflags == flags && cpu.instructions == retired,
          "instruction failed to roll back after a fault");
}

void load_x64(Cpu& cpu, unsigned bytes, bool popcnt, bool store = false, bool memory = true) {
    // R8 is the ModRM.reg operand and R10 is the register source or memory base.
    std::array<std::uint8_t, 6> code{};
    unsigned n = 0;
    if (bytes == 2) code[n++] = 0x66;
    if (popcnt) code[n++] = 0xf3;
    code[n++] = bytes == 8 ? 0x4d : 0x45;
    code[n++] = 0x0f;
    if (!popcnt) code[n++] = 0x38;
    code[n++] = popcnt ? 0xb8 : store ? 0xf1 : 0xf0;
    code[n++] = memory ? 0x02 : 0xc2;
    load(cpu, code.data(), n);
}

unsigned cpuid_ecx(Cpu& cpu) {
    load(cpu, {0x0f, 0xa2});
    cpu.regs[Cpu::EAX] = 1;
    cpu.regs[Cpu::ECX] = 0;
    one(cpu);
    return static_cast<unsigned>(cpu.regs[Cpu::ECX]);
}

void fixed_cases(Cpu& cpu) {
    check((cpuid_ecx(cpu) & features) == 0, "legacy profile advertised POPCNT or MOVBE");
    cpu.use_windows_x64_profile();
    check((cpuid_ecx(cpu) & features) == features, "Windows profile omitted POPCNT or MOVBE");

    cpu.regs[Cpu::R8] = 0xfedcba9876543210ULL;
    cpu.regs[Cpu::R10] = 0xff00;
    cpu.eflags = status | Cpu::DF | 2U;
    load_x64(cpu, 2, true, false, false);
    one(cpu);
    check(cpu.regs[Cpu::R8] == 0xfedcba9876540008ULL && cpu.eflags == (Cpu::DF | 2U),
          "word POPCNT must preserve the upper destination and non-arithmetic flags");

    cpu.regs[Cpu::R10] = 0xfedcba9800000000ULL;
    load_x64(cpu, 4, true, false, false);
    one(cpu);
    check(cpu.regs[Cpu::R8] == 0 && cpu.eflags == (Cpu::ZF | Cpu::DF | 2U),
          "dword POPCNT must ignore upper source and clear upper destination");

    cpu.eflags = status | 2U;
    load(cpu, {0x48, 0x0f, 0x38, 0xf0, 0x05, 0, 0, 0, 0}); // MOVBE RAX,[RIP].
    cpu.write64(entry + 9, 0x123456789abcdef0ULL);
    one(cpu);
    check(cpu.regs[Cpu::EAX] == 0xf0debc9a78563412ULL && cpu.eflags == (status | 2U),
          "MOVBE RIP-relative load did not reverse bytes or preserve flags");

    cpu.regs[Cpu::R8] = 0x45cd1023ULL;
    cpu.regs[Cpu::R10] = data;
    cpu.write64(data, 0xfedcba9876543210ULL);
    load_x64(cpu, 2, false, true);
    one(cpu);
    check(cpu.read64(data) == 0xfedcba9876542310ULL && cpu.eflags == (status | 2U),
          "MOVBE word store must preserve neighboring bytes and flags");
    load_x64(cpu, 4, false, true);
    one(cpu);
    check(cpu.read64(data) == 0xfedcba982310cd45ULL && cpu.eflags == (status | 2U),
          "MOVBE dword store must preserve neighboring bytes and flags");

    for (auto invalid : {std::initializer_list<std::uint8_t>{0x0f, 0xb8, 0xc0},
                         {0xf2, 0x0f, 0xb8, 0xc0}, {0xf0, 0xf3, 0x0f, 0xb8, 0xc0},
                         {0x0f, 0x38, 0xf0, 0xc0}, {0x0f, 0x38, 0xf1, 0xc0},
                         {0xf3, 0x0f, 0x38, 0xf0, 0x00}, {0xf0, 0x0f, 0x38, 0xf1, 0x00}}) {
        load(cpu, invalid);
        fault(cpu, FaultCode::InvalidInstruction);
    }

    cpu.regs[Cpu::R10] = 0x0000800000000000ULL;
    load_x64(cpu, 8, true);
    fault(cpu, FaultCode::ProtectionFault);
    load_x64(cpu, 8, false);
    fault(cpu, FaultCode::ProtectionFault);

    // The boot fixture identity maps the first 2 MiB. A cross-page store must
    // leave the mapped portion alone when the second page faults.
    cpu.regs[Cpu::R10] = 0x1ffffc;
    cpu.write32(0x1ffffc, 0x89abcdefU);
    load_x64(cpu, 8, false, true);
    fault(cpu, FaultCode::PageFault);
    check(cpu.read32(0x1ffffc) == 0x89abcdefU && cpu.cr2 == 0x200000,
          "MOVBE partially wrote a destination before a page fault");
}

void legacy_cases() {
    Cpu cpu(2U << 20);
    cpu.reset(0, entry);
    cpu.regs[Cpu::EAX] = 0xaabbccdd;
    cpu.eflags = status | 2U;
    cpu.write32(data, 0x12345678);
    load(cpu, {0xf3, 0x0f, 0xb8, 0x06, 0x01, 0xb0}); // POPCNT AX,[B001].
    one(cpu);
    check(cpu.regs[Cpu::EAX] == 0xaabb0008 && cpu.eflags == 2U, "real-mode word POPCNT");
    load(cpu, {0x66, 0x0f, 0x38, 0xf0, 0x06, 0x01, 0xb0}); // MOVBE EAX,[B001].
    one(cpu);
    check(cpu.regs[Cpu::EAX] == 0x78563412 && cpu.eflags == 2U, "real-mode dword MOVBE");
}

#ifdef X86_NATIVE_POPCNT_MOVBE
struct CountResult { std::uint64_t value, flags; };

CountResult native_count(unsigned bytes, std::uint64_t source, std::uint64_t initial,
                         std::uint64_t flags) {
    CountResult result{initial, 0};
#define NATIVE_COUNT(instruction) \
    asm volatile("leaq -128(%%rsp), %%rsp\n\tpushq %[input_flags]\n\tpopfq\n\t" \
                 instruction "\n\tpushfq\n\tpopq %[flags]\n\tleaq 128(%%rsp), %%rsp" \
                 : [out] "+&r" (result.value), [flags] "=&r" (result.flags) \
                 : [source] "r" (source), [input_flags] "r" (flags) : "cc", "memory")
    if (bytes == 2) NATIVE_COUNT("popcntw %w[source], %w[out]");
    else if (bytes == 4) NATIVE_COUNT("popcntl %k[source], %k[out]");
    else NATIVE_COUNT("popcntq %[source], %[out]");
#undef NATIVE_COUNT
    return result;
}

template <typename Word>
unsigned compare_native(Cpu& cpu, std::mt19937_64& random, unsigned available) {
    constexpr unsigned bytes = sizeof(Word);
    constexpr std::uint64_t initial = 0xdeadbeef98765432ULL;
    constexpr std::uint64_t width_mask = static_cast<Word>(~Word{0});
    unsigned comparisons = 0;
    for (unsigned i = 0; i < 512; ++i) {
        const auto input = i == 0 ? 0 : i == 1 ? UINT64_MAX : random();
        const auto flags = (random() & status) | 2U;
        cpu.write64(data, input);
        if (available & (1U << 23)) {
            cpu.eflags = static_cast<unsigned>(flags);
            cpu.regs[Cpu::R10] = i & 1 ? input : data;
            cpu.regs[Cpu::R8] = initial;
            load_x64(cpu, bytes, true, false, !(i & 1));
            one(cpu);
            const auto expected = native_count(bytes, input, initial, flags);
            check(cpu.regs[Cpu::R8] == expected.value && (cpu.eflags & status) == (expected.flags & status),
                  "POPCNT differs from the host instruction");
            ++comparisons;
        }
        if (available & (1U << 22)) {
            Word native_load;
            const auto source = static_cast<Word>(input);
            asm volatile("movbe %1, %0" : "=r" (native_load) : "m" (source));
            cpu.eflags = static_cast<unsigned>(flags);
            cpu.regs[Cpu::R10] = data;
            cpu.regs[Cpu::R8] = initial;
            load_x64(cpu, bytes, false);
            one(cpu);
            const auto preserve = bytes == 2 ? initial & ~width_mask : 0;
            check(cpu.regs[Cpu::R8] == (native_load | preserve) && cpu.eflags == flags,
                  "MOVBE load differs from the host instruction");

            Word native_store;
            asm volatile("movbe %1, %0" : "=m" (native_store) : "r" (source));
            cpu.regs[Cpu::R8] = input;
            cpu.write64(data, initial);
            load_x64(cpu, bytes, false, true);
            one(cpu);
            check(cpu.read64(data) == (native_store | (initial & ~width_mask)) && cpu.eflags == flags,
                  "MOVBE store differs from the host instruction or touched a neighboring byte");
            comparisons += 2;
        }
    }
    return comparisons;
}
#endif
} // namespace

int main() try {
    PcMachine machine(4U << 20);
    machine.boot_long_mode_demo();
    machine.run(4000);
    check(machine.cpu.is_long_mode() && machine.cpu.halted && !machine.cpu.fault,
          "failed to boot the x64 fixture");
    fixed_cases(machine.cpu);
    legacy_cases();
    unsigned comparisons = 0;
#ifdef X86_NATIVE_POPCNT_MOVBE
    unsigned a, b, c, d;
    if (__get_cpuid(1, &a, &b, &c, &d)) {
        std::mt19937_64 random(0xa7d34a5fU);
        comparisons += compare_native<std::uint16_t>(machine.cpu, random, c);
        comparisons += compare_native<std::uint32_t>(machine.cpu, random, c);
        comparisons += compare_native<std::uint64_t>(machine.cpu, random, c);
    }
#endif
    std::cout << "X86_POPCNT_MOVBE_PASS native_comparisons=" << comparisons << '\n';
    return 0;
} catch (const std::exception& error) {
    std::cerr << "X86_POPCNT_MOVBE_FAIL " << error.what() << '\n';
    return 1;
}
