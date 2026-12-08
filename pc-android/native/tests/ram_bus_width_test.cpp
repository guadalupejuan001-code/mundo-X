// Canonical fixture derived from the Prime v87 RAM experiments; extended for v88.
// Reproducible byte-oracle tests against the actual MemoryFabric/QRAM authority.
// Compile with MUNDO_X_PC_STATE_RAM=1 and MUNDO_X_RAM_BUS_BITS=64, 128, 256 or 512.
#include "memory_fabric.hpp"
#include "ram_bus.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace {
using Fabric = cosmic_pc::MemoryFabric;
using Authority = cosmic_pc::EtherStateRam::QuantumAuthority;
constexpr std::uint64_t kLogical = 64ULL << 30;
constexpr std::size_t kPage = Fabric::kPageSize;
std::uint64_t checks = 0;

void need(bool value, const char* reason) {
  ++checks;
  if (!value) throw std::runtime_error(reason);
}
template<class Function> void rejected(Function&& fn, const char* reason) {
  bool caught = false;
  try { fn(); } catch (const std::exception&) { caught = true; }
  need(caught, reason);
}
void no_spill(const Fabric& ram) {
  const auto m = ram.metrics();
  need(!ram.has_page_backing() && m.backing_reads == 0 && m.backing_writes == 0 &&
           m.spilled_pages == 0 && m.backing_bytes == 0,
       "QRAM sent payload to backing storage");
  need(m.logical_bytes == kLogical, "64 GiB logical capacity changed");
  need(m.metadata_bytes == ram.metadata_bytes() && m.metadata_bytes != 0,
       "RAM metadata was omitted from the accounting");
}
std::vector<std::uint8_t> bytes_at(const Fabric& ram, std::uint64_t first, std::size_t count) {
  std::vector<std::uint8_t> out(count);
  ram.read_block(first, out.data(), out.size());
  return out;
}

void transport_oracle() {
  std::mt19937_64 rng(0x25612864);
  // Test partial tails and both directions of overlap against host memmove.
  for (unsigned trial = 0; trial < 12000; ++trial) {
    std::array<std::uint8_t, 640> source{}, expected{}, actual{};
    for (auto& b : source) b = static_cast<std::uint8_t>(rng());
    actual = expected = source;
    const auto count = static_cast<std::size_t>(rng() % 300);
    const auto from = static_cast<std::size_t>(rng() % (source.size() - count));
    const auto to = static_cast<std::size_t>(rng() % (source.size() - count));
    std::memmove(expected.data() + to, expected.data() + from, count);
    cosmic_pc::ram_bus::transfer(actual.data() + to, actual.data() + from, count);
    need(actual == expected, "transport differs from memmove or corrupts a guard");
  }
  // Basis is independent of source/destination; exact in-place source is valid.
  for (unsigned trial = 0; trial < 4000; ++trial) {
    std::array<std::uint8_t, 512> source{}, basis{}, actual{}, expected{};
    for (auto& b : source) b = static_cast<std::uint8_t>(rng());
    for (auto& b : basis) b = static_cast<std::uint8_t>(rng());
    const auto first = static_cast<std::size_t>(rng() % 64);
    const auto mask_first = static_cast<std::size_t>(rng() % 64);
    const auto count = static_cast<std::size_t>(rng() % 320);
    const bool in_place = (trial & 1) != 0;
    actual = expected = in_place ? source : basis;
    for (std::size_t i = 0; i < count; ++i)
      expected[first + i] = source[first + i] ^ basis[mask_first + i];
    cosmic_pc::ram_bus::transfer_with_basis(actual.data() + first,
        in_place ? actual.data() + first : source.data() + first,
        basis.data() + mask_first, count);
    need(actual == expected, "basis transfer differs from byte XOR or corrupts a guard");
  }
}

void exact_width_and_overlap() {
  // Exercise every source/destination alignment within a 64-byte beat and
  // every overlap distance around both the 32-byte special case and a beat.
  for (const auto count : {1U,31U,32U,33U,63U,64U,65U,127U,128U,129U}) {
    for (unsigned alignment = 0; alignment < 64; ++alignment) {
      for (int distance = -64; distance <= 64; ++distance) {
        std::array<std::uint8_t, 384> got{}, expected{};
        for (unsigned i = 0; i < got.size(); ++i) got[i] = std::uint8_t(i * 37 + (i >> 3));
        expected = got;
        const auto source = 64 + alignment;
        const auto target = unsigned(int(source) + distance);
        std::memmove(expected.data() + target, expected.data() + source, count);
        cosmic_pc::ram_bus::transfer(got.data() + target, got.data() + source, count);
        need(got == expected, "deterministic beat/alignment/overlap oracle failed");
      }
    }
  }
  std::array<std::uint8_t, 128> source{}, basis{}, target{};
  for (unsigned i = 0; i < source.size(); ++i) { source[i] = std::uint8_t(i * 19); basis[i] = std::uint8_t(i ^ 0x69); }
  for (unsigned alignment = 0; alignment < 64; ++alignment) {
    const auto data = cosmic_pc::ram_bus::load_beat(source.data() + alignment);
    const auto mask = cosmic_pc::ram_bus::load_beat(basis.data() + alignment);
    target.fill(0x25);
    cosmic_pc::ram_bus::store_beat(target.data() + alignment, cosmic_pc::ram_bus::apply_basis(data, mask));
    for (unsigned i = 0; i < target.size(); ++i)
      need(target[i] == (i >= alignment && i - alignment < Fabric::kRamBusBytes ?
                           std::uint8_t(source[i] ^ basis[i]) : 0x25), "unaligned public beat API corrupted bytes");
  }
}

void transfer_page_guards() {
#if defined(__unix__) || defined(__APPLE__)
  struct Guarded {
    std::size_t page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
    void* allocation = MAP_FAILED;
    std::uint8_t* data = nullptr;
    Guarded() {
      allocation = ::mmap(nullptr, 3 * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      if (allocation == MAP_FAILED) throw std::runtime_error("guard-page mmap failed");
      data = static_cast<std::uint8_t*>(allocation) + page;
      if (::mprotect(data, page, PROT_READ | PROT_WRITE) != 0) {
        ::munmap(allocation, 3 * page);
        throw std::runtime_error("guard-page mprotect failed");
      }
    }
    ~Guarded() { if (allocation != MAP_FAILED) ::munmap(allocation, 3 * page); }
    Guarded(const Guarded&) = delete;
    Guarded& operator=(const Guarded&) = delete;
  } source, target, basis;
  constexpr std::array<std::size_t, 26> sizes{{0,1,2,3,7,8,9,15,16,17,31,32,33,63,64,65,127,128,129,257,
                                             511,512,513,1024,4095,4096}};
  for (const auto count : sizes) {
    auto* in = source.data + source.page - count;
    auto* out = target.data + target.page - count;
    auto* mask = basis.data + basis.page - count;
    for (std::size_t i = 0; i < count; ++i) { in[i] = static_cast<std::uint8_t>(i * 17); mask[i] = static_cast<std::uint8_t>(i ^ 0xd3); }
    cosmic_pc::ram_bus::transfer(out, in, count);
    need(std::equal(in, in + count, out), "copy at a protected-page boundary changed bytes");
    cosmic_pc::ram_bus::transfer_with_basis(out, in, mask, count);
    for (std::size_t i = 0; i < count; ++i) need(out[i] == (in[i] ^ mask[i]), "basis copy at a protected-page boundary changed bytes");
    // First-byte boundaries catch an implementation that rounds down its input.
    std::fill_n(target.data, count, 0xa4);
    cosmic_pc::ram_bus::transfer(target.data, source.data, count);
    need(std::equal(source.data, source.data + count, target.data), "copy before a protected page changed bytes");
  }
#endif
}

void compact_read32_matrix() {
  constexpr std::array<std::uint64_t, 8> addresses{{0,8,16,24,kPage-32,kPage-40,kPage-24,kLogical-32}};
  for (const bool seeded : {false, true}) {
    for (const auto address : addresses) {
      for (unsigned mask = 0; mask < 16; ++mask) {
        for (const bool partial : {false, true}) {
          Fabric ram(kLogical, 4 * kPage);
          if (seeded) ram.configure_seeded_field(0xe7e7256, 0, true);
          else ram.configure_qram_packed();
          std::array<std::uint8_t, 32> original{}, expected{};
          for (std::size_t i = 0; i < original.size(); ++i) original[i] = ram.read_byte(address + i);
          expected = original;
          // All 16 distributions of four changed words, with complete and
          // partial word patches. The oracle knows only original guest bytes.
          for (unsigned word = 0; word < 4; ++word) if (mask & (1U << word)) {
            const auto first = word * 8 + (partial ? 3 : 0);
            const auto count = partial ? std::size_t{1} : std::size_t{8};
            for (std::size_t i = 0; i < count; ++i) expected[first + i] ^= static_cast<std::uint8_t>(0x81 + word * 11 + i);
            ram.write_block(address + first, expected.data() + first, count);
          }
          // Patches immediately outside the operand must not enter its result.
          if (address > 0) ram.write_byte(address - 1, static_cast<std::uint8_t>(ram.read_byte(address - 1) ^ 0x53));
          if (address + 32 < kLogical) ram.write_byte(address + 32, static_cast<std::uint8_t>(ram.read_byte(address + 32) ^ 0x7d));
          std::array<std::uint8_t, 34> output{}; output.fill(0xb9);
          ram.read_block(address, output.data() + 1, 32);
          need(std::equal(expected.begin(), expected.end(), output.begin() + 1),
               "aligned rule32 read lost a partial/full patch or seeded byte");
          need(output.front() == 0xb9 && output.back() == 0xb9, "aligned rule32 read overwrote guards");
          if ((address % kPage) <= kPage - 32) {
            need(ram.allocated_pages() == 0, "compact rule32 fixture unexpectedly became dense");
            std::array<std::uint8_t, 32> present{};
            need(ram.try_read_present_ram_block(address, present.data(), present.size()) && present == expected,
                 "present-RAM shortcut disagrees with compact rule32");
          }
          ram.write_block(address, original.data(), original.size());
          need(bytes_at(ram, address, 32) == std::vector<std::uint8_t>(original.begin(), original.end()),
               "removing compact patches changed the base rule");
          no_spill(ram);
        }
      }
    }
  }
}

void logical_capacity_and_compact_rules() {
  Fabric ram(kLogical, 8ULL << 20);
  ram.configure_qram_packed();
  need(ram.qram_packed() && ram.compact_writes_enabled(), "recent QRAM mode not selected");
  need(ram.allocated_bytes() == 0 && ram.metadata_bytes() < (1ULL << 20),
       "untouched logical capacity was materialized");
  std::array<std::uint8_t, 32> data{};
  for (std::size_t i = 0; i < data.size(); ++i) data[i] = static_cast<std::uint8_t>(i + 1);
  ram.write_block(32, data.data(), data.size());
  const auto compact = ram.metrics();
  need(compact.allocated_bytes > 0 && compact.allocated_bytes < kPage && compact.allocated_pages == 0,
       "a small store lost its compact Ether rule");
  need(bytes_at(ram, 32, 32) == std::vector<std::uint8_t>(data.begin(), data.end()),
       "compact 32-byte rule did not reconstruct exact guest bytes");
  ram.write_block(kLogical - 32, data.data(), 32);
  need(bytes_at(ram, kLogical - 32, 32) == std::vector<std::uint8_t>(data.begin(), data.end()),
       "last 32 bytes of the 64 GiB space failed");
  need(ram.read_byte(kLogical - 33) == 0 && ram.read_byte(1ULL << 32) == 0,
       "high-address store aliased or widened a logical address");
  ram.read_block(kLogical, nullptr, 0);
  ram.write_block(kLogical, nullptr, 0);
  std::array<std::uint8_t, 32> output{}; output.fill(0xa7);
  rejected([&] { ram.read_block(kLogical - 31, output.data(), 32); }, "out-of-bounds read accepted");
  need(std::all_of(output.begin(), output.end(), [](auto b) { return b == 0xa7; }),
       "range failure exposed a partial operand");
  const auto before = bytes_at(ram, kLogical - 32, 32);
  rejected([&] { ram.write_block(kLogical - 31, data.data(), 32); }, "out-of-bounds write accepted");
  need(bytes_at(ram, kLogical - 32, 32) == before, "range failure changed RAM");
  rejected([&] { ram.read_block(UINT64_MAX - 7, output.data(), 32); }, "overflowing read accepted");
  rejected([&] { ram.write_block(UINT64_MAX - 7, data.data(), 32); }, "overflowing write accepted");
  rejected([&] { ram.read_block(0, nullptr, 32); }, "nonempty null read accepted");
  rejected([&] { ram.write_block(0, nullptr, 32); }, "nonempty null write accepted");
  no_spill(ram);
}

void byte_oracle(bool seeded) {
  Fabric ram(kLogical, 8ULL << 20);
  if (seeded) ram.configure_seeded_field(0x8e5778256ULL, 0, true);
  else ram.configure_qram_packed();
  constexpr std::size_t extent = 4 * kPage;
  constexpr std::uint64_t base = (1ULL << 32) + 3 * kPage;
  std::vector<std::uint8_t> oracle(extent);
  // Initial seeded bytes come through the independent scalar authority path.
  for (std::size_t i = 0; i < extent; ++i) oracle[i] = ram.read_byte(base + i);
  std::mt19937_64 rng(seeded ? 0xe7e256 : 0x912856);
  constexpr std::array<std::size_t, 22> sizes{{0,1,2,3,7,8,9,15,16,17,31,32,33,63,64,65,95,127,128,129,255,257}};
  for (unsigned trial = 0; trial < 5000; ++trial) {
    const auto count = sizes[trial % sizes.size()];
    std::size_t first = static_cast<std::size_t>(rng() % (extent - count));
    if (trial % 7 == 0 && count) first = kPage - std::min<std::size_t>(count, 17);
    std::vector<std::uint8_t> input(count + 2), output(count + 2, 0xa3), previous(count + 2, 0x5d);
    for (auto& b : input) b = static_cast<std::uint8_t>(rng());
    if (trial % 3 == 0) {
      ram.write_ram_block_with_previous(base + first, input.data() + 1, previous.data() + 1, count);
      need(std::equal(previous.begin() + 1, previous.end() - 1, oracle.begin() + first),
           "undo bytes disagree with the independent byte oracle");
      need(previous.front() == 0x5d && previous.back() == 0x5d, "undo capture overwrote guards");
    } else ram.write_block(base + first, input.data() + 1, count);
    std::copy(input.begin() + 1, input.end() - 1, oracle.begin() + first);
    ram.read_block(base + first, output.data() + 1, count);
    need(std::equal(output.begin() + 1, output.end() - 1, oracle.begin() + first),
         "block read disagrees with the byte oracle");
    need(output.front() == 0xa3 && output.back() == 0xa3, "block read overwrote guards");
    if (trial % 97 == 0) need(bytes_at(ram, base, extent) == oracle, "a transfer changed neighboring RAM");
  }
  need(bytes_at(ram, base, extent) == oracle, "complete RAM differs after random operations");
  no_spill(ram);
}

void invalidation_and_undo() {
  Fabric ram(kLogical, 4 * kPage);
  ram.configure_qram_packed();
  ram.enable_code_page_versions(true);
  ram.enable_write_watch(0, 2 * kPage, 2 * kPage);
  ram.acknowledge_write_watch();
  const auto first = ram.watch_code_page(0), second = ram.watch_code_page(kPage);
  need(first && second, "code watchers were not installed");
  ram.watch_page_table(kPage);
  const auto epoch = ram.page_table_epoch();
  need(epoch != 0, "page table watcher was not installed");
  std::array<std::uint8_t, 32> data{}, previous{};
  data.fill(0x71);
  {
    const auto pins = ram.pin_writes();
    ram.write_ram_block_with_previous(kPage - 16, data.data(), previous.data(), data.size());
    need(std::all_of(previous.begin(), previous.end(), [](auto b) { return b == 0; }),
         "cross-page undo did not capture the complete old value");
    need(ram.code_page_version(0) == 0 && ram.code_page_version(kPage) == 0,
         "cross-page write left stale translated code");
    need(ram.page_table_epoch() == 0, "cross-page write left a stale page-table epoch");
    const auto* watch = ram.write_watch();
    need(watch && watch->pending() && !watch->full() && watch->pages().size() == 2,
         "cross-page write did not record both dirty pages");
    need(watch->bounds(0).begin == kPage - 16 && watch->bounds(0).end == kPage &&
             watch->bounds(1).begin == 0 && watch->bounds(1).end == 16,
         "write watch widened or truncated the byte interval");
    for (std::size_t i = previous.size(); i != 0; --i)
      need(ram.restore_byte(kPage - 16 + i - 1, previous[i - 1]), "CPU undo restoration failed");
  }
  need(bytes_at(ram, kPage - 16, 32) == std::vector<std::uint8_t>(32, 0), "undo changed guest-visible bytes");
  no_spill(ram);

  Fabric tight(kLogical, kPage);
  tight.configure_qram_packed();
  const auto pins = tight.pin_writes();
  rejected([&] { tight.write_block(kPage - 16, data.data(), 32); },
           "two-page transfer ignored its resident budget");
  need(bytes_at(tight, kPage - 16, 32) == std::vector<std::uint8_t>(32, 0),
       "budget failure committed part of a 32-byte transfer");
  no_spill(tight);
}

void window_boundaries_and_rollback() {
  Fabric ram(kLogical, 4 * kPage);
  ram.configure_qram_packed();
  constexpr auto base = kPage + 3;
  std::array<std::uint8_t, 16> device{};
  std::vector<std::uint64_t> read_addresses, write_addresses;
  std::size_t block_reads = 0, block_writes = 0, last_block_bytes = 0;
  bool fail_once = false;
  ram.attach_window(base, device.size(),
      [&](std::uint64_t at) { read_addresses.push_back(at); return device.at(at); },
      [&](std::uint64_t at, std::uint8_t value) {
        write_addresses.push_back(at);
        if (fail_once && at == 7) { fail_once = false; throw std::runtime_error("injected device fault"); }
        device.at(at) = value;
      },
      [&](std::uint64_t at, std::uint8_t* out, std::size_t count) {
        ++block_reads; last_block_bytes = count;
        if (at + count > device.size()) throw std::runtime_error("widened MMIO read");
        std::copy_n(device.data() + at, count, out);
      },
      [&](std::uint64_t at, const std::uint8_t* in, std::size_t count) {
        ++block_writes; last_block_bytes = count;
        if (at + count > device.size()) throw std::runtime_error("widened MMIO write");
        std::copy_n(in, count, device.data() + at);
      });
  std::array<std::uint8_t, 32> data{};
  for (std::size_t i = 0; i < data.size(); ++i) data[i] = static_cast<std::uint8_t>(i + 5);
  ram.write_block(base - 8, data.data(), 32);
  need(write_addresses.size() == 16 && block_writes == 0,
       "mixed transfer bypassed or widened byte device semantics");
  write_addresses.clear(); read_addresses.clear();
  need(bytes_at(ram, base - 8, 32) == std::vector<std::uint8_t>(data.begin(), data.end()),
       "mixed RAM/device transfer lost data");
  need(read_addresses.size() == 16 && block_reads == 0,
       "mixed transfer read beyond the device window");
  for (std::size_t i = 0; i < 16; ++i) need(read_addresses[i] == i, "device reads were reordered");
  std::array<std::uint8_t, 8> small{};
  ram.read_block(base + 4, small.data(), small.size());
  need(block_reads == 1 && last_block_bytes == 8, "device block read was expanded to the bus width");
  ram.write_block(base + 4, small.data(), small.size());
  need(block_writes == 1 && last_block_bytes == 8, "device block write was expanded to the bus width");
  rejected([&] { ram.read_parallel_ram_block(base - 8, data.data(), 32); },
           "parallel ordinary-RAM path bypassed a device window");
  const auto before = bytes_at(ram, base - 8, 32);
  data.fill(0xec); fail_once = true;
  rejected([&] { ram.write_block(base - 8, data.data(), 32); }, "device fault was swallowed");
  need(bytes_at(ram, base - 8, 32) == before, "failed mixed transfer lost its rollback");
  no_spill(ram);
}

struct Cells final : Authority {
  std::uint64_t base = 2 * kPage - 16, generation = 0;
  std::array<std::uint8_t, 32> value{};
  bool unresolved = false, fail_write = false;
  bool contains(std::uint64_t at) const noexcept override { return at == base + 2 || at == base + 31; }
  std::vector<std::uint64_t> bound_addresses(std::uint64_t first, std::size_t count) const override {
    std::vector<std::uint64_t> out;
    for (auto at : {base + 2, base + 31}) if (at >= first && at - first < count) out.push_back(at);
    return out;
  }
  std::uint8_t read(std::uint64_t at) const override {
    if (!contains(at) || (unresolved && at == base + 31)) throw std::runtime_error("unresolved test cell");
    return value.at(static_cast<std::size_t>(at - base));
  }
  void write(const std::vector<std::pair<std::uint64_t, std::uint8_t>>& updates) override {
    for (const auto& item : updates) (void)read(item.first);
    if (fail_write) throw std::runtime_error("injected authority failure");
    for (const auto& item : updates) value.at(static_cast<std::size_t>(item.first - base)) = item.second;
    ++generation;
  }
  std::uint64_t revision() const noexcept override { return generation; }
  std::size_t state_bytes() const noexcept override { return value.size(); }
  void reset() noexcept override { value = {}; unresolved = false; ++generation; }
};
void authority_failure_isolation() {
  Fabric ram(kLogical, 8 * kPage);
  ram.configure_qram_packed();
  auto cells = std::make_shared<Cells>();
  ram.attach_quantum_authority(cells);
  std::array<std::uint8_t, 32> data{}; data.fill(0x43);
  ram.write_block(cells->base, data.data(), data.size());
  need(bytes_at(ram, cells->base, 32) == std::vector<std::uint8_t>(32, 0x43),
       "ordinary and bound bytes acquired different owners");
  cells->unresolved = true;
  std::array<std::uint8_t, 32> output{}; output.fill(0xa5);
  rejected([&] { ram.read_block(cells->base, output.data(), output.size()); }, "unresolved cell was implicitly measured");
  need(std::all_of(output.begin(), output.end(), [](auto b) { return b == 0xa5; }),
       "unresolved cell exposed a partial operand");
  cells->unresolved = false; cells->fail_write = true;
  const auto revision = cells->revision();
  data.fill(0xd2);
  rejected([&] { ram.write_block(cells->base, data.data(), data.size()); }, "failed authority write was swallowed");
  need(cells->revision() == revision && bytes_at(ram, cells->base, 32) == std::vector<std::uint8_t>(32, 0x43),
       "authority failure committed ordinary or bound bytes");
  no_spill(ram);
}

void generated_quantum_read_ranges() {
  Fabric ram(kLogical, 16 * kPage);
  ram.configure_seeded_field(0x1653d06ef9ULL, 0, true);
  auto cells = std::make_shared<Cells>();
  ram.attach_quantum_authority(cells);
  const auto first = cells->base - 8;
  std::array<std::uint8_t, kPage> oracle{}, output{};
  // The scalar authority path is independent of the generated span reader.
  for (unsigned i = 0; i < oracle.size(); ++i) oracle[i] = ram.read_byte(first + i);
  for (const auto count : {64U,127U,256U,257U,512U,1024U,2048U,4096U}) {
    output.fill(0x59);
    ram.read_block(first, output.data(), count);
    need(std::equal(output.begin(), output.begin() + count, oracle.begin()), "generated/bound read lost authority bytes");
    need(std::all_of(output.begin() + count, output.end(), [](auto b) { return b == 0x59; }), "quantum span widened output");
    cells->unresolved = true;
    output.fill(0x72);
    rejected([&] { ram.read_block(first, output.data(), count); }, "large read measured an unresolved bound cell");
    need(std::all_of(output.begin(), output.end(), [](auto b) { return b == 0x72; }), "unresolved large read exposed a prefix");
    cells->unresolved = false;
  }
  no_spill(ram);
}

void concurrent_contract() {
  Fabric ram(kLogical, 4ULL << 20);
  ram.configure_qram_packed();
  std::array<std::uint8_t, 2 * kPage> payload{};
  for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<std::uint8_t>(i * 13 + (i >> 4));
  ram.write_block(0, payload.data(), payload.size());
  std::atomic<bool> mismatch{false};
  std::vector<std::thread> readers;
  // Contract permits parallel readers only while the owner keeps RAM stable.
  for (unsigned thread = 0; thread < 4; ++thread) readers.emplace_back([&, thread] {
    for (unsigned turn = 0; turn < 4000; ++turn) {
      const auto at = (turn * 31 + thread * 7) % (payload.size() - 32);
      std::array<std::uint8_t, 32> got{};
      ram.read_parallel_ram_block(at, got.data(), got.size());
      if (!std::equal(got.begin(), got.end(), payload.begin() + at)) mismatch.store(true);
    }
  });
  for (auto& reader : readers) reader.join();
  need(!mismatch.load(), "stable parallel readers saw inconsistent RAM");
  readers.clear();
  std::mutex owner;
  std::uint64_t completed = 0;
  // Every writer/reader operation uses the same external owner lock as the
  // machine contract. This does not assert native 256-bit atomicity or TSO.
  for (unsigned thread = 0; thread < 4; ++thread) readers.emplace_back([&, thread] {
    for (unsigned turn = 0; turn < 3000; ++turn) {
      std::lock_guard<std::mutex> guard(owner);
      std::array<std::uint64_t, 4> record{{++completed, ~completed, completed ^ 0x9e3779b97f4a7c15ULL, thread}};
      ram.write_block(64, reinterpret_cast<const std::uint8_t*>(record.data()), 32);
      std::array<std::uint64_t, 4> got{};
      ram.read_block(64, reinterpret_cast<std::uint8_t*>(got.data()), 32);
      if (got != record) mismatch.store(true);
    }
  });
  for (auto& worker : readers) worker.join();
  need(completed == 12000 && !mismatch.load(), "owner-serialized writes lost a value");
  no_spill(ram);
}
}  // namespace

int main() {
  try {
    static_assert(Fabric::kUsesStateRam, "experiment requires the actual EtherStateRam authority");
    transport_oracle();
    exact_width_and_overlap();
    transfer_page_guards();
    compact_read32_matrix();
    logical_capacity_and_compact_rules();
    byte_oracle(false);
    byte_oracle(true);
    invalidation_and_undo();
    window_boundaries_and_rollback();
    authority_failure_isolation();
    generated_quantum_read_ranges();
    concurrent_contract();
    std::cout << "{\"status\":\"pass\",\"bus_bits\":" << Fabric::kRamBusBits
              << ",\"logical_bytes\":" << kLogical << ",\"checks\":" << checks
              << ",\"backing_reads\":0,\"backing_writes\":0,\"spilled_pages\":0,"
              << "\"oracle_seed\":\"0x25612864\",\"concurrency\":\"stable-readers-and-external-owner-lock\"}\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "RAM_BUS_TEST_FAIL: " << error.what() << '\n';
    return 1;
  }
}
