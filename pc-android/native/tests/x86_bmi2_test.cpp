#include "../pc_machine.hpp"

#include <array>
#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>

namespace {
using cosmic_pc::Cpu;
using cosmic_pc::FaultCode;
using cosmic_pc::PcMachine;
using cosmic_pc::StepResult;

constexpr std::uint64_t entry = 0xa000;
constexpr unsigned flags_mask = Cpu::CF | Cpu::OF | Cpu::SF | Cpu::ZF | Cpu::PF | Cpu::AF;
constexpr unsigned bzhi_flags = Cpu::CF | Cpu::OF | Cpu::SF | Cpu::ZF;

enum class Operation { Bzhi, Pdep, Pext, Mulx, Sarx, Shlx, Shrx, Rorx };
constexpr std::array<Operation, 8> operations{
    Operation::Bzhi, Operation::Pdep, Operation::Pext, Operation::Mulx,
    Operation::Sarx, Operation::Shlx, Operation::Shrx, Operation::Rorx};

struct Result { std::uint64_t value, other, flags; };

void check(bool ok, const char* description) {
    if (!ok) throw std::runtime_error(description);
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

void enter_long(PcMachine& machine) {
    machine.boot_long_mode_demo();
    machine.run(4000);
    check(machine.cpu.is_long_mode() && machine.cpu.halted && !machine.cpu.fault,
          "failed to boot the x64 fixture");
}

Result run(Cpu& cpu, Operation op, bool wide, std::uint64_t value, std::uint64_t other,
           unsigned flags, std::uint8_t immediate = 33) {
    // ModRM chooses r8 and r10; VEX.vvvv chooses r9 (reserved for RORX).
    unsigned opcode = 0xf7, prefix = 0;
    switch (op) {
        case Operation::Bzhi: opcode = 0xf5; break;
        case Operation::Pdep: opcode = 0xf5; prefix = 3; break;
        case Operation::Pext: opcode = 0xf5; prefix = 2; break;
        case Operation::Mulx: opcode = 0xf6; prefix = 3; break;
        case Operation::Sarx: prefix = 2; break;
        case Operation::Shlx: prefix = 1; break;
        case Operation::Shrx: prefix = 3; break;
        case Operation::Rorx: opcode = 0xf0; prefix = 3; break;
    }
    const bool rotate = op == Operation::Rorx;
    const std::array<std::uint8_t, 6> code{0xc4, std::uint8_t(rotate ? 0x43 : 0x42),
        std::uint8_t((wide ? 0x80 : 0) | (rotate ? 0x78 : 0x30) | prefix),
        std::uint8_t(opcode), 0xc2, immediate};
    const auto length = rotate ? 6U : 5U;
    load(cpu, code.data(), length);
    cpu.regs[Cpu::R8] = UINT64_MAX;
    cpu.regs[Cpu::R9] = other;
    cpu.regs[Cpu::EDX] = other;
    cpu.regs[Cpu::R10] = value;
    cpu.eflags = flags | 2U;
    const auto start = cpu.instructions;
    one(cpu);
    check(cpu.eip == entry + length && cpu.instructions == start + 1 &&
          cpu.regs[Cpu::R10] == value && cpu.regs[Cpu::EDX] == other &&
          (op == Operation::Mulx || cpu.regs[Cpu::R9] == other), "BMI2 corrupted CPU state");
    const auto preserved = op == Operation::Bzhi ? flags_mask & ~bzhi_flags : flags_mask;
    check((cpu.eflags & preserved) == (flags & preserved), "BMI2 flags were not retained");
    return {cpu.regs[Cpu::R8], cpu.regs[Cpu::R9], cpu.eflags};
}

void fixed_cases() {
    PcMachine machine(4U << 20);
    enter_long(machine);
    auto& c = machine.cpu;
    check(run(c, Operation::Pdep, true, 0x55, 0xb, flags_mask).value == 0x45, "PDEP result");
    check(run(c, Operation::Pext, true, 0x55, 0x45, flags_mask).value == 0xb, "PEXT result");
    check(run(c, Operation::Sarx, false, 0x80000000, 36, flags_mask).value == 0xf8000000, "SARX result");
    check(run(c, Operation::Shlx, true, 5, 65, flags_mask).value == 10, "SHLX result");
    check(run(c, Operation::Shrx, false, 0x80000000, 31, flags_mask).value == 1, "SHRX result");
    check(run(c, Operation::Rorx, true, 1, 0, flags_mask, 129).value == (1ULL << 63), "RORX result");
    check(run(c, Operation::Rorx, false, UINT64_MAX, 0, flags_mask, 0).value == 0xffffffff, "RORX count zero");
    const auto product = run(c, Operation::Mulx, true, UINT64_MAX, 2, flags_mask);
    check(product.value == 1 && product.other == UINT64_MAX - 1, "MULX result");
    const auto cut = run(c, Operation::Bzhi, false, UINT64_MAX, 256, flags_mask);
    check(cut.value == 0 && (cut.flags & bzhi_flags) == Cpu::ZF, "BZHI low byte count");
    const auto uncut = run(c, Operation::Bzhi, false, UINT64_MAX, 32, flags_mask);
    check(uncut.value == 0xffffffff && (uncut.flags & bzhi_flags) == (Cpu::SF | Cpu::CF), "BZHI carry and sign");

    // MULX r8,r8,r10: the aliased register receives the high half.
    load(c, {0xc4, 0x42, 0xbb, 0xf6, 0xc2});
    c.regs[Cpu::EDX] = 2;
    c.regs[Cpu::R10] = UINT64_MAX;
    one(c);
    check(c.regs[Cpu::R8] == 1, "MULX aliased output order");

    // MULX r8,r9,[r12+r13*8+8] exercises VEX.R, VEX.X and VEX.B together.
    load(c, {0xc4, 0x02, 0xb3, 0xf6, 0x44, 0xec, 0x08});
    c.regs[Cpu::EDX] = 3;
    c.regs[Cpu::R12] = 0xb000;
    c.regs[Cpu::R13] = 2;
    c.write64(0xb018, UINT64_MAX);
    one(c);
    check(c.regs[Cpu::R8] == 2 && c.regs[Cpu::R9] == UINT64_MAX - 2, "MULX extended SIB load");

    // RORX rax,[rip],8. The memory operand begins after the immediate.
    load(c, {0xc4, 0xe3, 0xfb, 0xf0, 0x05, 0, 0, 0, 0, 8});
    c.write64(entry + 10, 0x123456789abcdef0ULL);
    one(c);
    check(c.regs[Cpu::EAX] == 0xf0123456789abcdeULL && c.eip == entry + 10, "RORX RIP-relative load");

    for (auto invalid : {std::initializer_list<std::uint8_t>{0xc4,0xe2,0xfc,0xf5,0xc0}, // VEX.L=1
                         {0x66,0xc4,0xe2,0xf8,0xf5,0xc0}, // legacy 66
                         {0x48,0x67,0xc4,0xe2,0xf8,0xf5,0xc0}, // legacy REX
                         {0xf0,0xc4,0xe2,0xf8,0xf5,0xc0}, // LOCK
                         {0xc4,0xe2,0xf9,0xf5,0xc0}, // invalid pp
                         {0xc4,0xe3,0xf3,0xf0,0xc0,1}}) { // RORX reserved vvvv
        load(c, invalid);
        const auto saved_regs = c.regs;
        const auto saved_flags = c.eflags;
        const auto retired = c.instructions;
        c.idtr = {0, 0};
        check(c.step() == StepResult::Faulted && c.fault->code == FaultCode::InvalidInstruction &&
              c.instructions == retired && c.regs == saved_regs && c.eflags == saved_flags &&
              c.eip == entry, "invalid BMI2 encoding did not fault without side effects");
    }

    load(c, {0xc4, 0x42, 0xb3, 0xf6, 0x02}); // MULX r8,r9,[r10].
    c.regs[Cpu::R10] = 0x0000800000000000ULL;
    const auto saved_regs = c.regs;
    const auto retired = c.instructions;
    check(c.step() == StepResult::Faulted && c.fault->code == FaultCode::ProtectionFault &&
          c.instructions == retired && c.regs == saved_regs && c.eip == entry,
          "MULX did not preserve its destinations on a memory fault");
}

void legacy_decode() {
    Cpu cpu(2U << 20);
    cpu.reset(0, entry);
    load(cpu, {0xc4,0x06,0x00,0xb0, 0xc5,0x1e,0x04,0xb0});
    cpu.write16(0xb000, 0x1234);
    cpu.write16(0xb002, 0x2345);
    cpu.write16(0xb004, 0x3456);
    cpu.write16(0xb006, 0x4567);
    one(cpu);
    one(cpu);
    check(cpu.reg16(Cpu::EAX) == 0x1234 && cpu.segments[Cpu::ES] == 0x2345 &&
          cpu.reg16(Cpu::EBX) == 0x3456 && cpu.segments[Cpu::DS] == 0x4567, "legacy LES/LDS decode changed");
    load(cpu, {0xc4,0xe2,0xf8,0xf5,0xc0});
    check(cpu.step() == StepResult::Faulted && cpu.fault->code == FaultCode::InvalidInstruction,
          "real mode accepted a BMI2 VEX prefix");

    cpu.reset(0, entry);
    cpu.a20_enabled = true;
    cpu.gdtr = {0x0f, 0x3000};
    cpu.write64(0x3008, 0x00cf9a000000ffffULL);
    cpu.cr0 |= 1;
    load(cpu, {0x66,0xea,0x00,0xa0,0x00,0x00,0x08,0x00});
    one(cpu);
    check(std::string(cpu.mode_name()) == "protected32", "failed to enter protected mode");
    load(cpu, {0xc4,0xe2,0xe8,0xf5,0xc3}); // BZHI eax,ebx,edx, VEX.W ignored.
    cpu.regs[Cpu::EBX] = 0xffffffffffffffffULL;
    cpu.regs[Cpu::EDX] = 32;
    one(cpu);
    check(cpu.regs[Cpu::EAX] == 0xffffffff && cpu.flag(Cpu::CF), "protected BMI2 operand size");
}

#if defined(__x86_64__) && defined(__linux__) && !defined(__ANDROID__) && \
    (defined(__GNUC__) || defined(__clang__))
Result native(Operation op, bool wide, std::uint64_t value, std::uint64_t other, unsigned flags) {
    Result result{0, other, 0};
    const std::uint64_t initial_flags = flags | 2U;
    // Protect the red zone and compare defined FLAGS immediately after the instruction.
#define BMI2_NATIVE(mnemonic, operands) \
    __asm__ __volatile__("leaq -128(%%rsp), %%rsp\n\t" \
        "pushq %[initial]\n\tpopfq\n\t" mnemonic " " operands "\n\t" \
        "pushfq\n\tpopq %[flags]\n\tleaq 128(%%rsp), %%rsp" \
        : [out] "=&r" (result.value), [low] "+&r" (result.other), [flags] "=&r" (result.flags) \
        : [src] "r" (value), [v] "r" (other), "d" (other), [initial] "r" (initial_flags) : "cc", "memory")
#define BMI2_WIDTH(mnemonic, a, b, c) \
    do { \
        if (wide) BMI2_NATIVE(mnemonic "q", "%[" a "], %[" b "], %[" c "]"); \
        else BMI2_NATIVE(mnemonic "l", "%k[" a "], %k[" b "], %k[" c "]"); \
    } while (false)
    switch (op) {
        case Operation::Bzhi: BMI2_WIDTH("bzhi", "v", "src", "out"); break;
        case Operation::Pdep: BMI2_WIDTH("pdep", "src", "v", "out"); break;
        case Operation::Pext: BMI2_WIDTH("pext", "src", "v", "out"); break;
        case Operation::Mulx: BMI2_WIDTH("mulx", "src", "low", "out"); break;
        case Operation::Sarx: BMI2_WIDTH("sarx", "v", "src", "out"); break;
        case Operation::Shlx: BMI2_WIDTH("shlx", "v", "src", "out"); break;
        case Operation::Shrx: BMI2_WIDTH("shrx", "v", "src", "out"); break;
        case Operation::Rorx:
            if (wide) BMI2_NATIVE("rorxq", "$33, %[src], %[out]");
            else BMI2_NATIVE("rorxl", "$33, %k[src], %k[out]");
            break;
    }
#undef BMI2_WIDTH
#undef BMI2_NATIVE
    return result;
}

unsigned compare_native() {
    if (!__builtin_cpu_supports("bmi2")) return 0;
    PcMachine machine(4U << 20);
    enter_long(machine);
    std::mt19937_64 random(0xb2fa17);
    unsigned checks = 0;
    for (unsigned i = 0; i < 512; ++i) {
        const auto value = i == 0 ? 0 : i == 1 ? UINT64_MAX : random();
        const auto other = i < 128 ? i : random();
        const auto flags = unsigned(random()) & flags_mask;
        for (const bool wide : {false, true}) for (const auto op : operations) {
            const auto expected = native(op, wide, value, other, flags);
            const auto actual = run(machine.cpu, op, wide, value, other, flags);
            const auto compared = op == Operation::Bzhi ? bzhi_flags : flags_mask;
            check(expected.value == actual.value && expected.other == actual.other &&
                  (expected.flags & compared) == (actual.flags & compared), "BMI2 differs from native x86");
            ++checks;
        }
    }
    return checks;
}
#else
unsigned compare_native() { return 0; }
#endif
}  // namespace

int main() try {
    fixed_cases();
    legacy_decode();
    const auto comparisons = compare_native();
    std::cout << "BMI2 PASS native_comparisons=" << comparisons << '\n';
    return 0;
} catch (const std::exception& error) {
    std::cerr << "BMI2 FAIL " << error.what() << '\n';
    return 1;
}
