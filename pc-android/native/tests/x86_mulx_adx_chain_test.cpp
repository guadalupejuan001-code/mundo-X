#include "../pc_machine.hpp"
#include <array>
#include <iostream>
#include <random>
#include <stdexcept>
using namespace cosmic_pc;

namespace {
constexpr unsigned code = 0x20000, data = 0x21000, pt = 0x6000;
constexpr std::array<unsigned, 8> accum{Cpu::ESI, Cpu::EBP, Cpu::R10, Cpu::R11,
                                        Cpu::R12, Cpu::R13, Cpu::R14, Cpu::R15};
unsigned checks = 0;
void check(bool pass, const char* message) {
  ++checks;
  if (!pass) throw std::runtime_error(message);
}

std::vector<std::uint8_t> row(unsigned start) {
  std::vector<std::uint8_t> bytes{0xc4, 0xe2, 0xfb, 0xf6, 0x19};
  for (unsigned i = 0; i < 7; ++i) {
    if (i) bytes.insert(bytes.end(), {0xc4, 0xe2, 0xfb, 0xf6, 0x59, std::uint8_t(8 * i)});
    for (unsigned high = 0; high < 2; ++high) {
      const unsigned dst = accum[(i + start + high) % 8];
      bytes.insert(bytes.end(), {std::uint8_t(high ? 0xf3 : 0x66), std::uint8_t(0x48 + 4 * (dst >> 3)), 0x0f,
                                 0x38, 0xf6, std::uint8_t(0xc0 + 8 * (dst & 7) + (high ? 3 : 0))});
    }
  }
  return bytes;
}
void init(PcMachine& machine, unsigned rotation = 0, unsigned flags = 0, unsigned location = code) {
  machine.boot_long_mode_demo();
  machine.run(4000);
  auto& c = machine.cpu;
  c.use_windows_x64_profile();
  c.enable_page_translation_cache();
  c.memory.enable_code_page_versions(true);
  auto bytes = row(rotation);
  c.memory.write_block(location, bytes.data(), bytes.size());
  c.eip = location;
  std::mt19937_64 random(0x672338 + rotation);
  for (auto& r : c.regs) r = random();
  c.regs[Cpu::ECX] = data;
  for (unsigned i = 0; i < 7; ++i) c.write64(data + 8 * i, random());
  c.eflags = 2 | Cpu::PF | Cpu::ZF | Cpu::DF | flags;
  c.halted = false;
  check(c.step() == StepResult::Executed && c.mulx_adx_chain_candidate(), "head did not execute");
  machine.enable_boot_acceleration();
}
void same(const Cpu& a, const Cpu& b) {
  check(a.regs == b.regs && a.eflags == b.eflags && a.eip == b.eip &&
            a.last_decoded_bytes() == b.last_decoded_bytes() && a.clock_cycles() == b.clock_cycles() &&
            a.instructions == b.instructions,
        "partial chain differs from scalar architecture");
}
void refused(Cpu& c, unsigned budget = 20) {
  auto regs = c.regs;
  const auto eip = c.eip, steps = c.instructions;
  const auto flags = c.eflags;
  check(c.try_mulx_adx_chain(budget) == 0 && regs == c.regs && eip == c.eip && steps == c.instructions &&
            flags == c.eflags && !c.fault,
        "invalid batch changed architecture");
}
void remap(Cpu& c, unsigned page, std::uint64_t value) {
  for (unsigned i = 0; i < 512; ++i) c.write64(pt + 8 * i, (i * 4096ULL) | 0x23);
  c.write64(pt + 8 * (page / 4096), value);
  c.write64(0x3000, pt | 0x23);
  c.memory.invalidate_page_tables();
}
void flags_and_dispatch() {
  unsigned outcomes = 0;
  for (unsigned i = 0; i < 8; ++i)
    for (unsigned bits = 0; bits < 4; ++bits) {
      PcMachine fast, scalar;
      auto flags = ((bits & 1) ? Cpu::CF : 0) | ((bits & 2) ? Cpu::OF : 0);
      init(fast, i, flags);
      init(scalar, i, flags);
      // The final product has both halves nonzero. Set its destination words
      // independently so all four output pairs are exercised, including CF != OF.
      for (auto* machine : {&fast, &scalar}) {
        auto& c = machine->cpu;
        c.regs[Cpu::EDX] = 0x8000000000000001ULL;
        c.regs[Cpu::EBX] = c.regs[Cpu::EAX] = 0;
        for (auto r : accum) c.regs[r] = 0;
        c.regs[accum[(i + 6) % 8]] = (i & 1) ? UINT64_MAX : 0;
        c.regs[accum[(i + 7) % 8]] = (i & 2) ? UINT64_MAX : 0;
        for (unsigned n = 1; n < 7; ++n) c.write64(data + 8 * n, n == 6 ? 3 : 0);
      }
      fast.run(20);
      for (unsigned j = 0; j < 20; ++j) check(scalar.cpu.step() == StepResult::Executed, "scalar failed");
      same(fast.cpu, scalar.cpu);
      check(fast.cpu.mulx_adx_chain_batches() == 1, "normal dispatcher missed row");
      outcomes |= 1U << (unsigned(fast.cpu.flag(Cpu::CF)) + 2U * unsigned(fast.cpu.flag(Cpu::OF)));
    }
  check(outcomes == 15, "vectors did not discriminate output OF and CF");
}
void guards() {
  PcMachine m;
  init(m);
  auto& c = m.cpu;
  refused(c, 19);
  c.set_flag(Cpu::TF, true);
  refused(c);
  c.set_flag(Cpu::TF, false);
  c.step_trace_hook = [](const auto&) {};
  refused(c);
  c.step_trace_hook = {};
  c.write8(code + 26, c.read8(code + 26) ^ 1);
  refused(c);
  c.write8(code + 26, c.read8(code + 26) ^ 1);
  unsigned mmio_reads = 0;
  c.mmio_claim_hook = [](std::uint64_t p) { return p >= data + 8 && p < data + 16; };
  c.mmio_range_claim_hook = [](std::uint64_t p, std::size_t size) {
    return p < data + 16 && p + size > data + 8;
  };
  c.mmio_read64_hook = [&](std::uint64_t p) -> std::optional<std::uint64_t> {
    if (p != data + 8) return {};
    ++mmio_reads;
    return 0x1461090302029401ULL;
  };
  refused(c);
  check(!mmio_reads, "speculation read MMIO");
  m.run(20);
  check(mmio_reads == 1 && c.mulx_adx_chain_batches() == 0, "scalar did not own MMIO read");
  PcMachine cross, cross_code;
  init(cross);
  init(cross_code, 0, 0, code + 4096 - 48);
  cross.cpu.regs[Cpu::ECX] = data + 4096 - 16;
  refused(cross.cpu);
  refused(cross_code.cpu);
  PcMachine nx, fault;
  init(nx);
  init(fault);
  nx.cpu.efer |= 0x800;
  remap(nx.cpu, code, (1ULL << 63) | code | 0x23);
  refused(nx.cpu);
  remap(fault.cpu, data, 0);
  refused(fault.cpu);
  for (auto* g : {&nx, &fault}) {
    for (int i = 0; i < 4 && !g->cpu.fault; ++i) g->cpu.step();
    check(g->cpu.fault.has_value(), "fallback did not surface guest page fault");
  }
  PcMachine remapped, ref;
  init(remapped);
  init(ref);
  for (auto* p : {&remapped, &ref}) {
    for (unsigned i = 1; i < 7; ++i) p->cpu.write64(0x50000 + 8 * i, ~std::uint64_t(i));
    remap(p->cpu, data, 0x50023);
  }
  remapped.run(20);
  for (int i = 0; i < 20; ++i) ref.cpu.step();
  same(remapped.cpu, ref.cpu);
  check(remapped.cpu.mulx_adx_chain_batches() == 1, "remapped input missed");
}
void unrelated_code() {
  PcMachine m;
  init(m);
  auto& c = m.cpu;
  c.write8(code + 5, 0x90);  // Same MULX head, a different next instruction.
  for (unsigned i = 0; i < 2048; ++i) refused(c);
  check(c.mulx_adx_code_checks() == 1, "negative site caused repeated code reads");
  c.write8(code + 5, 0x66);
  m.run(20);
  check(c.mulx_adx_chain_batches() == 1 && c.mulx_adx_code_checks() == 2, "stale negative after code write");
  c.eip = code;
  check(c.step() == StepResult::Executed, "second entry failed");
  c.write8(code + 11, 0x66);  // Change ADOX into valid ADCX after a successful batch.
  m.run(20);
  check(c.mulx_adx_chain_batches() == 1 && !c.fault, "retired an obsolete positive pattern");
}
void device_grants() {
  for (unsigned grant : {19, 20}) {
    PcMachine m;
    init(m);
    unsigned ticks = 0, jumped = 0;
    bool boundary = false;
    m.device_step_hook = [&] {
      ++ticks;
      if (ticks == 20) boundary = true;
    };
    m.device_batch_limit_hook = [&](unsigned limit) { return std::min(grant, limit); };
    m.device_batch_advance_hook = [&](unsigned n) {
      jumped += n;
      ticks += n;
    };
    m.run(20);
    check(ticks == 20, "wrong device ticks");
    check(grant == 20 ? jumped == 19 && m.cpu.mulx_adx_chain_batches() == 1
                      : boundary && jumped == 0 && m.cpu.mulx_adx_chain_batches() == 0,
          "crossed device observation");
  }
}
}  // namespace
int main() {
  try {
    flags_and_dispatch();
    guards();
    unrelated_code();
    device_grants();
    std::cout << "PASS checks=" << checks << '\n';
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
