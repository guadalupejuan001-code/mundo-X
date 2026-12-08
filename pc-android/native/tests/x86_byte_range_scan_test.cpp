#include "../pc_machine.hpp"

#include <array>
#include <iostream>
#include <random>
#include <stdexcept>
#include <vector>

namespace {

using cosmic_pc::Cpu;
using cosmic_pc::PcMachine;
using cosmic_pc::StepResult;

constexpr std::uint64_t code = 0xa000, data = 0x18000;
constexpr std::array<std::uint8_t, 18> guest_code{
    0x80,0x38,0x11, 0x0f,0x83,0x30,0x02,0,0, 0xff,0xc1,
    0x48,0xff,0xc0, 0x3b,0xce, 0x72,0xee};
constexpr unsigned steps_per_byte = 6;
constexpr std::uint64_t reject_ip = code + 9 + 0x230;

void require(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

void step(Cpu& cpu, unsigned steps) {
  for (unsigned i = 0; i < steps; ++i)
    require(cpu.step() == StepResult::Executed, "scalar reference faulted");
}

void setup(PcMachine& machine, const std::vector<std::uint8_t>& bytes, unsigned offset,
           unsigned index, bool seeded) {
  auto& cpu = machine.cpu;
  if (seeded) cpu.memory.configure_seeded_field(0, data, true);
  machine.boot_long_mode_demo();
  machine.run(4000);
  require(cpu.is_long_mode() && cpu.halted && !cpu.fault, "fixture boot");
  cpu.enable_page_translation_cache();
  cpu.memory.write_block(code, guest_code.data(), guest_code.size());
  cpu.memory.write_block(data + offset, bytes.data(), bytes.size());
  cpu.eip = code;
  cpu.regs[Cpu::EAX] = data + offset;
  cpu.regs[Cpu::ECX] = 0xfedcba9800000000ULL | index;
  cpu.regs[Cpu::ESI] = 0x1122334400000000ULL | (index + bytes.size());
  cpu.eflags = 2 | Cpu::DF | Cpu::CF | Cpu::OF;
  cpu.halted = false;
  step(cpu, steps_per_byte);
  require(cpu.eip == code && cpu.scan_loop_batch_candidate(), "taken byte validation backedge");
}

void compare(Cpu& scalar, Cpu& batch) {
  scalar.materialize_ether_flags();
  batch.materialize_ether_flags();
  require(scalar.regs == batch.regs, "register mismatch");
  require(scalar.eflags == batch.eflags, "flags mismatch");
  require(scalar.eip == batch.eip && scalar.instructions == batch.instructions &&
          scalar.clock_cycles() == batch.clock_cycles(), "RIP/retirement mismatch");
  require(scalar.last_decoded_bytes() == batch.last_decoded_bytes() &&
          scalar.scan_loop_batch_candidate() == batch.scan_loop_batch_candidate(), "decoder mismatch");
}

} // namespace

int main() {
  try {
    std::mt19937 rng(0x713ce);
    std::uint64_t direct_neon_bytes = 0, equality_neon_bytes = 0;
    unsigned direct_cases = 0;
    std::array<std::uint8_t, 531> direct{};
    std::array<std::uint8_t, 531> basis{}, encoded{};
    for (auto& byte : basis) byte = static_cast<std::uint8_t>(rng());
    for (unsigned offset : {0U, 1U, 15U, 17U})
      for (unsigned length : {0U, 1U, 15U, 16U, 17U, 32U, 496U})
        for (unsigned mismatch = 0; mismatch <= length; ++mismatch) {
          std::fill(direct.begin(), direct.end(), std::uint8_t(0x10));
          if (mismatch < length) direct[offset + mismatch] = mismatch % 2 ? 0x11 : 0xff;
          const auto prefix = cosmic_pc::byte_range_scan::below(direct.data() + offset, length, 0x11);
          require(prefix.bytes == mismatch && prefix.neon_bytes <= prefix.bytes, "prefix comparison mismatch");
          direct_neon_bytes += prefix.neon_bytes;
          // Compare raw and encoded spans with the same unaligned first hit.
          if (mismatch < length) direct[offset + mismatch] = 0xe8;
          if (mismatch + 1 < length) direct[offset + mismatch + 1] = 0xe8;
          for (unsigned i = offset; i < offset + length; ++i) encoded[i] = direct[i] ^ basis[i];
          const auto plain = cosmic_pc::byte_range_scan::equal(direct.data() + offset, length, 0xe8);
          const auto masked = cosmic_pc::byte_range_scan::equal(encoded.data() + offset, length, 0xe8,
                                                                basis.data() + offset);
          require(plain.bytes == mismatch && masked.bytes == mismatch &&
                  masked.neon_bytes == plain.neon_bytes && masked.neon_bytes <= length,
                  "first match differs between raw and coefficient spans");
          equality_neon_bytes += masked.neon_bytes;
          ++direct_cases;
        }
#if defined(__aarch64__) && defined(__ARM_NEON)
    require(direct_neon_bytes > 0, "NEON range scan not exercised");
    require(equality_neon_bytes > 0, "NEON equality scan not exercised");
#endif

    unsigned cpu_cases = 0;
    for (bool seeded : {false, true})
      for (unsigned offset : {0U, 3U, 4089U})
        for (unsigned rejected_at : {1U, 2U, 3U, 16U, 32U, 381U})
          for (unsigned grant : {11U, 12U, 63U, 10240U}) {
            PcMachine scalar(4U << 20), batch(4U << 20);
            std::vector<std::uint8_t> input(381);
            for (auto& byte : input) byte = std::uint8_t(rng() % 17U);
            if (rejected_at < input.size()) input[rejected_at] = 0x11;
            // Matches the captured order of magnitude and tests arbitrary ECX.
            setup(scalar, input, offset, 115, seeded);
            setup(batch, input, offset, 115, seeded);
            const auto room = 4096U - ((offset + 1) % 4096U);
            const auto available = std::min({grant / steps_per_byte, rejected_at - 1, room});
            const auto retired = batch.cpu.try_scan_loop_batch(grant);
            require(retired == (available < 2 ? 0 : available * steps_per_byte), "grant/guard violated");
            require(batch.cpu.byte_range_scan_steps() == retired, "scan telemetry mismatch");
            require(batch.cpu.scan_loop_iterations() == retired / steps_per_byte,
                    "scan iteration telemetry differs from retired rounds");
            step(scalar.cpu, retired);
            compare(scalar.cpu, batch.cpu);
            if (rejected_at < input.size() && available == rejected_at - 1 && retired) {
              step(scalar.cpu, 2);
              step(batch.cpu, 2);
              compare(scalar.cpu, batch.cpu);
              require(batch.cpu.eip == reject_ip, "invalid byte skipped guest rejection branch");
            }
            ++cpu_cases;
          }

    {
      PcMachine machine(4U << 20);
      setup(machine, std::vector<std::uint8_t>(400, 15), 0, 0, false);
      auto& cpu = machine.cpu;
      const auto original_regs = cpu.regs;
      const auto original_rip = cpu.eip;
      const auto original_flags = cpu.eflags;
      const auto original_steps = cpu.instructions;
      cpu.memory.write_byte(code + 2, 0x12);
      require(cpu.try_scan_loop_batch(2400) == 0, "changed comparison accepted");
      cpu.memory.write_byte(code + 2, guest_code[2]);
      cpu.mmio_claim_hook = [](std::uint64_t address) { return address == data + 3; };
      cpu.mmio_range_claim_hook = [](std::uint64_t address, std::size_t size) {
        return address <= data + 3 && data + 3 - address < size;
      };
      require(cpu.try_scan_loop_batch(2400) == 0, "MMIO input accepted");
      cpu.mmio_claim_hook = {};
      cpu.mmio_range_claim_hook = {};
      cpu.step_trace_hook = [](const Cpu::StepTrace&) {};
      require(cpu.try_scan_loop_batch(2400) == 0, "tracing skipped scalar events");
      cpu.step_trace_hook = {};
      cpu.eflags |= 0x10000U;
      require(cpu.try_scan_loop_batch(2400) == 0, "resume flag skipped scalar execution");
      cpu.eflags = original_flags;
      require(cpu.regs == original_regs && cpu.eip == original_rip && cpu.eflags == original_flags &&
              cpu.instructions == original_steps, "rejection changed architecture");
    }

    {
      PcMachine scalar(4U << 20), batch(4U << 20);
      std::vector<std::uint8_t> input(381, 15);
      setup(scalar, input, 0, 115, false);
      setup(batch, input, 0, 115, false);
      unsigned device_steps = 0, device_grants = 0;
      constexpr unsigned device_budget = 186;
      batch.device_step_hook = [&] { ++device_steps; };
      batch.device_batch_limit_hook = [&] (unsigned budget) { return std::min(budget, device_budget); };
      batch.device_batch_advance_hook = [&](unsigned steps) {
        require(steps < device_budget, "dispatch exceeded interrupt/device window");
        device_steps += steps;
        ++device_grants;
      };
      batch.enable_boot_acceleration();
      batch.cpu.enable_ether_arm64_blocks();
      constexpr unsigned run_steps = 380 * steps_per_byte;
      batch.run(run_steps);
      step(scalar.cpu, run_steps);
      compare(scalar.cpu, batch.cpu);
      require(device_grants > 0 && device_steps == run_steps &&
              batch.cpu.byte_range_scan_steps() == run_steps,
              "dispatcher did not preserve device grants/architectural steps");
      std::cout << "dispatch_steps=" << batch.cpu.byte_range_scan_steps()
                << " dispatch_neon_bytes=" << batch.cpu.byte_range_scan_neon_bytes() << ' ';
    }
    std::cout << "X86_BYTE_RANGE_SCAN_PASS cpu_cases=" << cpu_cases << " direct_cases=" << direct_cases
              << " direct_neon_bytes=" << direct_neon_bytes
              << " equality_neon_bytes=" << equality_neon_bytes << '\n';
  } catch (const std::exception& error) {
    std::cerr << "X86_BYTE_RANGE_SCAN_FAIL " << error.what() << '\n';
    return 1;
  }
}
