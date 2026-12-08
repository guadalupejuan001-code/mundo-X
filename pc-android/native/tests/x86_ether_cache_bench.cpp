#include <pc_machine.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <vector>

// Compile this identical harness against each source tree using its include
// directories. Every basic block has two instructions and a distinct RIP:
// ADD EAX,1; JMP next. There is no repeated-loop/state-vector shortcut.
namespace {
using cosmic_pc::Cpu;
using cosmic_pc::PcMachine;
using cosmic_pc::StepResult;
constexpr std::uint64_t kCode = 0x40000;
constexpr unsigned kStride = 16;

void require(bool condition, const char* reason) {
  if (!condition) throw std::runtime_error(reason);
}
unsigned argument(const char* text, unsigned maximum) {
  char* end = nullptr;
  const auto value = std::strtoul(text, &end, 10);
  require(end && !*end && value && value <= maximum, "invalid benchmark argument");
  return static_cast<unsigned>(value);
}

struct Round {
  std::uint64_t interpreted = 0, native = 0, elapsed_ns = 0;
};

void run(unsigned blocks, unsigned rounds) {
  require(Cpu::ether_arm64_host(), "benchmark requires actual AArch64 native JIT execution");
  PcMachine machine;
  machine.boot_long_mode_demo();
  machine.run(4000);
  auto& cpu = machine.cpu;
  require(cpu.is_long_mode() && cpu.halted && !cpu.fault, "long-mode fixture failed");
  cpu.halted = false;
  cpu.eip = kCode;
  cpu.regs[Cpu::ESP] = 0x19000;
  cpu.regs[Cpu::EAX] = 0;
  cpu.eflags = 2;
  cpu.enable_page_translation_cache();
  cpu.enable_ether_arm64_blocks();
  require(cpu.ether_arm64_blocks_enabled(), "native translator unavailable");

  std::vector<std::uint8_t> code(blocks * kStride, 0x90);
  for (unsigned i = 0; i < blocks; ++i) {
    const auto offset = i * kStride;
    code[offset] = 0x83;
    code[offset + 1] = 0xc0;
    code[offset + 2] = 0x01; // ADD EAX,1.
    code[offset + 3] = 0xe9;
    const auto target = kCode + ((i + 1) % blocks) * kStride;
    const auto displacement = static_cast<std::uint32_t>(target - (kCode + offset + 8));
    for (unsigned byte = 0; byte < 4; ++byte)
      code[offset + 4 + byte] = static_cast<std::uint8_t>(displacement >> (8 * byte));
  }
  cpu.memory.write_block(kCode, code.data(), code.size());
  auto expected_registers = cpu.regs;
  const auto before = cpu.ether_arm64_stats();
  const auto instructions_before = cpu.instructions;
  std::uint64_t interpreted = 0, native = 0, dispatches = 0;
  std::vector<Round> measurements;
  measurements.reserve(rounds);
  const auto start = std::chrono::steady_clock::now();
  for (unsigned round = 0; round < rounds; ++round) {
    Round sample;
    const auto round_start = std::chrono::steady_clock::now();
    for (unsigned completed = 0; completed < blocks * 2;) {
      const auto remaining = blocks * 2 - completed;
      const auto budget = std::min(64U, remaining);
      const auto old_steps = cpu.instructions;
      ++dispatches;
      const auto retired = cpu.try_ether_arm64_block(budget);
      require(retired <= budget, "native dispatch exceeded its guest budget");
      if (retired) {
        require(cpu.instructions - old_steps == retired, "native step accounting mismatch");
        native += retired;
        sample.native += retired;
        completed += retired;
      } else {
        require(cpu.instructions == old_steps, "failed native dispatch retired guest work");
        require(cpu.step() == StepResult::Executed, "scalar fallback did not execute");
        require(cpu.instructions == old_steps + 1, "scalar step accounting mismatch");
        ++interpreted;
        ++sample.interpreted;
        ++completed;
      }
      require(!cpu.fault && !cpu.halted, "guest stopped during cache benchmark");
    }
    sample.elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - round_start).count();
    require(cpu.eip == kCode, "ring did not return to its first block");
    require(cpu.regs[Cpu::EAX] == std::uint64_t(blocks) * (round + 1), "ADD result diverged");
    measurements.push_back(sample);
  }
  const auto elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - start).count();
  const auto after = cpu.ether_arm64_stats();
  const auto capacity = cpu.ether_arm64_virtual_stats();
  const auto expected_adds = std::uint64_t(blocks) * rounds;
  expected_registers[Cpu::EAX] = expected_adds;
  require(cpu.regs == expected_registers, "unrelated register changed");
  unsigned low = static_cast<unsigned>(expected_adds & 0xff);
  low ^= low >> 4;
  low ^= low >> 2;
  low ^= low >> 1;
  const auto expected_flags = 2U | ((low & 1) ? 0U : Cpu::PF) |
      ((((expected_adds - 1) ^ 1U ^ expected_adds) & 0x10) ? Cpu::AF : 0U);
  require(cpu.eflags == expected_flags, "final architectural EFLAGS diverged");
  require(cpu.instructions - instructions_before == expected_adds * 2, "total guest steps diverged");
  require(native + interpreted == expected_adds * 2, "counted guest steps diverged");
  require(after.steps - before.steps == native, "native metric did not match actual retirement");
  require(after.state_vector_steps == before.state_vector_steps, "unexpected state-vector shortcut");

  std::cout << "{\"status\":\"PASS\",\"execution\":\"aarch64-native-JIT\","
            << "\"workload\":\"ADD-EAX-1-JMP-ring\",\"blocks\":" << blocks
            << ",\"rounds\":" << rounds << ",\"guest_steps\":" << native + interpreted
            << ",\"interpreted_steps\":" << interpreted << ",\"native_steps\":" << native
            << ",\"dispatch_calls\":" << dispatches << ",\"translated_blocks\":" << after.translated - before.translated
            << ",\"compiled_evictions\":" << after.compiled_evictions - before.compiled_evictions
            << ",\"native_compile_ns\":" << after.native_compile_ns - before.native_compile_ns
            << ",\"elapsed_ns\":" << elapsed_ns
            << ",\"translated_block_capacity\":" << capacity.translated_block_capacity
            << ",\"allocated_sets\":" << capacity.allocated_sets
            << ",\"cache_metadata_bytes\":" << capacity.cache_metadata_bytes
            << ",\"final_rax\":" << cpu.regs[Cpu::EAX] << ",\"final_rip\":" << cpu.eip
            << ",\"final_eflags\":" << cpu.eflags
            << ",\"exact_registers\":true,\"exact_steps\":true,\"exact_flags\":true,\"per_round\":[";
  for (unsigned i = 0; i < measurements.size(); ++i) {
    if (i) std::cout << ',';
    const auto& value = measurements[i];
    std::cout << "{\"round\":" << i + 1 << ",\"interpreted_steps\":" << value.interpreted
              << ",\"native_steps\":" << value.native << ",\"elapsed_ns\":" << value.elapsed_ns << '}';
  }
  std::cout << "]}\n";
}
}  // namespace

int main(int argc, char** argv) {
  try {
    run(argc > 1 ? argument(argv[1], 32768) : 4096,
        argc > 2 ? argument(argv[2], 32) : 12);
  } catch (const std::exception& error) {
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
  }
}
