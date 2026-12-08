#include "../x86_ether_lazy_flags.hpp"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <stdexcept>

// Host oracle: compile on x86-64 with -mno-red-zone because PUSHFQ temporarily
// uses the stack. This executes actual x86 ALU instructions, independent of
// both the interpreter's flag formulas and the lazy implementation.
#if !defined(__x86_64__)
#error "This hardware-oracle test must run on an x86-64 host"
#endif

namespace {
using Flags = cosmic_pc::ether_arm64::LazyFlags;
using Operation = Flags::Operation;
std::uint64_t checks = 0;
std::uint64_t oracle_operations = 0;

void check(bool okay, const char* reason) {
  ++checks;
  if (!okay) throw std::runtime_error(reason);
}

std::uint32_t hardware_flags(Operation operation, std::uint64_t a,
                             std::uint64_t b, unsigned width) {
  ++oracle_operations;
  std::uint64_t flags = 0;
#define CAPTURE(OP, SUFFIX, REG) \
  __asm__ volatile(OP SUFFIX " %" REG "2,%" REG "0; pushfq; popq %1" \
      : "+r"(a), "=r"(flags) : "r"(b) : "cc", "memory")
#define WIDTHS(OP) \
  switch (width) { \
    case 1: CAPTURE(OP, "b", "b"); break; \
    case 2: CAPTURE(OP, "w", "w"); break; \
    case 4: CAPTURE(OP, "l", "k"); break; \
    case 8: CAPTURE(OP, "q", ""); break; \
    default: std::abort(); \
  }
  switch (operation) {
    case Operation::Add: WIDTHS("add"); break;
    case Operation::Subtract: WIDTHS("sub"); break;
    case Operation::And: WIDTHS("and"); break;
    case Operation::Or: WIDTHS("or"); break;
    case Operation::Xor: WIDTHS("xor"); break;
  }
#undef WIDTHS
#undef CAPTURE
  return static_cast<std::uint32_t>(flags);
}

std::uint64_t random_word() {
  static std::uint64_t state = 0x8b72dc164593aef0ULL;
  state ^= state << 13;
  state ^= state >> 7;
  state ^= state << 17;
  return state;
}

void verify_value(Operation operation, std::uint64_t a, std::uint64_t b, unsigned width) {
  constexpr std::uint32_t initial = 0x00240ed7;
  const auto written = Flags::written_flags(operation);
  const auto expected = (initial & ~written) | (hardware_flags(operation, a, b, width) & written);
  Flags deferred;
  auto actual = initial;
  check(deferred.record(operation, a, b, width) == 0, "fresh operation overwrote a pending flag");
  check(actual == initial, "recording an operation eagerly changed architectural EFLAGS");
  check(deferred.pending() == written, "wrong producer mask");
  check(deferred.materialize(actual, Flags::ZF) == 1, "ZF must resolve exactly one flag");
  check((actual & Flags::ZF) == (expected & Flags::ZF), "hardware ZF mismatch");
  check((actual & ~Flags::ZF) == (initial & ~Flags::ZF), "ZF query evaluated unrelated bits");
  check(deferred.materialize(actual, Flags::ZF) == 0, "resolved flag was evaluated twice");
  check(deferred.materialize(actual) == Flags::bit_count(written) - 1, "wrong remaining flag count");
  check(actual == expected, "full arithmetic flags disagree with x86 hardware");
  check(!deferred.pending(), "materialized flags still pending");
}

void arithmetic_oracle() {
  constexpr std::array<Operation, 5> operations{
      Operation::Add, Operation::Subtract, Operation::And, Operation::Or, Operation::Xor};
  for (auto operation : operations) {
    for (unsigned a = 0; a < 256; ++a)
      for (unsigned b = 0; b < 256; ++b) verify_value(operation, a, b, 1);
    for (unsigned width : {2U, 4U, 8U}) {
      const auto mask = Flags::value_mask(width);
      const auto sign = std::uint64_t{1} << (width * 8 - 1);
      const std::array<std::uint64_t, 14> values{
          0, 1, 2, 0xf, 0x10, 0x7f, 0x80, 0xff,
          sign - 1, sign, sign + 1, mask - 1, mask, UINT64_MAX};
      for (auto a : values) for (auto b : values) verify_value(operation, a, b, width);
      for (unsigned i = 0; i < 8192; ++i) verify_value(operation, random_word(), random_word(), width);
    }
  }
}

void partial_producers() {
  Flags deferred;
  auto actual = std::uint32_t{0x202};
  deferred.record(Operation::Add, UINT64_MAX, 1, 8);
  check(deferred.record(Operation::And, 0x80, 0x80, 1) == 5, "logical overwrite must retain old AF");
  check(deferred.record(Operation::Subtract, 0, 1, 1, Flags::kArithmetic & ~Flags::CF) == 5,
        "DEC must retain old CF");
  deferred.materialize(actual);
  auto expected = (std::uint32_t{0x202} & ~Flags::kArithmetic) |
      (hardware_flags(Operation::Subtract, 0, 1, 1) & (Flags::kArithmetic & ~Flags::CF));
  check(actual == expected, "INC/DEC/logic partial preservation mismatch");

  // Create six independent pending producers to exercise bounded descriptor
  // compaction, all bit permutations, and pure per-bit reads.
  constexpr std::array<std::uint32_t, 6> bits{
      Flags::CF, Flags::PF, Flags::AF, Flags::ZF, Flags::SF, Flags::OF};
  for (unsigned shift = 0; shift < bits.size(); ++shift) {
    actual = 0x00240202;
    expected = actual;
    for (unsigned i = 0; i < bits.size(); ++i) {
      const auto bit = bits[(i + shift) % bits.size()];
      const auto a = i & 1 ? UINT64_MAX : 0x7fffffffffffffffULL;
      const auto b = std::uint64_t{1};
      const auto hardware = hardware_flags(Operation::Add, a, b, 8);
      check(deferred.record(Operation::Add, a, b, 8, bit) == 0, "independent producer overwritten");
      expected = (expected & ~bit) | (hardware & bit);
    }
    for (unsigned i = 0; i < bits.size(); ++i) {
      const auto bit = bits[(bits.size() - i + shift) % bits.size()];
      const auto before = actual;
      check(deferred.materialize(actual, bit) == 1, "independent bit not materialized");
      check((actual & bit) == (expected & bit), "independent producer value mismatch");
      check((actual & ~bit) == (before & ~bit), "independent query touched another flag");
    }
    check(actual == expected, "six retained producer mismatch");
  }
}

void mixed_sequences() {
  constexpr std::array<Operation, 5> operations{
      Operation::Add, Operation::Subtract, Operation::And, Operation::Or, Operation::Xor};
  constexpr std::array<std::uint32_t, 6> bits{
      Flags::CF, Flags::PF, Flags::AF, Flags::ZF, Flags::SF, Flags::OF};
  for (unsigned sequence = 0; sequence < 2048; ++sequence) {
    Flags deferred;
    auto actual = static_cast<std::uint32_t>(random_word()) | 2U;
    auto expected = actual;
    for (unsigned i = 0; i < 128; ++i) {
      const auto operation = operations[random_word() % operations.size()];
      const auto width = 1U << (random_word() % 4);
      const auto a = random_word(), b = random_word();
      const auto selection = random_word();
      auto writes = Flags::written_flags(operation);
      if ((selection & 3) == 0) writes &= ~Flags::CF; // INC/DEC behavior.
      if ((selection & 7) == 1) writes &= Flags::AF;  // Retained auxiliary source.
      if ((selection & 7) == 2) writes &= Flags::CF;  // Retained carry source.
      const auto before = actual;
      const auto pending = deferred.pending();
      const auto hardware = hardware_flags(operation, a, b, width);
      check(deferred.record(operation, a, b, width, writes) == Flags::bit_count(pending & writes),
            "overwritten-bit count mismatch");
      expected = (expected & ~writes) | (hardware & writes);
      check(actual == before, "record touched EFLAGS during mixed sequence");
      if ((selection & 7) == 3) {
        const auto bit = bits[random_word() % bits.size()];
        const bool value = (random_word() & 1) != 0;
        const auto discarded = Flags::bit_count(deferred.pending() & bit);
        check(deferred.discard(bit) == discarded,
              "discard count mismatch");
        actual = (actual & ~bit) | (value ? bit : 0);
        expected = (expected & ~bit) | (value ? bit : 0);
      }
      if (selection & 8) {
        const auto requested = static_cast<std::uint32_t>(random_word()) & Flags::kArithmetic;
        const auto stale = actual;
        const auto resolving = deferred.pending() & requested;
        check(deferred.materialize(actual, requested) == Flags::bit_count(resolving),
              "partial materialization count mismatch");
        check((actual & requested) == (expected & requested), "mixed sequence query disagrees with hardware");
        check((actual & ~resolving) == (stale & ~resolving), "query touched unrelated flags");
      }
    }
    deferred.materialize(actual);
    check(actual == expected, "mixed producer history disagrees with x86 hardware");
  }
}
}  // namespace

int main() {
  try {
    arithmetic_oracle();
    partial_producers();
    mixed_sequences();
    std::cout << "{\"status\":\"PASS\",\"oracle\":\"host-x86-64-ALU\",\"checks\":" << checks
              << ",\"hardware_operations\":" << oracle_operations << "}\n";
  } catch (const std::exception& error) {
    std::cerr << "FAIL after " << checks << " checks: " << error.what() << '\n';
    return 1;
  }
}
