#include "../memory_fabric.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <optional>
#include <random>
#include <stdexcept>
#include <vector>

namespace {
using cosmic_pc::MemoryFabric;
using Byte = std::uint8_t;
constexpr auto page = MemoryFabric::kPageSize;
constexpr auto logical = 64ULL << 30;
constexpr std::uint64_t uniform_start = 62ULL << 30;
constexpr std::size_t gib = 1ULL << 30;
using Page = std::array<Byte, page>;

void check(bool test, const char* reason) {
  if (!test) throw std::runtime_error(reason);
}

Page word_pattern(std::uint64_t value) {
  Page out{};
  for (std::size_t i = 0; i < out.size(); ++i) out[i] = static_cast<Byte>(value >> (8 * (i % 8)));
  return out;
}

void no_spill(const MemoryFabric& memory) {
  const auto m = memory.metrics();
  const auto pressure = memory.pressure_metrics();
  check(!memory.has_page_backing() && !m.spilled_pages && !m.backing_bytes &&
        !m.backing_reads && !m.backing_writes && !m.backing_cache_bytes &&
        !pressure.spilled_pages && !pressure.backing_read_attempts,
        "range operations used backing, cache, or spill");
  check(m.logical_bytes == logical && m.allocated_bytes <= m.budget_bytes,
        "range operations changed the logical size or exceeded the payload budget");
}

void expect_page(const MemoryFabric& memory, std::uint64_t address,
                 const Page& expected, const char* reason) {
  Page actual{};
  memory.read_block(address, actual.data(), actual.size());
  check(actual == expected, reason);
}

void uniform_range_uses_no_page_states() {
  constexpr auto pattern = 0x78563412f0debc9aULL;
  MemoryFabric memory(logical, 16 * page);
  memory.configure_seeded_field(0x170d, logical, true);
  const auto base_metadata = memory.metadata_bytes();
  const auto expected = word_pattern(pattern);
  for (std::size_t offset = 0; offset < gib; offset += page)
    check(memory.try_fill_repeating_page(uniform_start + offset, pattern), "full repeated page rejected");
  for (std::size_t offset = 0; offset < gib; offset += 1u << 20)
    expect_page(memory, uniform_start + offset, expected, "large uniform range visible bytes differ");
  expect_page(memory, uniform_start + gib - page, expected, "uniform range lost its final page");
  check(memory.read_byte(uniform_start - 1) == 0 && memory.read_byte(uniform_start + gib) == 0,
        "uniform range affected bytes outside its bounds");

  const auto m = memory.metrics();
  const auto rules = memory.range_rule_stats();
  check(!m.allocated_bytes && !m.page_state_vectors, "uniform range allocated per-page payload or metadata");
  check(rules.uniform_pages_promoted >= gib / page && rules.range_metadata_bytes > 0 &&
        memory.metadata_bytes() - base_metadata <= 1024,
        "adjacent pages failed to merge into bounded metadata");
  no_spill(memory);
  std::cout << "uniform_bytes=" << gib << " logical_bytes=" << m.logical_bytes
            << " sampled_pages=" << (gib >> 20) + 1
            << " resident_bytes=" << m.allocated_bytes << " page_states=" << m.page_state_vectors
            << " range_metadata_bytes=" << rules.range_metadata_bytes
            << " spilled_pages=" << m.spilled_pages << '\n';

  constexpr auto source = uniform_start + 11 * page;
  constexpr auto target = uniform_start - 5 * page;
  check(memory.try_copy_compact_page(source, target), "copy from a range-backed page rejected");
  expect_page(memory, target, expected, "copy lost source rule context");
  memory[target + 7] = 0x7c;
  expect_page(memory, source, expected, "copy write mutated the source");
  check(memory.try_fill_repeating_page(source, 0x77553311eeccaa88ULL), "source full rewrite rejected");
  auto copied = expected;
  copied[7] = 0x7c;
  expect_page(memory, target, copied, "source rewrite mutated the copy");

  memory.watch_page_table(source);
  const auto revision = memory.page_table_epoch();
  memory.enable_code_page_versions(true);
  const auto version = memory.watch_code_page(source);
  {
    const auto pin = memory.pin_writes();
    check(!memory.try_fill_repeating_page(source, pattern), "full repeated page bypassed active write pins");
  }
  check(memory.try_fill_repeating_page(source, pattern), "full repeated rewrite rejected");
  check(memory.page_table_epoch() != revision && memory.code_page_version(source) != version,
        "guest write did not invalidate page translations and cached code");

  std::size_t device_writes = 0;
  constexpr auto window = uniform_start - 2 * page;
  memory.attach_window(window, page, [](std::uint64_t) { return Byte{0x9d}; },
                       [&](std::uint64_t, Byte) { ++device_writes; });
  check(!memory.try_fill_repeating_page(window, pattern) && !device_writes &&
        memory.read_byte(window) == 0x9d,
        "repeated page crossed a device window");
  no_spill(memory);
}

void periodic_reads_preserve_precedence() {
  constexpr auto start = 63ULL << 30;
  constexpr std::size_t span_pages = 103;
  constexpr auto span = span_pages * page;
  constexpr auto extent = 2 * span + 2 * page;
  constexpr std::array<std::optional<std::uint64_t>, 5> period{
      0xf10203040506ade5ULL, std::nullopt, 0x29f1da76788991bcULL,
      std::nullopt, 0x6f880112454dc333ULL};
  MemoryFabric memory(logical, 64 * page), seed_reference(logical, 64 * page);
  for (auto* fixture : {&memory, &seed_reference})
    fixture->configure_seeded_field(0x185c47f109a327d1ULL, start + 8 * page, true);

  std::vector<Byte> expected(extent), result(extent);
  seed_reference.read_block(start - page, expected.data(), expected.size());
  for (std::size_t i = 0; i < 2 * span_pages; ++i) {
    const auto phase = i < span_pages ? i % period.size() : (i - span_pages + 2) % period.size();
    if (!period[phase]) continue;
    const auto at = start + i * page;
    check(memory.try_fill_repeating_page(at, *period[phase]), "periodic fixture write rejected");
    const auto pattern = word_pattern(*period[phase]);
    std::copy(pattern.begin(), pattern.end(), expected.begin() + (i + 1) * page);
  }

  check(memory.compact_periodic_rules(start + 1, span) == 0 &&
        memory.compact_periodic_rules(start, span - 1) == 0,
        "periodic compaction accepted unaligned input");
  {
    const auto pin = memory.pin_writes();
    check(memory.compact_periodic_rules(start, span) == 0,
          "periodic compaction changed metadata while a writer was pinned");
  }
  const auto before = memory.metadata_bytes();
  const auto first_saved = memory.compact_periodic_rules(start, span);
  const auto second_saved = memory.compact_periodic_rules(start + span, span);
  const auto compacted = memory.metrics();
  const auto rules = memory.range_rule_stats();
  check(first_saved > 0 && second_saved > 0 && compacted.metadata_bytes < before &&
        before - compacted.metadata_bytes == first_saved + second_saved &&
        rules.periodic_compactions == 2 && rules.periodic_saved_metadata_bytes == first_saved + second_saved,
        "periodic compaction savings and accounting disagree");
  check(memory.compact_periodic_rules(start + 7 * page, 64 * page) == 0 &&
        !compacted.allocated_bytes && !compacted.page_state_vectors,
        "compacted interval was expanded or compacted twice");
  memory.read_block(start - page, result.data(), result.size());
  check(result == expected, "periodic compaction changed bytes, seed phase, or adjacent bounds");

  constexpr auto cross = start + span - 13;
  std::array<Byte, 32> diagnostic{};
  check(memory.diagnostic_peek_ram_block(cross, diagnostic.data(), diagnostic.size()) ==
            cosmic_pc::DiagnosticReadStatus::Ok &&
        std::equal(diagnostic.begin(), diagnostic.end(), expected.begin() + (cross - start + page)),
        "32-byte diagnostic read diverged at adjacent periodic rules");
  std::array<Byte, 32> pattern{};
  for (unsigned i = 0; i < pattern.size(); ++i) pattern[i] = static_cast<Byte>(19 * i + 37);
  memory.write_block(cross, pattern.data(), pattern.size());
  std::copy(pattern.begin(), pattern.end(), expected.begin() + (cross - start + page));

  constexpr auto fill_start = cross - 5;
  constexpr auto fill_length = page + 31;
  memory.fill(fill_start, 0x37, fill_length);
  std::fill_n(expected.begin() + (fill_start - start + page), fill_length, Byte{0x37});
  constexpr auto replace = start + span;
  constexpr auto final_pattern = 0xd5c2b239caf17d62ULL;
  check(memory.try_fill_repeating_page(replace, final_pattern), "periodic override full-page store failed");
  const auto final = word_pattern(final_pattern);
  std::copy(final.begin(), final.end(), expected.begin() + (replace - start + page));

  // This reader uses the worker contract, with no simultaneous guest writer.
  memory.read_parallel_ram_block(start - page, result.data(), result.size());
  check(result == expected && memory.read_byte(cross + 9) == 0x37 &&
        memory.read_byte(replace) == final.front(),
        "overlapping full, partial, and cross-page writes did not honor their commit order");

  constexpr auto irregular = start + 300 * page;
  for (std::size_t i = 0; i < 33; ++i)
    check(memory.try_fill_repeating_page(irregular + i * page, i + 1), "irregular fixture write failed");
  check(memory.compact_periodic_rules(irregular, 33 * page) == 0, "irregular pages were marked periodic");
  no_spill(memory);
  std::cout << "periodic_bytes=" << 2 * span << " periodic_compactions=" << rules.periodic_compactions
            << " saved_metadata_bytes=" << rules.periodic_saved_metadata_bytes
            << " resident_after_overlaps_bytes=" << memory.allocated_bytes()
            << " spilled_pages=" << memory.metrics().spilled_pages << '\n';

  memory.reset_for_boot();
  seed_reference.read_block(start - page, expected.data(), expected.size());
  memory.read_block(start - page, result.data(), result.size());
  check(result == expected && !memory.range_rule_stats().range_metadata_bytes,
        "boot reset retained range rules or sparse overrides");
  no_spill(memory);
}

void automatic_compaction_without_dense_pages() {
  constexpr auto start = 63ULL << 30;
  constexpr std::size_t count = 64;
  constexpr std::array<std::uint64_t, 4> pattern{
      0x1694268f4c433fa7ULL, 0x827855ab3191a8deULL, 0x31b02bb8117cd3cdULL, 0x89089ac29920468fULL};
  MemoryFabric memory(logical, 16 * page);
  memory.configure_seeded_field(0x2451, logical, true);
  for (std::size_t i = 0; i < count; ++i)
    check(memory.try_fill_repeating_page(start + i * page, pattern[i % pattern.size()]),
          "automatic periodic fixture write was rejected");
  check(memory.has_pending_range_compaction() && !memory.metrics().allocated_pages,
        "periodic work was not scheduled with zero dense pages");
  const auto initial_metadata = memory.metadata_bytes();
  memory.compact_repeating_pages(256);
  const auto rules = memory.range_rule_stats();
  check(!memory.has_pending_range_compaction() && rules.periodic_compactions == 1 &&
        rules.periodic_saved_metadata_bytes == initial_metadata - memory.metadata_bytes(),
        "execution-window maintenance did not compact the pending range");
  for (std::size_t i = 0; i < count; ++i)
    expect_page(memory, start + i * page, word_pattern(pattern[i % pattern.size()]),
                "execution-window compaction changed guest bytes");
  no_spill(memory);
  std::cout << "automatic_periodic_compactions=1 verified_bytes=" << count * page
            << " saved_metadata_bytes=" << rules.periodic_saved_metadata_bytes
            << " spilled_pages=" << memory.metrics().spilled_pages << '\n';
}

void packed_copy_and_unbacked_budget() {
  MemoryFabric packed(logical, 8 * page);
  packed.configure_qram_packed();
  std::mt19937 random(0x4258);
  Page random_data{};
  for (auto& byte : random_data) byte = static_cast<Byte>(random());
  constexpr auto source = uniform_start;
  constexpr auto target = uniform_start + 2 * page;
  packed.write_block(source, random_data.data(), random_data.size());
  check(packed.try_copy_to_implicit_page(source, target), "packed copy-on-write setup failed");
  check(packed.compact_periodic_rules(source, 32 * page) == 0 && !packed.seeded_field() &&
        !packed.range_rule_stats().range_metadata_bytes,
        "periodic compactor changed packed RAM");
  const auto before = packed.allocated_bytes();
  packed[source + 77] = random_data[77] ^ 0xff;
  check(packed.allocated_bytes() == before + page, "packed write failed to detach its shared page");
  expect_page(packed, target, random_data, "packed copy mutated after source write");
  no_spill(packed);

  MemoryFabric tight(logical, page);
  tight.configure_seeded_field(0x18, logical);
  constexpr auto word = 0xa136e7bb932dae13ULL;
  for (const auto at : std::array<std::uint64_t, 2>{source, source + page})
    check(tight.try_fill_repeating_page(at, word), "single-page budget rejected a range rule");
  std::array<Byte, 2 * page> incompressible{};
  for (auto& byte : incompressible) byte = static_cast<Byte>(random());
  bool rejected = false;
  try {
    tight.write_block(source, incompressible.data(), incompressible.size());
  } catch (const cosmic_pc::EtherStateRam::BudgetExceeded&) {
    rejected = true;
  }
  check(rejected, "incompressible write exceeded an unbacked payload budget");
  const auto old = word_pattern(word);
  expect_page(tight, source, old, "over-budget write damaged first page");
  expect_page(tight, source + page, old, "over-budget write damaged second page");
  no_spill(tight);
  std::cout << "packed_cow=1 unbacked_budget_rejection=1 ram_bus_bits=" << MemoryFabric::kRamBusBits
            << " ram_bus_bytes=" << MemoryFabric::kRamBusBytes << " spilled_pages=0\n";
}
}

int main() {
  try {
    uniform_range_uses_no_page_states();
    periodic_reads_preserve_precedence();
    automatic_compaction_without_dense_pages();
    packed_copy_and_unbacked_budget();
    std::cout << "PASS QRAM range rules\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "FAIL " << error.what() << '\n';
    return 1;
  }
}
