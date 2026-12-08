// Canonical fixture derived from the Prime v87 RAM experiments; extended for v88.
// Variable-sized compact QRAM reads. The oracle is captured through scalar
// authority reads before patch writes, then changed byte by byte independently.
// No read is allowed to allocate payload/metadata, spill, or widen its output.
#include "memory_fabric.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace allocation_probe {
thread_local bool enabled = false;
thread_local std::uint64_t calls = 0;
}
// Counting ordinary C++ allocations detects temporary vectors introduced into
// the read path as well as retained state. RAM metrics cover retained payload
// and metadata independently. Aligned allocation is not counted by this probe.
void* operator new(std::size_t bytes) {
  if (allocation_probe::enabled) ++allocation_probe::calls;
  if (auto* value = std::malloc(bytes ? bytes : 1)) return value;
  throw std::bad_alloc();
}
void* operator new[](std::size_t bytes) { return ::operator new(bytes); }
void operator delete(void* value) noexcept { std::free(value); }
void operator delete[](void* value) noexcept { std::free(value); }
void operator delete(void* value, std::size_t) noexcept { std::free(value); }
void operator delete[](void* value, std::size_t) noexcept { std::free(value); }

namespace {
using Fabric = cosmic_pc::MemoryFabric;
constexpr std::uint64_t kLogical = 64ULL << 30;
#if defined(MUNDO_X_EXPERIMENTAL_RAM_READ_SPANS) && MUNDO_X_EXPERIMENTAL_RAM_READ_SPANS
constexpr bool kExperimentalReadSpans = true;
#else
constexpr bool kExperimentalReadSpans = false;
#endif
constexpr std::size_t kPage = Fabric::kPageSize;
constexpr std::size_t kExtent = 6 * kPage;
constexpr std::array<std::size_t, 41> kSizes{{
    0,1,2,3,4,7,8,9,15,16,17,23,24,25,31,32,33,63,64,65,
    127,128,129,255,256,257,511,512,513,1023,1024,1025,2047,2048,2049,4095,4096,4097,8191,8192,8193}};
std::uint64_t checks = 0, read_calls = 0, allocation_checks = 0;

void need(bool value, const char* reason) {
  ++checks;
  if (!value) throw std::runtime_error(reason);
}
template<class Function> void rejects(Function&& fn, const char* reason) {
  bool failed = false;
  try { fn(); } catch (const std::exception&) { failed = true; }
  need(failed, reason);
}
template<class Function> void without_new(Function&& fn) {
  const auto before = allocation_probe::calls;
  allocation_probe::enabled = true;
  try { fn(); }
  catch (...) { allocation_probe::enabled = false; throw; }
  allocation_probe::enabled = false;
  ++allocation_checks;
  need(allocation_probe::calls == before, "ordinary C++ allocation occurred during a compact read");
}

struct Usage {
  std::uint64_t payload, metadata, revision, budget;
  std::size_t dense_pages, rule_pages;
  explicit Usage(const Fabric& ram)
      : payload(ram.allocated_bytes()), metadata(ram.metadata_bytes()),
        revision(ram.quantum_revision()), budget(ram.budget_bytes()),
        dense_pages(ram.allocated_pages()), rule_pages(ram.pattern_pages()) {}
  void unchanged(const Fabric& ram) const {
    need(payload == ram.allocated_bytes() && metadata == ram.metadata_bytes() &&
             revision == ram.quantum_revision() && budget == ram.budget_bytes() &&
             dense_pages == ram.allocated_pages() && rule_pages == ram.pattern_pages(),
         "a read changed retained RAM state or allocation accounting");
  }
};
void no_spill(const Fabric& ram) {
  const auto m = ram.metrics();
  need(ram.size() == kLogical && m.logical_bytes == kLogical, "64 GiB logical capacity changed");
  need(!ram.has_page_backing() && !m.spilled_pages && !m.backing_bytes &&
           !m.backing_reads && !m.backing_writes && !m.backing_cache_bytes,
       "a compact read sent pages to backing storage");
}

struct Fixture {
  Fabric ram{kLogical, 1ULL << 20};
  const std::uint64_t base;
  std::vector<std::uint8_t> oracle = std::vector<std::uint8_t>(kExtent);
  Fixture(bool seeded, bool high, unsigned pattern)
      : base(high ? kLogical - kExtent : 0) {
    if (seeded) ram.configure_seeded_field(0xa17e925664ULL, 0, true);
    else ram.configure_qram_packed();
    // The scalar path does not use copy_rule, which is the function under test.
    for (std::size_t i = 0; i < oracle.size(); ++i) oracle[i] = ram.read_byte(base + i);
    if (pattern) {
      constexpr std::array<unsigned, 24> sparse_words{{
          0,1,2,3,7,8,15,16,31,32,63,64,127,128,255,256,383,384,503,504,507,508,510,511}};
      for (std::size_t page = 0; page < 6; ++page) {
        const auto count = pattern == 4 ? 128U : pattern == 3 ? 32U : static_cast<unsigned>(sparse_words.size());
        for (unsigned index = 0; index < count; ++index) {
          const auto word = pattern == 4 ? index * 4 : pattern == 3 ? index : sparse_words[index];
          const auto offset = page * kPage + word * 8;
          const auto first = pattern == 1 ? (index + page) % 8 : 0;
          const auto bytes = pattern == 1 ? 1U : 8U;
          for (unsigned i = 0; i < bytes; ++i)
            oracle[offset + first + i] ^= static_cast<std::uint8_t>(0x81 + index + i + page);
          ram.write_block(base + offset + first, oracle.data() + offset + first, bytes);
        }
      }
    }
    need(ram.allocated_pages() == 0, "read fixture accidentally materialized a dense page");
    need(ram.allocated_bytes() < 6 * kPage, "sparse rule fixture lost its compact representation");
    no_spill(ram);
  }
  void read(std::size_t offset, std::size_t count, unsigned alignment) {
    need(offset <= oracle.size() && count <= oracle.size() - offset, "invalid oracle range");
    constexpr std::size_t guard = 24;
    const auto output_start = guard + alignment;
    std::vector<std::uint8_t> output(output_start + count + guard, 0xc7);
    auto* destination = output.data() + output_start;
    const Usage before(ram);
    without_new([&] { ram.read_block(base + offset, destination, count); });
    ++read_calls;
    need(std::equal(destination, destination + count, oracle.data() + offset),
         "variable read differs from the independent byte oracle");
    need(std::all_of(output.begin(), output.begin() + output_start, [](auto b) { return b == 0xc7; }) &&
             std::all_of(output.begin() + output_start + count, output.end(), [](auto b) { return b == 0xc7; }),
         "variable read wrote outside its requested byte interval");
    before.unchanged(ram);
    std::fill(output.begin(), output.end(), 0xd5);
    bool present = false;
    without_new([&] { present = ram.try_read_present_ram_block(base + offset, destination,
                                                             static_cast<unsigned>(count)); });
    ++read_calls;
    const bool expected_present = count != 0 && count <= kPage - (base + offset) % kPage;
    need(present == expected_present, "present-read eligibility disagrees with the page boundary");
    if (present) {
      need(std::equal(destination, destination + count, oracle.data() + offset),
           "present-read shortcut differs from the independent byte oracle");
      need(std::all_of(output.begin(), output.begin() + output_start, [](auto b) { return b == 0xd5; }) &&
               std::all_of(output.begin() + output_start + count, output.end(), [](auto b) { return b == 0xd5; }),
           "present-read shortcut wrote outside the requested byte interval");
    } else need(std::all_of(output.begin(), output.end(), [](auto b) { return b == 0xd5; }),
                "rejected present-read exposed partial output");
    before.unchanged(ram);
  }
};

void variable_matrix() {
  for (const bool seeded : {false, true}) {
    for (const bool high : {false, true}) {
      for (unsigned pattern = 0; pattern < (seeded ? 5U : 4U); ++pattern) {
        Fixture fixture(seeded, high, pattern);
        for (const auto count : kSizes) {
          for (unsigned alignment = 0; alignment < 8; ++alignment) {
            const std::array<std::size_t, 5> positions{{
                alignment, kPage - 64 + alignment, kPage - 8 + alignment,
                2 * kPage + alignment, kExtent - count - alignment}};
            for (const auto offset : positions) fixture.read(offset, count, alignment);
          }
        }
        no_spill(fixture.ram);
      }
    }
  }
}

void compact_patch_ranges() {
  // Patches immediately before and after a requested range must not leak into
  // it. Partial word stores also leave unchanged bytes within their own word.
  for (const bool seeded : {false, true}) {
    for (unsigned alignment = 0; alignment < 8; ++alignment) {
      for (const auto count : {1U,2U,3U,7U,8U,9U,15U,16U,17U,31U,32U,33U,63U,64U,65U,127U,128U,129U,255U,256U,257U,
                              511U,512U,1023U,1024U,2047U,2048U,4095U,4096U}) {
        Fixture fixture(seeded, false, 0);
        const auto first = 2 * kPage + 64 + alignment;
        const auto end = first + count;
        for (const auto position : {first - 1, first, first + count / 2, end - 1, end}) {
          fixture.oracle[position] ^= 0x5b;
          fixture.ram.write_byte(position, fixture.oracle[position]);
        }
        need(fixture.ram.allocated_pages() == 0, "targeted patch fixture became dense");
        fixture.read(first, count, alignment);
        fixture.read(first - 1, count + 2, 7 - alignment);
        // Removing the patches must reconstruct the original base again.
        for (const auto position : {first - 1, first, first + count / 2, end - 1, end}) {
          fixture.oracle[position] ^= 0x5b;
          fixture.ram.write_byte(position, fixture.oracle[position]);
        }
        fixture.read(first, count, alignment);
      }
    }
  }
}

void repeating_rule_reads() {
  // Non-generated rules have both a uniform-byte and a nonuniform eight-byte
  // path. Keep this matrix small but cover tails, alignment and page splits.
  for (const auto pattern : {UINT64_C(0x0123456789abcdef), UINT64_C(0x7b7b7b7b7b7b7b7b)}) {
    Fixture fixture(false, false, 0);
    for (std::size_t page = 0; page < 6; ++page) {
      need(fixture.ram.try_fill_repeating_page(page * kPage, pattern), "repeating rule setup failed");
      for (std::size_t byte = 0; byte < kPage; ++byte)
        fixture.oracle[page * kPage + byte] = static_cast<std::uint8_t>(pattern >> ((byte % 8) * 8));
    }
    for (std::size_t page = 0; page < 6; ++page) {
      for (const auto inside : {0U,7U,8U,15U,31U,32U,4095U}) {
        const auto position = page * kPage + inside;
        fixture.oracle[position] ^= 0x59;
        fixture.ram.write_byte(position, fixture.oracle[position]);
      }
    }
    need(fixture.ram.allocated_pages() == 0, "repeating rule fixture became dense");
    for (const auto count : {0U,1U,3U,7U,8U,9U,17U,32U,33U,64U,65U,255U,257U,4095U,4096U,4097U}) {
      for (unsigned alignment = 0; alignment < 8; ++alignment) {
        fixture.read(2 * kPage + alignment, count, alignment);
        fixture.read(kPage - 16 + alignment, count, 7 - alignment);
      }
    }
    no_spill(fixture.ram);
  }
}

void logical_boundaries() {
  for (const bool seeded : {false, true}) {
    Fixture fixture(seeded, true, 1);
    for (const auto count : kSizes) fixture.read(kExtent - count, count, static_cast<unsigned>(count % 8));
    fixture.ram.read_block(kLogical, nullptr, 0);
    need(!fixture.ram.try_read_present_ram_block(kLogical, nullptr, 0), "empty present-read at logical end accepted");
    std::array<std::uint8_t, 64> output{}; output.fill(0x69);
    const Usage before(fixture.ram);
    rejects([&] { fixture.ram.read_block(kLogical - 15, output.data(), 16); }, "logical-end overflow accepted");
    need(std::all_of(output.begin(), output.end(), [](auto b) { return b == 0x69; }), "failed logical-end read exposed output");
    rejects([&] { fixture.ram.read_block(UINT64_MAX - 7, output.data(), 16); }, "integer address overflow accepted");
    rejects([&] { fixture.ram.read_block(kLogical + 1, nullptr, 0); }, "out-of-range zero-length read accepted");
    rejects([&] { fixture.ram.read_block(0, nullptr, 1); }, "null nonempty destination accepted");
    need(!fixture.ram.try_read_present_ram_block(kLogical - 15, output.data(), 16), "out-of-range present-read accepted");
    need(!fixture.ram.try_read_present_ram_block(UINT64_MAX - 7, output.data(), 16), "overflowing present-read accepted");
    need(std::all_of(output.begin(), output.end(), [](auto b) { return b == 0x69; }), "rejected present-read changed output");
    before.unchanged(fixture.ram);
    no_spill(fixture.ram);
  }
}

void protected_output_pages() {
#if defined(__unix__) || defined(__APPLE__)
  const auto host_page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
  const auto usable = ((kSizes.back() + host_page - 1) / host_page) * host_page;
  void* allocation = ::mmap(nullptr, usable + 2 * host_page, PROT_NONE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (allocation == MAP_FAILED) throw std::runtime_error("protected-output mmap failed");
  struct Cleanup {
    void* pointer; std::size_t bytes;
    ~Cleanup() { ::munmap(pointer, bytes); }
  } cleanup{allocation, usable + 2 * host_page};
  auto* start = static_cast<std::uint8_t*>(allocation) + host_page;
  if (::mprotect(start, usable, PROT_READ | PROT_WRITE) != 0)
    throw std::runtime_error("protected-output mprotect failed");
  for (const bool seeded : {false, true}) {
    Fixture fixture(seeded, true, 2);
    for (const auto count : kSizes) {
      for (unsigned alignment = 0; alignment < 8; ++alignment) {
        const auto offset = kPage - 8 + alignment;
        for (auto* destination : {start, start + usable - count}) {
          std::fill_n(start, usable, 0xe3);
          const Usage before(fixture.ram);
          without_new([&] { fixture.ram.read_block(fixture.base + offset, destination, count); });
          ++read_calls;
          need(std::equal(destination, destination + count, fixture.oracle.data() + offset),
               "read adjacent to protected output page changed bytes");
          need(std::all_of(start, destination, [](auto b) { return b == 0xe3; }) &&
                   std::all_of(destination + count, start + usable, [](auto b) { return b == 0xe3; }),
               "protected-output read modified neighboring writable bytes");
          before.unchanged(fixture.ram);
        }
      }
    }
    no_spill(fixture.ram);
  }
#endif
}
}  // namespace

int main() {
  try {
    static_assert(Fabric::kUsesStateRam, "read tests require the actual EtherStateRam authority");
    variable_matrix();
    compact_patch_ranges();
    repeating_rule_reads();
    logical_boundaries();
    protected_output_pages();
    std::cout << "{\"status\":\"pass\",\"logical_bytes\":" << kLogical
              << ",\"bus_bits\":" << Fabric::kRamBusBits
              << ",\"experimental_read_spans\":" << (kExperimentalReadSpans ? "true" : "false")
              << ",\"sizes\":" << kSizes.size()
              << ",\"source_alignments\":8,\"checks\":" << checks << ",\"read_calls\":" << read_calls
              << ",\"allocation_checks\":" << allocation_checks
              << ",\"ordinary_new_calls_during_reads\":0,\"retained_read_allocations\":0,"
                 "\"backing_reads\":0,\"backing_writes\":0,\"dense_fixtures\":0}\n";
    return 0;
  } catch (const std::exception& error) {
    allocation_probe::enabled = false;
    std::cerr << "RAM_READS_TEST_FAIL: " << error.what() << '\n';
    return 1;
  }
}
