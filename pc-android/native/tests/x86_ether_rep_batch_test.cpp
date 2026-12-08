#include "../long_mode_guest.hpp"
#include "../x86_cpu.hpp"
#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

using cosmic_pc::Cpu;
using cosmic_pc::FaultCode;
using cosmic_pc::MemoryFabric;
using cosmic_pc::StepResult;

namespace {

void require(bool result, const char* reason) {
  if (!result) throw std::runtime_error(reason);
}

void emit(Cpu& cpu, std::uint64_t address, std::initializer_list<std::uint8_t> code) {
  cpu.memory.write_block(address, code.begin(), code.size());
}

void expect_step(Cpu& cpu) {
  if (cpu.step() != StepResult::Executed)
    throw std::runtime_error(cpu.fault ? cpu.fault->describe() : "expected executing guest");
}

void copy_fixture(Cpu& cpu, bool backward) {
  cpu.reset(0, 0x7c00);
  emit(cpu, 0x7c00, {0xf3,0xa5,0xf4});
  for (unsigned i = 0; i < 160; ++i) cpu.write8(0x2fe0 + i, std::uint8_t(i * 11));
  cpu.regs[Cpu::ESI] = 0x100002fe0 + (backward ? 158 : 0);
  cpu.regs[Cpu::EDI] = 0x200004fe4 + (backward ? 158 : 0);
  cpu.regs[Cpu::ECX] = 0x300000050;
  cpu.set_flag(Cpu::DF, backward);
  cpu.set_flag(Cpu::CF, true);
}

unsigned run_rep(Cpu& cpu, unsigned slice) {
  unsigned batches = 0;
  for (;;) {
    if (const auto count = cpu.try_rep_batch(slice)) {
      require(count <= slice && cpu.last_rep_batch_bytes() >= count, "batch budget/accounting");
      ++batches;
      continue;
    }
    const auto result = cpu.step();
    if (result == StepResult::Halted) return batches;
    if (result == StepResult::Faulted) throw std::runtime_error(cpu.fault->describe());
  }
}

void real_copy() {
  for (const bool backward : {false, true}) {
    Cpu scalar, batched;
    copy_fixture(scalar, backward);
    copy_fixture(batched, backward);
    expect_step(batched);
    require(batched.rep_batch_candidate() && batched.last_decoded_bytes().size() == 2,
            "ordinary REP must seed the batch");
    const auto first = batched.try_rep_batch(7);
    require(first == 7 && batched.instructions == 8 && batched.eip == 0x7c00 &&
            batched.reg16(Cpu::ECX) == 72 && batched.last_rep_batch_bytes() == 14,
            "partial REP must preserve restart IP and count exact steps");
    require(run_rep(batched, 31) > 0, "copy must use more than one page-local batch");
    run_rep(scalar, 1);
    require(scalar.instructions == batched.instructions && scalar.regs == batched.regs &&
            scalar.eflags == batched.eflags && scalar.eip == batched.eip &&
            scalar.memory.allocated_pages() == batched.memory.allocated_pages(), "real copy state mismatch");
    for (unsigned i = 0; i < 160; ++i)
      require(batched.read8(0x4fe4 + i) == scalar.read8(0x4fe4 + i), "real copy bytes mismatch");
  }
}

void overlap_in_safe_direction() {
  constexpr unsigned elements = 128, width = 2, gap = 13;
  constexpr std::uint64_t address = 0x2800;
  for (const bool backward : {false, true}) {
    Cpu scalar, batched;
    std::array<std::uint8_t, elements * width + gap + 2> initial;
    for (unsigned i = 0; i < initial.size(); ++i) initial[i] = std::uint8_t(i * 37U + 11);
    for (auto* cpu : {&scalar, &batched}) {
      cpu->reset(0, 0x7c00);
      emit(*cpu, 0x7c00, {0xf3,0xa5,0xf4});
      cpu->memory.write_block(address - 1, initial.data(), initial.size());
      const auto start = address + (backward ? (elements - 1) * width : 0);
      cpu->regs[Cpu::ESI] = start + (backward ? 0 : gap);
      cpu->regs[Cpu::EDI] = start + (backward ? gap : 0);
      cpu->regs[Cpu::ECX] = elements;
      cpu->set_flag(Cpu::DF, backward);
      expect_step(*cpu);
    }
    require(batched.try_rep_batch(32) == 32 && batched.last_rep_batch_bytes() == 64 &&
            batched.overlapping_rep_copy_bytes() == 64 && batched.eip == 0x7c00,
            "the safe overlapping transfer did not retire precisely 512 bits");
    require(run_rep(batched, elements) == 1 && !run_rep(scalar, 1), "overlap did not finish");
    auto actual = initial, expected = initial;
    batched.memory.read_block(address - 1, actual.data(), actual.size());
    scalar.memory.read_block(address - 1, expected.data(), expected.size());
    require(actual == expected && actual.front() == initial.front() && actual.back() == initial.back() &&
            batched.overlapping_rep_copy_bytes() == (elements - 1) * width &&
            scalar.instructions == batched.instructions && scalar.regs == batched.regs &&
            scalar.eflags == batched.eflags && scalar.eip == batched.eip,
            "overlapping blocks changed the guest's sequential copy result");
  }
  std::cout << "ETHER_OVERLAP_COPY_PASS bytes=64 directions=2 steps=1\n";
}

void restart_and_fallback() {
  Cpu cpu(2 * 1024 * 1024, 2 * MemoryFabric::kPageSize);
  cpu.reset(0, 0x1000);
  emit(cpu, 0x1000, {0xf3,0xaa,0xf4});
  cpu.regs[Cpu::EAX] = 0x27;
  cpu.regs[Cpu::ECX] = 12;
  cpu.regs[Cpu::EDI] = 0x8ffa;
  expect_step(cpu);
  require(cpu.try_rep_batch(12) == 5 && cpu.reg16(Cpu::ECX) == 6 && cpu.reg16(Cpu::EDI) == 0x9000,
          "batch must stop before the next destination page");
  require(cpu.try_rep_batch(12) == 0 && !cpu.fault && cpu.instructions == 6 && cpu.read8(0x9000) == 0,
          "batch must leave a failed allocation to the scalar instruction");
  require(cpu.step() == StepResult::Faulted && cpu.fault->code == FaultCode::MemoryBudget &&
          cpu.eip == 0x1000 && cpu.reg16(Cpu::ECX) == 6 && cpu.read8(0x8fff) == 0x27,
          "fault must preserve previously completed elements");

  Cpu guarded;
  copy_fixture(guarded, false);
  expect_step(guarded);
  const auto before = guarded.instructions;
  guarded.memory[0x7c01] = 0x90;
  require(guarded.try_rep_batch(31) == 0 && guarded.instructions == before,
          "changed guest code must bypass the decoded batch");
  guarded.memory[0x7c01] = 0xa5;
  guarded.regs[Cpu::EDI] = 0x7c00;
  require(guarded.try_rep_batch(31) == 0, "destination overlaps executing code");
  guarded.regs[Cpu::EDI] = guarded.regs[Cpu::ESI] + 4;
  require(guarded.try_rep_batch(31) == 0, "overlapping copy must retain sequential semantics");
  guarded.regs[Cpu::EDI] = 0x5000;
  guarded.memory.attach_window(0x5010, 4, [](std::uint64_t) { return std::uint8_t{0}; },
                               [](std::uint64_t, std::uint8_t) {});
  require(guarded.try_rep_batch(31) == 0, "Ether window must keep exact callbacks");
  guarded.regs[Cpu::EDI] = 0x5100;
  guarded.mmio_claim_hook = [](std::uint64_t addr) { return addr == 0x5110; };
  require(guarded.try_rep_batch(31) == 0, "legacy MMIO needs an authoritative span check");
  guarded.mmio_range_claim_hook = [](std::uint64_t addr, std::size_t bytes) {
    return addr <= 0x5110 && 0x5110 - addr < bytes;
  };
  require(guarded.try_rep_batch(31) == 0, "MMIO in the middle of a span must reject batch");
  guarded.regs[Cpu::EDI] = 0x5200;
  guarded.step_trace_hook = [](const auto&) {};
  require(guarded.try_rep_batch(31) == 0, "precise trace must use scalar steps");
  guarded.step_trace_hook = {};
  require(guarded.try_rep_batch(31) == 15, "guarded ordinary RAM must permit bounded batching");
}

void a20_alias() {
  Cpu cpu;
  cpu.reset(0, 0x7c00);
  cpu.segments[Cpu::ES] = 0xffff;
  emit(cpu, 0x7c00, {0xf3,0xaa,0xf4});
  cpu.regs[Cpu::EAX] = 0xde;
  cpu.regs[Cpu::ECX] = 20;
  cpu.regs[Cpu::EDI] = 8;
  expect_step(cpu);
  require(cpu.try_rep_batch(20) == 7 && cpu.reg16(Cpu::EDI) == 16,
          "A20 wrap must bound the batch");
  require(cpu.try_rep_batch(20) == 12 && cpu.eip == 0x7c02 && cpu.read8(0) == 0xde &&
          cpu.memory.read_byte(0x100000) == 0, "A20 wrap must write the low alias only");
}

void irq_checkpoint() {
  Cpu cpu;
  copy_fixture(cpu, false);
  emit(cpu, 0x1800, {0xcf}); // IRET to the interrupted REP.
  cpu.write16(0x20 * 4, 0x1800);
  cpu.regs[Cpu::ESP] = 0x7a00;
  cpu.set_flag(Cpu::IF, true);
  expect_step(cpu);
  require(cpu.try_rep_batch(5) == 5, "fixture must batch exactly to the IRQ boundary");
  const auto indices = cpu.regs;
  require(cpu.raise_external_irq(0x20) && cpu.eip == 0x1800 && cpu.read16(0x79fa) == 0x7c00,
          "external IRQ must stack REP restart IP after counted elements");
  expect_step(cpu);
  require(cpu.eip == 0x7c00 && cpu.regs == indices && cpu.flag(Cpu::IF),
          "IRET must restore partially consumed REP registers and IP");
  require(cpu.try_rep_batch(12) == 0, "IRET must invalidate the preceding decode seed");
  expect_step(cpu);
  require(cpu.try_rep_batch(6) == 6, "REP may batch again after restart decodes");
  cpu.cr0 |= 0x80000000U;
  require(cpu.try_rep_batch(8) == 0, "paging must retain precise scalar page walk");
}

void protected_fixture(Cpu& cpu) {
  const auto disk = cosmic_pc::long_mode_boot_disk();
  cpu.reset();
  cpu.memory.write_block(0x7c00, disk.data(), disk.size());
  cpu.interrupt_hook = [](Cpu& c, std::uint8_t number) {
    if (number != 0x15 || c.reg16(Cpu::EAX) != 0x2401) return false;
    c.a20_enabled = true;
    c.set_reg8(4, 0);
    c.set_flag(Cpu::CF, false);
    return true;
  };
  while (std::string_view(cpu.mode_name()) != "protected32" || cpu.segments[Cpu::SS] != 0x10)
    expect_step(cpu);
  emit(cpu, 0x8000, {0xf3,0xab,0xf3,0xa5,0x0f,0x31,0xf4});
  cpu.eip = 0x8000;
}

void copy_under_pressure() {
  constexpr auto page = MemoryFabric::kPageSize;
  constexpr std::uint32_t from = 0x32000, to = 0x11c1c000;
  constexpr std::uint32_t count = 3 * page / sizeof(std::uint32_t);
  constexpr std::array<std::uint8_t, 8> pattern{0x11, 0x22, 0x44, 0x66, 0x31, 0x86, 0x37, 0xeb};

  Cpu cpu(300 * 1024 * 1024, 4 * page + 3 * pattern.size());
  protected_fixture(cpu);
  cpu.eip = 0x8002;
  require(cpu.memory.allocated_pages() == 2, "fixture code must occupy two dense pages");
  std::array<std::uint8_t, page> source;
  for (std::size_t i = 0; i < source.size(); ++i) source[i] = pattern[i % pattern.size()];
  // The first page is backed densely, the second is an exact pattern, and
  // the third stays implicit zero. Give the scalar seed one dense page.
  cpu.memory.write_block(from, source.data(), source.size());
  cpu.memory.write_block(from + page, source.data(), source.size());
  require(cpu.memory.compact_repeating_page(from + page), "fixture compact source page");
  cpu.regs[Cpu::ESI] = from;
  cpu.regs[Cpu::EDI] = to;
  cpu.regs[Cpu::ECX] = count;
  expect_step(cpu);
  require(cpu.memory.budget_bytes() - cpu.memory.allocated_bytes() == 2 * pattern.size(),
          "fixture must leave less than one dense page for REP");
  require(cpu.try_rep_batch(count) == page / 4 - 1 && cpu.memory.pattern_pages() == 2,
          "finishing the first copied page must compact its exact bytes");
  // Consume the dense headroom before copying the compact and zero pages.
  cpu.memory.write_byte(0x15000, 1);
  require(cpu.memory.budget_bytes() - cpu.memory.allocated_bytes() == pattern.size(),
          "the next page must fit in its exact pattern backing");
  const auto resident = cpu.memory.allocated_pages();
  require(cpu.try_rep_batch(count) == page / 4 && cpu.memory.pattern_pages() == 3 &&
              cpu.memory.allocated_pages() == resident &&
              cpu.memory.allocated_bytes() == cpu.memory.budget_bytes(),
          "copy of a repeated page must use only its stored pattern");

  require(cpu.try_rep_batch(count) == page / 4 && cpu.regs[Cpu::ECX] == 0 &&
              cpu.eip == 0x8004 && cpu.instructions > count,
          "copy of implicit zero must complete without dense backing");
  std::array<std::uint8_t, page> bytes;
  for (const auto offset : std::array<std::uint64_t, 2>{to, to + page}) {
    cpu.memory.read_block(offset, bytes.data(), bytes.size());
    require(bytes == source, "copied pattern bytes differ");
  }
  cpu.memory.read_block(to + 2 * page, bytes.data(), bytes.size());
  require(bytes == decltype(bytes){}, "copy of implicit zero produced nonzero bytes");

  // Replacing a populated page frees its old backing. Mutating the compact
  // destination afterwards must leave the original bytes independent.
  require(cpu.memory.try_copy_compact_page(from + 2 * page, 0x15000) &&
          cpu.memory.read_byte(0x15000) == 0 && cpu.memory.allocated_pages() == resident - 1,
          "full zero page must replace stale backing");
  cpu.memory.write_byte(to + page + 7, 0x4a);
  require(cpu.read8(from + page + 7) == pattern[7] && cpu.read8(to + page + 7) == 0x4a,
          "copied page writes must not alias the source");
}

void fill_under_pressure() {
  constexpr auto page = MemoryFabric::kPageSize;
  constexpr std::uint32_t address = 0x12000000, word = 0xc3065ad8;
  Cpu cpu(300 * 1024 * 1024, 3 * page + 2 * sizeof(std::uint64_t));
  protected_fixture(cpu);
  cpu.regs[Cpu::EAX] = word;
  cpu.regs[Cpu::ECX] = 2 * page / sizeof(word);
  cpu.regs[Cpu::EDI] = address;
  expect_step(cpu);
  require(cpu.try_rep_batch(page) == page / sizeof(word) - 1 &&
              cpu.memory.pattern_pages() == 1, "REP must compact the first, partially-filled page");
  cpu.memory.write_byte(0x15000, 1); // Consume the space the first dense page will free.
  const auto resident = cpu.memory.allocated_pages();
  require(cpu.memory.budget_bytes() - cpu.memory.allocated_bytes() == sizeof(std::uint64_t) &&
              cpu.try_rep_batch(page) == page / sizeof(word) &&
              cpu.memory.allocated_pages() == resident && cpu.memory.pattern_pages() == 2 &&
              cpu.regs[Cpu::ECX] == 0 && cpu.eip == 0x8002,
          "Full-page STOS must use the available pattern without needing a dense page");
  for (std::size_t i = 0; i < 2 * page; i += sizeof(word))
    require(cpu.read32(address + i) == word, "Full-page STOS changed the repeated bytes");
  std::cout << "PRIME_C04_REP_FILL_PASS page_bytes=" << page
            << " available_payload_bytes=" << sizeof(std::uint64_t) << '\n';
}

void zero_fill_implicit_spans() {
  constexpr auto page = MemoryFabric::kPageSize;
  constexpr std::uint32_t target = 0x30000, code = 0x8000;
  constexpr unsigned elements = 17;
  for (const bool rep : {true, false}) {
    Cpu scalar(2 * 1024 * 1024), batched(2 * 1024 * 1024, 3 * page);
    const unsigned width = rep ? 4 : 1;
    const unsigned steps_per_element = rep ? 1 : 4;
    for (auto* cpu : {&scalar, &batched}) {
      protected_fixture(*cpu);
      if (!rep) emit(*cpu, code, {0xc6,0x02,0x00,0x42,0x83,0xe9,0x01,0x75,0xf7});
      cpu->regs[Cpu::EAX] = 0x100000000ULL;
      cpu->regs[rep ? Cpu::EDI : Cpu::EDX] = target - width;
      cpu->regs[Cpu::ECX] = elements;
      cpu->write8(target - width - 1, 0x5a);
      for (unsigned i = 0; i < steps_per_element; ++i) expect_step(*cpu);
    }
    require(batched.memory.allocated_bytes() == batched.memory.budget_bytes(),
            "fixture must leave no dense room for the implicit zero page");
    batched.memory.enable_code_page_versions(true);
    const auto version = batched.memory.watch_code_page(target);
    const auto steps = (elements - 1) * steps_per_element;
    const auto completed = rep ? batched.try_rep_batch(steps) : batched.try_zero_loop_batch(steps);
    require(completed == steps && batched.memory.allocated_pages() == 3 && version &&
                batched.memory.code_page_version(target) != version,
            "partial zero fill must keep implicit RAM and notify code watches");
    for (unsigned i = 0; i < steps; ++i) expect_step(scalar);
    require(batched.regs == scalar.regs && batched.eip == scalar.eip &&
                batched.instructions == scalar.instructions && batched.eflags == scalar.eflags,
            "partial zero fill changed architectural state");
    require(batched.read8(target - width - 1) == 0x5a, "zero fill changed the preceding byte");
    for (unsigned i = 0; i <= elements * width; ++i)
      require(batched.read8(target - width + i) == scalar.read8(target - width + i),
              "partial zero fill changed guest bytes");
  }
  std::cout << "ETHER_ZERO_FILL_IMPLICIT_PASS rep_stos=1 counted_loop=1 code_watch=1 resident_cap=1\n";
}

void resident_copy() {
  constexpr std::uint64_t from = 0x1101, to = 0x2203;
  constexpr std::array<std::uint8_t, 5> input{0xf5,0x10,0x34,0x77,0x98};
  MemoryFabric memory(0x4000);
  memory.write_block(from, input.data(), input.size());
  require(!memory.try_copy_resident_block(from, to, input.size()) && memory.allocated_pages() == 1,
          "resident copy must leave unallocated destinations to the ordinary path");
  memory.fill(to - 1, 0x5a, input.size() + 2);
  require(memory.try_copy_resident_block(from, to, input.size()), "expected direct resident copy");
  std::array<std::uint8_t, input.size()> output;
  memory.read_block(to, output.data(), output.size());
  require(output == input && memory.read_byte(to - 1) == 0x5a &&
          memory.read_byte(to + input.size()) == 0x5a, "resident copy changed bytes outside the span");
  require(!memory.try_copy_resident_block(from, from + 1, input.size()) &&
          !memory.try_copy_resident_block(from, 0x1ffe, input.size()),
          "overlapping or cross-page blocks must use the regular path");
  memory.attach_window(to + 1, 1, [](std::uint64_t){return std::uint8_t{0};},
                       [](std::uint64_t,std::uint8_t){});
  require(!memory.try_copy_resident_block(from, to, input.size()), "Ether callbacks must remain observable");
}

void copy_to_implicit_pages() {
  constexpr auto page = MemoryFabric::kPageSize;
  constexpr std::uint32_t from = 0x32000, to = 0x11c1c000, copy_ip = 0x8002;
  constexpr auto bytes = 17 * page;
  std::vector<std::uint8_t> input(bytes);
  for (std::size_t i = 0; i < input.size(); ++i) input[i] = std::uint8_t(i ^ (i >> 3) ^ (i >> 7));

  Cpu scalar(300 * 1024 * 1024), batched(300 * 1024 * 1024);
  for (auto* cpu : {&scalar, &batched}) {
    protected_fixture(*cpu);
    cpu->memory.write_block(from, input.data(), input.size());
    cpu->eip = copy_ip;
    cpu->regs[Cpu::ESI] = from;
    cpu->regs[Cpu::EDI] = to;
    cpu->regs[Cpu::ECX] = bytes / sizeof(std::uint32_t);
    cpu->set_flag(Cpu::CF, true);
  }
  batched.memory.enable_code_page_versions(true);
  const auto watch = batched.memory.watch_code_page(to + page);
  expect_step(batched);
  std::uint64_t direct_bytes = 0;
  while (batched.eip == copy_ip) {
    require(batched.try_rep_batch(page / sizeof(std::uint32_t)) > 0, "REP MOVSD batch did not advance");
    direct_bytes += batched.last_rep_direct_page_copy_bytes();
  }
  while (scalar.eip == copy_ip) expect_step(scalar);
  require(direct_bytes == bytes - page && watch &&
              batched.memory.code_page_version(to + page) != watch,
          "Only untouched destination pages may be copied directly, and code watches must be notified");
  require(batched.regs == scalar.regs && batched.eflags == scalar.eflags &&
              batched.eip == scalar.eip && batched.instructions == scalar.instructions,
          "Direct page copies changed the architectural REP MOVSD state");
  std::vector<std::uint8_t> result(bytes);
  batched.memory.read_block(to, result.data(), result.size());
  require(result == input, "Direct REP MOVSD changed guest bytes");
  batched.memory.read_block(from, result.data(), result.size());
  require(result == input, "Direct REP MOVSD changed source bytes");

  MemoryFabric capped(3 * page, page);
  capped.write_block(0, input.data(), page);
  if constexpr (MemoryFabric::kUsesStateRam) {
    require(capped.try_copy_to_implicit_page(0, page) && capped.allocated_bytes() == page &&
                capped.read_byte(page + 1) == input[1],
            "resident Ether must share the implicit destination at the payload budget");
    for (std::size_t i = 0; i < bytes; i += page)
      require(batched.memory.resident_ram_span(from + i, page) ==
                  batched.memory.resident_ram_span(to + i, page),
              "REP MOVSD materialized an unnecessary second field vector");
  } else {
    require(!capped.try_copy_to_implicit_page(0, page) && capped.allocated_pages() == 1 &&
                capped.read_byte(page + 1) == 0,
            "A direct copy must leave existing memory intact when the resident budget is full");
  }
  MemoryFabric mapped(3 * page);
  mapped.write_block(0, input.data(), page);
  mapped.attach_window(page + 1, 1, [](std::uint64_t) { return std::uint8_t{0x7b}; },
                       [](std::uint64_t, std::uint8_t) {});
  require(!mapped.try_copy_to_implicit_page(0, page) && mapped.allocated_pages() == 1,
          "The direct path must reject mapped devices without creating a destination page");
  std::cout << "ETHER_REP_DIRECT_COPY_PASS bytes=" << bytes
            << " direct_bytes=" << direct_bytes << " exact_registers=1 exact_bytes=1\n";
}

struct BenchResult {
  std::uint64_t steps = 0;
  std::int64_t host_us = 0;
  unsigned batches = 0;
  unsigned patterns = 0;
};

BenchResult measure(bool use_batches) {
  Cpu cpu(8 * 1024 * 1024);
  protected_fixture(cpu);
  constexpr unsigned elements = 1U << 18, address = 0x100000;
  constexpr unsigned pattern = 0xd84ea613;
  cpu.regs[Cpu::EAX] = pattern;
  cpu.regs[Cpu::ECX] = elements;
  cpu.regs[Cpu::EDI] = address;
  const auto begin = std::chrono::steady_clock::now();
  BenchResult result;
  const auto run_to = [&](unsigned first_ip, unsigned next_ip) {
    while (cpu.eip == first_ip) {
      if (use_batches && cpu.try_rep_batch(4096)) ++result.batches;
      else expect_step(cpu);
    }
    require(cpu.eip == next_ip && cpu.regs[Cpu::ECX] == 0, "protected REP must finish exactly");
  };
  run_to(0x8000, 0x8002);
  result.patterns = static_cast<unsigned>(cpu.memory.pattern_pages());
  cpu.regs[Cpu::ESI] = address;
  cpu.regs[Cpu::ECX] = elements;
  run_to(0x8002, 0x8004);
  result.host_us = std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now() - begin).count();
  result.steps = cpu.instructions;
  expect_step(cpu); // RDTSC in the same guest instruction stream.
  require(cpu.regs[Cpu::EAX] == result.steps * 64 && cpu.regs[Cpu::EDX] == 0, "guest clock mismatch");
  for (unsigned i = 0; i < elements * 8; i += 4)
    require(cpu.read32(address + i) == pattern, "protected REP fill or copy mismatch");
  return result;
}

}  // namespace

int main() {
  try {
    real_copy();
    overlap_in_safe_direction();
    restart_and_fallback();
    a20_alias();
    irq_checkpoint();
    copy_under_pressure();
    fill_under_pressure();
    zero_fill_implicit_spans();
    resident_copy();
    copy_to_implicit_pages();
    const auto scalar = measure(false), batched = measure(true);
    require(scalar.steps == batched.steps && batched.batches > 0 && batched.patterns == 256 &&
            !scalar.patterns, "REP changed step count or failed to compact full STOS pages");
    std::cout << "ETHER_REP_BATCH_PASS real16=1 protected32=1 restart=1 exact_clock=1 a20=1 irq=1"
              << " patterned_movsd=1 sparse_zero_movsd=1"
              << " scalar_us=" << scalar.host_us << " batched_us=" << batched.host_us
              << " logical_steps=" << batched.steps << " batches=" << batched.batches
              << " pattern_pages=" << batched.patterns << '\n';
  } catch (const std::exception& e) {
    std::cerr << "ETHER_REP_BATCH_FAIL " << e.what() << '\n';
    return 1;
  }
}
