#include "../pc_machine.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <stdexcept>

namespace {
using cosmic_pc::Cpu;
using cosmic_pc::MemoryFabric;
using cosmic_pc::PcMachine;

constexpr std::uint64_t code = 0xa000;
constexpr std::uint64_t linear = 0x200000;
constexpr std::uint64_t first = 0x40000, second = 0x50000, next = 0x60000;
constexpr std::uint64_t data_table = 0x4000, ready = 0x63;
constexpr unsigned page_bytes = MemoryFabric::kPageSize;
constexpr unsigned instructions_per_round = 6;
constexpr unsigned rounds = 2048;
// Read the four x86 operand widths, then count down. The base can be unaligned.
constexpr std::uint8_t loop[] = {
    0x48,0x8b,0x06,            // MOV RAX,[RSI]
    0x8b,0x56,0x08,            // MOV EDX,[RSI+8]
    0x44,0x0f,0xb7,0x46,0x0c, // MOVZX R8D,word [RSI+12]
    0x44,0x0f,0xb6,0x4e,0x0f, // MOVZX R9D,byte [RSI+15]
    0x83,0xe9,0x01,0x75,0xeb, // SUB ECX,1; JNZ to MOV
    0xf4};                    // HLT

void check(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}

void fill_page(Cpu& cpu, std::uint64_t address, std::uint32_t seed) {
  std::array<std::uint8_t, page_bytes> bytes;
  for (auto& b : bytes) {
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    b = static_cast<std::uint8_t>(seed);
  }
  cpu.memory.write_block(address, bytes.data(), bytes.size());
}

void prepare(Cpu& cpu, std::uint64_t offset, unsigned iterations) {
  cpu.halted = false;
  cpu.eip = code;
  cpu.regs[Cpu::ESI] = linear + offset;
  cpu.regs[Cpu::ECX] = iterations;
}

struct Measurement {
  std::uint64_t hits, misses, callbacks, steps, ns;
};

Measurement run(PcMachine& machine, std::uint64_t physical, unsigned offset, unsigned iterations) {
  auto& cpu = machine.cpu;
  const std::array<std::uint64_t, 4> expected{cpu.read64(physical + offset),
      cpu.read32(physical + offset + 8), cpu.read16(physical + offset + 12), cpu.read8(physical + offset + 15)};
  prepare(cpu, offset, iterations);
  const auto stats = cpu.ether_arm64_stats();
  const auto before = cpu.instructions;
  const auto start = std::chrono::steady_clock::now();
  machine.run(instructions_per_round * iterations + 1);
  const auto elapsed = std::chrono::steady_clock::now() - start;
  const auto& after = cpu.ether_arm64_stats();
  check(cpu.halted && !cpu.fault && cpu.instructions - before == instructions_per_round * iterations + 1,
        "x86 guest failed to retire the requested loop and HLT");
  check(cpu.regs[Cpu::EAX] == expected[0] && cpu.regs[Cpu::EDX] == expected[1] &&
        cpu.regs[Cpu::R8] == expected[2] && cpu.regs[Cpu::R9] == expected[3], "guest bytes disagree");
  // The original 20cd147 CPU exposes hits and callbacks, but has no miss counter.
#ifdef MUNDO_X_TEST_ORIGINAL_V73
  constexpr auto misses = 0;
#else
  const auto misses = after.resident_read_misses - stats.resident_read_misses;
#endif
  return {after.resident_read_hits - stats.resident_read_hits, misses,
          after.ram_read_callbacks - stats.ram_read_callbacks,
          after.steps - stats.steps, static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count())};
}

#ifndef MUNDO_X_TEST_ORIGINAL_V73
void alternating_pages(Cpu& cpu) {
  constexpr auto origin = code + 0x100;
  constexpr std::uint8_t alternating[] = {
      0x48,0x8b,0x06,              // MOV RAX,[RSI]
      0x48,0x8b,0x17,              // MOV RDX,[RDI]
      0x4c,0x8b,0x46,0x11,         // MOV R8,[RSI+17]
      0x4c,0x8b,0x4f,0x1d,         // MOV R9,[RDI+29]
      0x83,0xe9,0x01,0x75,0xed};   // SUB ECX,1; JNZ
  cpu.memory.write_block(origin, alternating, sizeof(alternating));
  constexpr auto iterations = 8U;
  for (unsigned attempt = 0; attempt < 8; ++attempt) {
    prepare(cpu, 3, iterations);
    cpu.eip = origin;
    cpu.regs[Cpu::EDI] = linear + page_bytes + 31;
    const auto before = cpu.ether_arm64_stats();
    if (!cpu.try_ether_arm64_block(6 * iterations)) continue;
    const auto after = cpu.ether_arm64_stats();
    check(after.ram_read_callbacks - before.ram_read_callbacks == 2 &&
          after.resident_read_hits - before.resident_read_hits == 4 * iterations - 2,
          "alternating warm tags missed a previously resolved page");
    check(cpu.regs[Cpu::EAX] == cpu.read64(first + 3) && cpu.regs[Cpu::EDX] == cpu.read64(next + 31) &&
          cpu.regs[Cpu::R8] == cpu.read64(first + 3 + 17) && cpu.regs[Cpu::R9] == cpu.read64(next + 31 + 29),
          "wrong coefficient or basis offset with alternating pages");
    return;
  }
  throw std::runtime_error("alternating-page JIT warm-up failed");
}

void expect_fallback(Cpu& cpu, unsigned offset) {
  prepare(cpu, offset, 1);
  const auto stats = cpu.ether_arm64_stats();
  const auto regs = cpu.regs;
  check(cpu.try_ether_arm64_block(instructions_per_round) == 0 && cpu.eip == code && cpu.regs == regs &&
        cpu.ether_arm64_stats().ram_read_callbacks > stats.ram_read_callbacks &&
        cpu.ether_arm64_stats().resident_read_hits == stats.resident_read_hits,
        "guard did not defer the rejected operand to the interpreter");
}

void input_guards(PcMachine& machine) {
  auto& cpu = machine.cpu;
  constexpr unsigned offset = 13;
  check(cpu.memory.try_copy_compact_page(first, next) &&
        cpu.memory.resident_read_view(first, page_bytes).bytes == cpu.memory.resident_read_view(next, page_bytes).bytes,
        "could not create a shared coefficient page");
  const auto original = cpu.read64(next + offset);
  cpu.write64(first + offset, 0xdeadcafe11223344ULL);
  check(run(machine, first, offset, 16).hits > 0 && cpu.regs[Cpu::EAX] == 0xdeadcafe11223344ULL,
        "stale data after write");
  check(cpu.read64(next + offset) == original && cpu.memory.resident_read_view(first, page_bytes).bytes !=
        cpu.memory.resident_read_view(next, page_bytes).bytes, "write did not detach COW backing");
  cpu.write64(data_table, second | ready);
  check(run(machine, second, offset, 16).hits > 0 && cpu.regs[Cpu::EAX] != 0xdeadcafe11223344ULL,
        "stale data after PTE replacement");
  prepare(cpu, offset, 8);
  Cpu::EtherLoopWork work;
  check(cpu.prepare_parallel_ether_arm64_resident_block(48, work), "resident-only worker prepare failed");
  auto hits = cpu.ether_arm64_stats().resident_read_hits;
  work.run();
  check(cpu.retire_ether_arm64_loop(work) == 48 && cpu.ether_arm64_stats().resident_read_hits > hits &&
        cpu.regs[Cpu::EAX] == cpu.read64(second + offset), "worker could not retire a seeded resident read");
  prepare(cpu, offset, 8);
  check(cpu.prepare_parallel_ether_arm64_resident_block(48, work), "resident-only worker re-prepare failed");
  const auto saved = cpu.regs;
  work.run();
  cpu.write64(data_table, first | ready);
  check(cpu.retire_ether_arm64_loop(work) == 0 && cpu.regs == saved, "worker published a remapped result");

  // A speculative walk must leave the A-bit update for the architectural load.
  cpu.write64(data_table, (second | ready) & ~0x20ULL);
  expect_fallback(cpu, offset);
  check((cpu.read64(data_table) & 0x20) == 0, "speculation changed the accessed bit");
  check(cpu.step() == cosmic_pc::StepResult::Executed && cpu.regs[Cpu::EAX] == cpu.read64(second + offset) &&
        (cpu.read64(data_table) & 0x20), "architectural load failed to set accessed bit");

  expect_fallback(cpu, page_bytes - 3);
  std::uint64_t crossing = 0;
  for (unsigned i = 0; i < 8; ++i)
    crossing |= std::uint64_t(cpu.read8(i < 3 ? second + page_bytes - 3 + i : next + i - 3)) << (8 * i);
  check(cpu.step() == cosmic_pc::StepResult::Executed && cpu.regs[Cpu::EAX] == crossing,
        "cross-page read lost the second translation");

  unsigned device_reads = 0;
  const auto device = second + offset;
  cpu.mmio_claim_hook = [=](auto address) { return address >= device && address < device + 8; };
  cpu.mmio_range_claim_hook = [=](auto start, auto count) {
    return start < device + 8 && (start >= device || device - start < count);
  };
  cpu.mmio_read_hook = [&](auto address) -> std::optional<std::uint8_t> {
    if (address < device || address >= device + 8) return std::nullopt;
    ++device_reads;
    return 0xc0 + static_cast<std::uint8_t>(address - device);
  };
  expect_fallback(cpu, offset);
  check(device_reads == 0 && cpu.step() == cosmic_pc::StepResult::Executed && device_reads == 8 &&
        cpu.regs[Cpu::EAX] == 0xc7c6c5c4c3c2c1c0ULL, "MMIO speculative read or missing device callback");
  cpu.mmio_claim_hook = {};
  cpu.mmio_range_claim_hook = {};
  cpu.mmio_read_hook = {};

  // Warm a user-readable leaf at CPL3, then revoke user access at that leaf.
  for (auto entry : {0x1000U, 0x2000U, 0x3000U, 0x3008U, static_cast<unsigned>(data_table)})
    cpu.write64(entry, cpu.read64(entry) | 4);
  cpu.segments[Cpu::CS] |= 3;
  unsigned retired = 0;
  for (int attempt = 0; attempt < 8 && !retired; ++attempt) {
    prepare(cpu, offset, 1);
    retired = cpu.try_ether_arm64_block(instructions_per_round);
  }
  check(cpu.cpl() == 3 && retired == instructions_per_round, "user read failed with U/S enabled");
  cpu.write64(data_table, second | ready);
  expect_fallback(cpu, offset);
}

void compare_paths(PcMachine& machine) {
  auto& cpu = machine.cpu;
  constexpr unsigned offset = 13;
  std::array<std::array<std::uint64_t, 5>, 2> times{};
  Measurement last[2]{};
  for (unsigned pass = 0; pass < times[0].size(); ++pass) {
    for (unsigned order = 0; order < 2; ++order) {
      const bool direct = (pass + order) % 2;
      cpu.enable_ether_arm64_resident_reads(direct);
      run(machine, first, offset, 32);  // Warm the selected translation before timing.
      const auto m = run(machine, first, offset, rounds);
      check(m.steps == instructions_per_round * rounds && m.hits + m.callbacks == rounds * 4,
            "measurement missed the native load path");
      times[direct][pass] = m.ns;
      last[direct] = m;
    }
  }
  for (auto& sample : times) std::sort(sample.begin(), sample.end());
  for (unsigned i = 0; i < 2; ++i)
    std::cout << "seeded_jit mode=" << (i ? "resident" : "general") << " widths=1,2,4,8 offset=" << offset
              << " rounds=" << rounds << " native_steps=" << last[i].steps << " hits=" << last[i].hits
              << " misses=" << last[i].misses << " callbacks=" << last[i].callbacks
              << " median_ns=" << times[i][2] << std::endl;
  check(last[0].hits == 0 && last[1].hits > 0 && last[1].callbacks < last[0].callbacks,
        "resident path failed to remove callbacks");
  cpu.enable_ether_arm64_resident_reads(true);
}
#endif
}  // namespace

int main() {
  if (!Cpu::ether_arm64_host()) return 77;
  try {
    PcMachine machine(64ULL << 30);
    auto& cpu = machine.cpu;
    cpu.memory.configure_seeded_field(0x9732504ab21f98ULL, 1U << 20, true);
    machine.boot_long_mode_demo();
    machine.run(4000);
    check(cpu.is_long_mode() && cpu.halted && !cpu.fault && cpu.memory.field_writes(),
          "could not initialize the long-mode seeded machine");
    cpu.enable_page_translation_cache();
    cpu.enable_ether_arm64_blocks(true);
    machine.enable_boot_acceleration();
    cpu.memory.write_block(code, loop, sizeof(loop));
    cpu.write64(0x3008, data_table | ready);
    cpu.write64(data_table, first | ready);
    cpu.write64(data_table + 8, next | ready);
    fill_page(cpu, first, 127);
    fill_page(cpu, second, 523);
    fill_page(cpu, next, 811);
#ifdef MUNDO_X_TEST_ORIGINAL_V73
    run(machine, first, 13, 32);
    const auto original = run(machine, first, 13, rounds);
    check(original.steps == instructions_per_round * rounds && original.hits == 0 &&
          original.callbacks == 4 * rounds, "unexpected original-v73 JIT read profile");
    std::cout << "seeded_jit mode=original_v73 widths=1,2,4,8 offset=13 rounds=" << rounds
              << " native_steps=" << original.steps << " hits=" << original.hits
              << " callbacks=" << original.callbacks << '\n';
#else
    compare_paths(machine);
    alternating_pages(cpu);
    input_guards(machine);
    std::cout << "seeded_jit_guards PASS cow=1 write=1 remap=1 resident_worker=1 reject_stale_worker=1"
                 " accessed=1 cross_page=1 mmio=1 user_permission=1 alternating_pages=1\n";
#endif
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "seeded_jit FAIL " << e.what() << '\n';
    return 1;
  }
}
