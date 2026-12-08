#define MUNDO_X_PC_STATE_RAM 1
#define MUNDO_X_ETHER_STATE_RAM_TEST_ACCESS 1
#include "../memory_fabric.hpp"

#include <array>
#include <chrono>
#include <cstring>
#include <iostream>
#include <map>
#include <random>
#include <stdexcept>
#include <thread>
#include <vector>

namespace cosmic_pc {
// Read-only oracle for the old full scan. Production has only the friend
// declaration; all page enumeration and invariant checking stays in this test.
struct EtherStateRamMetricsTestAccess {
  struct Totals {
    std::uint64_t pages = 0, bytes = 0;
    bool page_contributions_match = true;
  };
  static Totals scan(const EtherStateRam& ram, bool verify_contributions = true) {
    Totals result;
    for (const auto& item : ram.state().pages) {
      const auto& page = item.second;
      const bool has_changes = !page.changes.empty();
      const auto bytes = has_changes ? page.payload() : 0;
      result.pages += has_changes;
      result.bytes += bytes;
      if (verify_contributions)
        result.page_contributions_match &= page.has_changes == has_changes && page.payload_bytes == bytes;
    }
    return result;
  }
  static std::size_t basis_page_bytes() { return sizeof(EtherStateRam::BasisPage); }
};
}  // namespace cosmic_pc

namespace {
using Ram = cosmic_pc::EtherStateRam;
using Fabric = cosmic_pc::MemoryFabric;
constexpr auto page_size = Ram::kPageSize;
using Page = std::array<std::uint8_t, page_size>;
unsigned checks = 0;
void need(bool condition, const char* message) {
  ++checks;
  if (!condition) throw std::runtime_error(message);
}
void check_delta_metrics(const Ram& ram, const char* transition) {
  const auto expected = cosmic_pc::EtherStateRamMetricsTestAccess::scan(ram);
  const auto actual = ram.metrics();
  need(expected.page_contributions_match && actual.pattern_delta_pages == expected.pages &&
           actual.pattern_delta_bytes == expected.bytes, transition);
}
template <class Function> void rejects(Function&& fn, const char* message) {
  bool failed = false;
  try { fn(); } catch (const std::exception&) { failed = true; }
  need(failed, message);
}
struct Backing final : Ram::PageBacking {
  std::map<std::uint64_t, Page> pages;
  bool fail_write = false, fail_read = false;
  bool grouped = false, paced = false;
  unsigned writes = 0;
  unsigned paced_starts = 0, paced_ends = 0;
  std::vector<std::size_t> group_sizes;
  std::size_t group_limit = kMaxWritePages;
  std::size_t prepare_limit = kMaxWritePages;
  void read(std::uint64_t page, std::uint8_t* bytes) override {
    if (fail_read) throw std::runtime_error("injected read failure");
    std::memcpy(bytes, pages.at(page).data(), page_size);
  }
  void write(std::uint64_t page, const std::uint8_t* bytes) override {
    if (fail_write) throw std::runtime_error("injected write failure");
    std::memcpy(pages[page].data(), bytes, page_size); ++writes;
  }
  bool supports_grouped_writes() const noexcept override { return grouped; }
  void begin_paced_reclaim() noexcept override { paced = true; ++paced_starts; }
  void end_paced_reclaim() noexcept override { paced = false; ++paced_ends; }
  std::size_t write_pages(const PageWrite* input, std::size_t count,
                          Ram::ReclaimClock::time_point deadline) override {
    if (deadline != Ram::ReclaimClock::time_point::max() && !paced)
      throw std::logic_error("pressure group outside paced scope");
    group_sizes.push_back(count);
    if (fail_write) throw std::runtime_error("injected group write failure");
    count = std::min(count, group_limit);
    for (std::size_t i = 0; i < count; ++i) write(input[i].page, input[i].bytes);
    return count;
  }
  std::size_t prepare_pages(const PageWrite* input, std::size_t count,
                            Ram::ReclaimClock::time_point) override {
    if (fail_write) throw std::runtime_error("injected prepare failure");
    count = std::min(count, prepare_limit);
    auto candidate = pages;
    for (std::size_t i = 0; i < count; ++i)
      std::memcpy(candidate[input[i].page].data(), input[i].bytes, page_size);
    pages.swap(candidate); writes += static_cast<unsigned>(count); return count;
  }
  void discard(std::uint64_t page) noexcept override { pages.erase(page); }
  void reset() noexcept override { pages.clear(); }
};
Page varied(unsigned seed) {
  Page result{};
  for (unsigned i = 0; i < result.size(); ++i) result[i] = std::uint8_t((i * 17 + (i >> 4) + seed) & 255);
  return result;
}

// Finite fault-injection authority. The separate Windows integration test uses
// the real QuantumRuntime/InverseMemory/adaptive-vector implementation.
struct Cells final : Ram::QuantumAuthority {
  std::array<bool, 16> bound{}, unresolved{};
  std::array<std::uint8_t, 16> bytes{}, saved{};
  std::uint64_t base = page_size - 4, generation = 0;
  bool scope = false, restored = false, fail_store = false;
  bool contains(std::uint64_t at) const noexcept override {
    return at >= base && at - base < bound.size() && bound[at - base];
  }
  std::vector<std::uint64_t> bound_addresses(std::uint64_t first, std::size_t count) const override {
    std::vector<std::uint64_t> result;
    for (std::size_t i = 0; i < bound.size(); ++i)
      if (bound[i] && base + i >= first && base + i - first < count) result.push_back(base + i);
    return result;
  }
  std::uint8_t read(std::uint64_t at) const override {
    if (!contains(at) || unresolved[at - base]) throw std::runtime_error("unresolved cell");
    return bytes[at - base];
  }
  void write(const std::vector<std::pair<std::uint64_t, std::uint8_t>>& input) override {
    for (const auto& item : input) (void)read(item.first);
    if (fail_store) throw std::runtime_error("injected vector budget failure");
    for (const auto& item : input) bytes[item.first - base] = item.second;
    ++generation;
  }
  std::uint64_t revision() const noexcept override { return generation; }
  std::size_t state_bytes() const noexcept override { return bytes.size(); }
  void reset() noexcept override { bound = {}; bytes = {}; unresolved = {}; ++generation; }
  void begin_write_scope() noexcept override { saved = bytes; scope = true; restored = false; }
  void end_write_scope() noexcept override { scope = false; }
  bool restore_write_scope() noexcept override {
    if (!scope) return false;
    if (!restored) { bytes = saved; ++generation; restored = true; }
    return true;
  }
  void bind(std::uint64_t at, std::uint8_t value) {
    bytes[at - base] = value; bound[at - base] = true; ++generation;
  }
  std::uint8_t unbind(std::uint64_t at) {
    const auto value = read(at); bound[at - base] = false; ++generation; return value;
  }
};

void test_capacity_and_rules() {
  constexpr auto capacity = 64ULL << 30;
  Ram ram(capacity, 2 * page_size);
  need(ram.size() == capacity && ram.allocated_bytes() == 0, "64 GiB logical capacity allocated dense RAM");
  const std::uint8_t tail[]{1, 2, 3, 4, 5};
  ram.write_block(capacity - sizeof(tail), tail, sizeof(tail));
  need(ram.read_byte(capacity - 1) == 5 && ram.allocated_pages() == 1, "high-address state storage");
  need(ram.compact_repeating_page(capacity - 1) && ram.allocated_bytes() < 64,
       "basis word rules did not compact the high page");
  ram.fill(0, 0x6a, 128 * page_size);
  need(ram.allocated_bytes() < 2 * page_size && ram.read_byte(127 * page_size + 321) == 0x6a,
       "repeating basis fill materialized every byte");
  ram.fill(0, 0, static_cast<std::size_t>(capacity));
  need(ram.allocated_bytes() == 0 && ram.read_byte(capacity - 1) == 0, "zero rule reset left guest bytes");
  rejects([&] { ram.write_byte(capacity, 1); }, "out-of-range store accepted");
  rejects([&] { ram.read_block(capacity - 1, nullptr, 2); }, "wrapped range accepted");
}

void test_incremental_delta_metrics() {
  Ram ram(16 * page_size, 16 * page_size);
  ram.enable_compact_writes();
  check_delta_metrics(ram, "delta metrics: empty RAM");
  ram.write_byte(0, 0x41);
  check_delta_metrics(ram, "delta metrics: first correction");
  ram.write_byte(8, 0x62);
  check_delta_metrics(ram, "delta metrics: vector capacity growth");
  ram.write_byte(8, 0);
  check_delta_metrics(ram, "delta metrics: prune with retained capacity");
  ram.write_byte(0, 0);
  check_delta_metrics(ram, "delta metrics: last correction erased");
  need(!ram.metrics().page_state_vectors && !ram.metrics().pattern_delta_pages,
       "return to an implicit page retained a delta metric");

  ram.fill(0, 0x5a, page_size);
  ram.write_byte(13, 0x9b);
  ram.write_byte(page_size + 31, 0xc3);
  const auto dense = varied(77);
  ram.write_block(2 * page_size, dense.data(), dense.size());
  ram.fill(3 * page_size, 0x66, page_size);
  check_delta_metrics(ram, "delta metrics: mixed rules, deltas and dense pages");
  need(ram.metrics().pattern_delta_pages == 2, "mixed fixture needs two delta pages");
  ram.prepare_write(0, page_size);
  check_delta_metrics(ram, "delta metrics: delta promoted to dense");
  need(ram.compact_repeating_page(0), "dense correction did not compact");
  check_delta_metrics(ram, "delta metrics: dense compacted to delta");
  need(ram.try_fill_repeating_page(0, 0x1111111111111111ULL), "repeating replacement failed");
  check_delta_metrics(ram, "delta metrics: delta replaced by rule");
  ram.fill(page_size, 0, page_size);
  check_delta_metrics(ram, "delta metrics: range erase");

  {
    const auto pins = ram.pin_writes();
    const std::array<std::uint8_t, 3> replacement{0xa1, 0xb2, 0xc3};
    std::array<std::uint8_t, 3> previous{};
    ram.write_block(5 * page_size + 7, replacement.data(), replacement.size(), previous.data());
    check_delta_metrics(ram, "delta metrics: pinned compact store");
    for (std::size_t i = 0; i < previous.size(); ++i) {
      need(ram.restore_byte(5 * page_size + 7 + i, previous[i]), "compact rollback failed");
      check_delta_metrics(ram, "delta metrics: bytewise rollback");
    }
  }
  need(ram.compact_repeating_page(5 * page_size), "rolled-back zero coefficients were not pruned");
  check_delta_metrics(ram, "delta metrics: rollback coefficients pruned");
  ram.write_byte(6 * page_size, 0x71);
  need(ram.try_copy_compact_page(2 * page_size, 6 * page_size), "dense sharing over delta failed");
  check_delta_metrics(ram, "delta metrics: shared dense page replaces delta");
  ram.write_byte(6 * page_size + 1, dense[1] ^ 1);
  check_delta_metrics(ram, "delta metrics: shared dense copy-on-write");

  ram.write_byte(7 * page_size, 0x17);
  const auto before_move = ram.metrics();
  Ram moved(std::move(ram));
  check_delta_metrics(moved, "delta metrics: move construction");
  need(moved.metrics().pattern_delta_pages == before_move.pattern_delta_pages &&
           moved.metrics().pattern_delta_bytes == before_move.pattern_delta_bytes,
       "move construction reset delta totals");
  Ram assigned(2 * page_size, 2 * page_size);
  assigned.enable_compact_writes();
  assigned.write_byte(0, 0xa5);
  assigned = std::move(moved);
  check_delta_metrics(assigned, "delta metrics: move assignment replaces prior state");
  need(assigned.metrics().pattern_delta_bytes == before_move.pattern_delta_bytes,
       "move assignment accumulated obsolete delta totals");
  assigned.clear();
  check_delta_metrics(assigned, "delta metrics: clear");
  need(!assigned.metrics().pattern_delta_pages && !assigned.metrics().pattern_delta_bytes,
       "clear retained delta totals");

  Ram tight(4 * page_size, 32);
  tight.enable_compact_writes();
  tight.write_byte(0, 17);
  const auto old = tight.metrics();
  std::array<std::uint8_t, 16> write{};
  write.fill(0xee);
  rejects([&] { tight.write_block(15, write.data(), write.size()); },
          "unaffordable correction growth should fail");
  check_delta_metrics(tight, "delta metrics: failed correction growth");
  need(tight.metrics().pattern_delta_bytes == old.pattern_delta_bytes &&
           tight.read_byte(0) == 17 && tight.read_byte(15) == 0,
       "failed correction growth changed metrics or guest bytes");

  Ram coherent(4 * page_size, 4 * page_size);
  coherent.enable_compact_writes();
  auto cells = std::make_shared<Cells>();
  cells->bound[4] = true;
  coherent.attach_quantum_authority(cells);
  coherent.write_byte(page_size - 3, 0x39);
  check_delta_metrics(coherent, "delta metrics: correction before coherent transaction");
  std::array<std::uint8_t, 8> before{}, after{}, replacement{};
  coherent.read_block(page_size - 4, before.data(), before.size());
  replacement.fill(0xa5);
  cells->fail_store = true;
  rejects([&] { coherent.write_block(page_size - 4, replacement.data(), replacement.size()); },
          "coherent provider failure did not reject the transaction");
  check_delta_metrics(coherent, "delta metrics: representation promoted before provider exception");
  coherent.read_block(page_size - 4, after.data(), after.size());
  need(after == before && !coherent.metrics().pattern_delta_pages,
       "provider failure changed guest bytes or retained a promoted delta count");
}

void test_packed_scan_first_match() {
  constexpr std::size_t first = page_size - 53, length = 151;
  std::array<std::uint8_t, length> data{};
  for (std::size_t i = 0; i < data.size(); ++i)
    data[i] = static_cast<std::uint8_t>(i % 127);
  data[83] = data[85] = 0xe8;
  for (const bool encoded : {false, true}) {
    Ram ram(3 * page_size, 3 * page_size);
    ram.configure_seeded_field(0x123456789abcdef0ULL, 0, encoded);
    ram.write_block(first, data.data(), data.size());
    for (const auto page : {std::uint64_t{0}, std::uint64_t{page_size}}) {
      ram.prepare_write(page, page_size);
      need(ram.has_writable_representation(page, page_size),
           "scan fixture failed to materialize a packed page");
    }
    const auto found = ram.scan_until_byte(first, length, 0xe8);
    const auto missed = ram.scan_until_byte(first, length, 0xe9);
    const auto empty = ram.scan_until_byte(first, 0, 0xe8);
    need(found.examined == 84 && found.last == 0xe8 &&
         missed.examined == length && missed.last == data.back() && !empty.examined,
         "packed scan changed first match, last byte or the empty-range result");
#if defined(__aarch64__) && defined(__ARM_NEON)
    need(found.neon_bytes && missed.neon_bytes, "packed scan did not execute NEON comparisons");
#endif
  }
}

void test_incremental_delta_seeded_and_media() {
  for (const bool field_writes : {false, true}) {
    Ram ram(12 * page_size, 16 * page_size);
    ram.configure_seeded_field(0x123456789abcdef0ULL, 0, field_writes);
    Page original{}, corrected{}, actual{};
    ram.read_block(0, original.data(), original.size());
    corrected = original;
    corrected[17] ^= 0x80;
    ram.write_block(0, corrected.data(), corrected.size());
    check_delta_metrics(ram, "delta metrics: full generated-page correction");
    const auto source_bytes = ram.metrics().pattern_delta_bytes;
    need(ram.try_copy_compact_page(0, page_size), "generated projection copy failed");
    check_delta_metrics(ram, "delta metrics: generated projection changes payload cost");
    need(ram.metrics().pattern_delta_pages == 2 &&
             ram.metrics().pattern_delta_bytes > 2 * source_bytes,
         "projection fixture must include the larger generated rule payload");
    ram.read_block(page_size, actual.data(), actual.size());
    need(actual == corrected, "generated projection changed bytes");
    ram.write_block(0, original.data(), original.size());
    check_delta_metrics(ram, "delta metrics: generated page restored and erased");
    ram.fill(0, 0x44, 2 * page_size);
    check_delta_metrics(ram, "delta metrics: seeded range removes projection");
    need(!ram.metrics().pattern_delta_pages, "seeded fill retained corrections");
    ram.write_byte(3 * page_size + 11, ram.read_byte(3 * page_size + 11) ^ 1);
    check_delta_metrics(ram, "delta metrics: seeded delta before boot reset");
    ram.reset_for_boot();
    check_delta_metrics(ram, "delta metrics: boot reset");
    ram.read_block(0, actual.data(), actual.size());
    need(actual == original, "boot reset changed original seeded bytes");
  }

  Ram ram(8 * page_size, 8 * page_size);
  ram.configure_seeded_field(57, ram.size(), true);
  Page sparse{};
  sparse[19] = 0xa7;
  sparse[127] = 0x58;
  need(ram.attach_readonly_media(sparse.size(), [&](auto offset, auto* out, auto count) {
    if (offset > sparse.size() || count > sparse.size() - offset) return false;
    std::copy_n(sparse.data() + offset, count, out);
    return true;
  }), "delta media fixture could not register its source");
  ram.write_block(0, sparse.data(), sparse.size());
  check_delta_metrics(ram, "delta metrics: sparse full-page store");
  need(ram.metrics().pattern_delta_pages == 1, "media fixture must begin with corrections");
  need(ram.reference_media_transfer(0, 0, sparse.data(), sparse.size()) == 1,
       "media reference did not replace corrections");
  check_delta_metrics(ram, "delta metrics: corrections replaced by media reference");
  ram.write_byte(page_size + 7, 0x19);
  need(ram.try_copy_compact_page(0, page_size), "media copy over corrections failed");
  check_delta_metrics(ram, "delta metrics: media copy replaces target corrections");
  ram.write_byte(page_size + 19, 0x23);
  check_delta_metrics(ram, "delta metrics: media loaded into writable representation");

  Page mixed{}, random_bytes{};
  std::mt19937 random(5909);
  for (auto& byte : random_bytes) byte = static_cast<std::uint8_t>(random());
  std::copy_n(random_bytes.begin(), 1024, mixed.begin());
  for (std::size_t word = 128; word < mixed.size() / 8; ++word)
    mixed[8 * word] = static_cast<std::uint8_t>(1 + word % 15);
  ram.write_byte(2 * page_size + 13, 0xa1);
  ram.write_block(2 * page_size, mixed.data(), mixed.size());
  need(ram.connector_pages() == 1, "connector fixture did not replace the delta page");
  check_delta_metrics(ram, "delta metrics: field connector replaces corrections");
  ram.prepare_write(2 * page_size, page_size);
  check_delta_metrics(ram, "delta metrics: connector promoted to dense");
  const auto translated = ram.translate_connector_pages({}, 8, 0, Ram::ReclaimClock::time_point::max(),
      false, cosmic_pc::EtherPageConnector::ReadMode::FieldCache);
  need(translated.translated >= 1, "dense connector fixture did not translate");
  check_delta_metrics(ram, "delta metrics: dense translated to connector");
  ram.reset_zero();
  check_delta_metrics(ram, "delta metrics: seeded/media/connector reset");
}

void test_incremental_delta_backing() {
  Ram ram(8 * page_size, 8 * page_size);
  auto backing = std::make_unique<Backing>();
  auto* host = backing.get();
  ram.attach_page_backing(std::move(backing));
  Page sparse{};
  sparse[19] = 0x31;
  sparse[127] = 0xc7;
  const auto dense = varied(25);
  ram.write_block(0, sparse.data(), sparse.size());
  ram.write_block(page_size, dense.data(), dense.size());
  need(ram.compact_repeating_page(0), "backed sparse fixture did not compact");
  check_delta_metrics(ram, "delta metrics: compacted backed page");
  need(ram.metrics().pattern_delta_pages == 1, "backed fixture needs one delta page");
  need(ram.adjust_payload_budget(0, 8) == Ram::BudgetAdjustment::Applied && ram.spilled_pages() == 2,
       "backing reclaim did not spill dense and delta pages");
  check_delta_metrics(ram, "delta metrics: delta and dense pages spilled");
  need(!ram.metrics().pattern_delta_pages, "spilled corrections remained counted");
  need(ram.adjust_payload_budget(8 * page_size, 0) == Ram::BudgetAdjustment::Applied,
       "backing promotion budget was not restored");
  host->fail_read = true;
  rejects([&] { ram.prepare_write(0, 1); }, "backing promotion ignored read failure");
  check_delta_metrics(ram, "delta metrics: failed backing promotion");
  host->fail_read = false;
  ram.prepare_write(0, 1);
  check_delta_metrics(ram, "delta metrics: backing promoted to dense");
  need(ram.read_byte(19) == sparse[19] && ram.compact_repeating_page(0),
       "backing promotion lost bytes or failed to compact");
  check_delta_metrics(ram, "delta metrics: promoted backing compacted again");
  host->fail_write = true;
  rejects([&] { ram.adjust_payload_budget(0, 1); }, "delta spill ignored backing failure");
  check_delta_metrics(ram, "delta metrics: failed spill preserves corrections");
  need(ram.metrics().pattern_delta_pages == 1 && ram.read_byte(127) == sparse[127],
       "failed spill removed the committed delta state");
  host->fail_write = false;
  need(ram.adjust_payload_budget(0, 1) == Ram::BudgetAdjustment::Applied,
       "retried delta spill did not complete");
  check_delta_metrics(ram, "delta metrics: retried spill");
  ram.fill(0, 0, 2 * page_size);
  check_delta_metrics(ram, "delta metrics: erase backed pages");
  need(host->pages.empty(), "erasing backed pages retained their backing");
  ram.reset_zero();
  check_delta_metrics(ram, "delta metrics: reset with backing attached");
}

void benchmark_delta_metrics() {
  using Clock = std::chrono::steady_clock;
  constexpr std::size_t metric_samples = 200000, scan_samples = 8;
  volatile std::uint64_t checksum = 0;
  // Keep the complete metrics() return path in the timed call, even though
  // this comparison consumes only the two fields that previously scanned RAM.
  Ram::Metrics (*volatile inspect_metrics)(const Ram&) = [](const Ram& ram) { return ram.metrics(); };
  std::cout << "pages,delta_pages,delta_bytes,basis_page_bytes,metric_samples,metrics_ns_per_call,"
               "scan_samples,reference_scan_ns_per_call\n";
  for (const auto pages : {std::size_t{1024}, std::size_t{65536}, std::size_t{1048576}}) {
    Ram ram(pages * page_size, pages * 72);
    ram.enable_compact_writes();
    ram.fill(0, 0x3c, pages * page_size);
    for (std::size_t i = 0; i < pages; i += 97) ram.write_byte(i * page_size + 3, 0xa5);
    check_delta_metrics(ram, "benchmark metrics differ from the original full scan");
    const auto metrics = ram.metrics();
    for (unsigned warmup = 0; warmup < 5000; ++warmup) {
      std::atomic_signal_fence(std::memory_order_seq_cst);
      checksum += inspect_metrics(ram).pattern_delta_bytes;
    }
    const auto measure = [&](std::size_t count, const auto& inspect) {
      const auto start = Clock::now();
      for (std::size_t i = 0; i < count; ++i) {
        // Prevent loop-invariant hoisting of the read-only reference scan.
        std::atomic_signal_fence(std::memory_order_seq_cst);
        checksum += inspect();
      }
      return std::chrono::duration<double, std::nano>(Clock::now() - start).count() / count;
    };
    const auto metric_ns = measure(metric_samples, [&] {
      const auto current = inspect_metrics(ram);
      return current.pattern_delta_pages + current.pattern_delta_bytes;
    });
    const auto scan_ns = measure(scan_samples, [&] {
      const auto reference = cosmic_pc::EtherStateRamMetricsTestAccess::scan(ram, false);
      return reference.pages + reference.bytes;
    });
    std::cout << pages << ',' << metrics.pattern_delta_pages << ',' << metrics.pattern_delta_bytes << ','
              << cosmic_pc::EtherStateRamMetricsTestAccess::basis_page_bytes() << ',' << metric_samples << ','
              << metric_ns << ',' << scan_samples << ',' << scan_ns << '\n';
  }
  if (!checksum) throw std::runtime_error("benchmark results were not consumed");
}

void test_pressure_and_reference() {
  constexpr auto bytes = 12 * page_size;
  Ram ram(bytes, 3 * page_size);
  auto backing = std::make_unique<Backing>();
  auto* host = backing.get();
  ram.attach_page_backing(std::move(backing));
  std::vector<std::uint8_t> reference(bytes), actual(bytes);
  std::mt19937 random(91371);
  for (unsigned step = 0; step < 500; ++step) {
    const auto at = static_cast<std::size_t>(random() % bytes);
    const auto count = std::min<std::size_t>(1 + random() % 7000, bytes - at);
    if (step % 3 == 0) {
      const auto value = static_cast<std::uint8_t>(random());
      ram.fill(at, value, count);
      std::fill_n(reference.begin() + at, count, value);
    } else {
      std::vector<std::uint8_t> data(count);
      for (auto& byte : data) byte = static_cast<std::uint8_t>(random());
      ram.write_block(at, data.data(), data.size());
      std::copy(data.begin(), data.end(), reference.begin() + at);
    }
    if (step % 11 == 0) ram.compact_repeating_pages(4);
    check_delta_metrics(ram, "delta metrics: randomized pressure/compaction transition");
    if (step % 17 == 0) {
      ram.read_block(0, actual.data(), actual.size());
      need(actual == reference, "state RAM diverged from dense reference under pressure");
      need(ram.allocated_bytes() <= ram.budget_bytes(), "resident state budget exceeded");
    }
  }
  need(host->writes > 0 && ram.metrics().backing_reads > 0, "pressure fixture never used backing");
  ram.read_block(0, actual.data(), actual.size());
  need(actual == reference, "final pressured memory differs");
  std::array<std::vector<std::uint8_t>, 3> parallel;
  std::array<std::thread, 3> readers;
  for (std::size_t i = 0; i < readers.size(); ++i) {
    parallel[i].resize(bytes);
    readers[i] = std::thread([&, i] { ram.read_block(0, parallel[i].data(), bytes); });
  }
  for (auto& reader : readers) reader.join();
  for (const auto& result : parallel) need(result == reference, "parallel backing read diverged");
  ram.set_backing_read_timing_enabled(true);
  ram.reset_zero();
  need(ram.allocated_bytes() == 0 && host->pages.empty() && ram.pressure_metrics().backing_timing_enabled,
       "reset lost instrumentation configuration or retained backing");
}

void test_periodic_compaction_budget() {
  Ram ram(8 * page_size, 8 * page_size);
  ram.write_byte(0, 0xc1);
  ram.write_byte(page_size, 0x92);
  std::array<std::uint8_t, page_size> contents{};
  ram.write_block(2 * page_size, contents.data(), contents.size());
  contents.fill(0x7b);
  ram.write_block(3 * page_size, contents.data(), contents.size());
  ram.fill(4 * page_size, 0x5f, page_size);
  need(ram.allocated_pages() == 4 && ram.pattern_pages() == 1,
       "full-page fill must remain immediately compact");

  std::size_t visited = 0;
  need(ram.compact_repeating_pages(2, &visited) == 0 && visited == 2,
       "periodic compaction exceeded its visit budget or compressed deltas");
  {
    const auto pins = ram.pin_writes();
    need(ram.compact_repeating_pages(2, &visited) == 0 && visited == 0,
         "periodic compaction ran inside a write journal");
  }
  need(ram.compact_repeating_pages(2, &visited) == 2 && visited == 2 &&
           ram.allocated_pages() == 2 && ram.pattern_pages() == 2,
       "periodic compaction did not resume from the first unvisited slot");
  std::array<std::uint8_t, 3 * page_size> actual{};
  ram.read_block(2 * page_size, actual.data(), actual.size());
  need(std::equal(contents.begin(), contents.end(), actual.begin() + page_size) &&
           actual.front() == 0 && actual.back() == 0x5f,
       "compacting a repeating or all-zero page changed guest contents");
  ram.write_block(0, contents.data(), contents.size());
  need(ram.compact_repeating_pages(2, &visited) == 1 && visited == 2 &&
           ram.read_byte(0) == 0x7b && ram.read_byte(page_size) == 0x92,
       "sweep failed to wrap its cursor and revisit a rewritten page");
}

void test_failures_pins_and_clean_reclaim() {
  Ram ram(4 * page_size, 2 * page_size);
  auto backing = std::make_unique<Backing>();
  auto* host = backing.get(); ram.attach_page_backing(std::move(backing));
  const auto data = varied(7);
  ram.write_block(0, data.data(), data.size());
  ram.write_block(page_size, data.data(), data.size());
  {
    const auto pins = ram.pin_writes();
    ram.prepare_write(0, 2 * page_size);
    ram.write_byte(0, 91); ram.write_byte(page_size, 92);
    rejects([&] { ram.write_block(2 * page_size, data.data(), data.size()); }, "pinned writes were evicted");
    need(ram.restore_byte(0, data[0]) && ram.restore_byte(page_size, data[0]), "pinned rollback failed");
  }
  host->fail_write = true;
  rejects([&] { ram.write_block(2 * page_size, data.data(), data.size()); }, "backing failure was swallowed");
  need(ram.read_byte(0) == data[0] && ram.read_byte(page_size) == data[0] && ram.read_byte(2 * page_size) == 0,
       "backing failure changed committed bytes");
  const auto failed = ram.prepare_reclaim(2, Ram::ReclaimClock::time_point::max());
  need(failed.backing_failed && ram.allocated_pages() == 2, "failed prewrite damaged authority");
  host->fail_write = false;
  const auto ready = ram.prepare_reclaim(2, Ram::ReclaimClock::time_point::max());
  need(ready.backed_pages == 2 && ram.clean_backing_pages() == 2, "clean reclaim preparation");
  const auto writes = host->writes;
  need(ram.adjust_payload_budget(page_size, 0, Ram::ReclaimClock::time_point::max(), 1) ==
       Ram::BudgetAdjustment::Applied, "clean reclaim did not apply lower budget");
  need(host->writes == writes && ram.read_byte(0) == data[0], "clean reclaim rewrote backing or lost data");
}

void test_incremental_reclaim_preparation() {
  constexpr auto compact_prefix = 4 * cosmic_pc::SparseRam::kPagesPerTable;
  constexpr auto first_dense = compact_prefix + 8;
  Ram ram((first_dense + 2) * page_size, 8 * page_size);
  auto backing = std::make_unique<Backing>();
  auto* host = backing.get();
  ram.attach_page_backing(std::move(backing));
  host->prepare_limit = 1;
  ram.fill(0, 0x65, compact_prefix * page_size);
  const auto first = varied(19), second = varied(39);
  ram.write_block(first_dense * page_size, first.data(), first.size());
  ram.write_block((first_dense + 1) * page_size, second.data(), second.size());

  const auto no_deadline = Ram::ReclaimClock::time_point::max();
  const auto skipped = ram.prepare_reclaim(2, no_deadline);
  need(!skipped.dense_pages && !skipped.backed_pages && host->pages.empty(),
       "preparation exceeded its bound when walking compact states");
  const auto partial = ram.prepare_reclaim(2, no_deadline);
  need(partial.dense_pages == 2 && partial.backed_pages == 1 && host->pages.at(first_dense) == first,
       "preparation did not resume at high RAM or honor the committed prefix");
  const auto resumed = ram.prepare_reclaim(2, no_deadline);
  need(resumed.dense_pages == 1 && resumed.backed_pages == 1 && host->pages.at(first_dense + 1) == second &&
           ram.clean_backing_pages() == 2,
       "partial prewrite did not resume with the uncommitted page");
  need(ram.read_byte(0) == 0x65 && ram.read_byte(first_dense * page_size) == first[0] &&
           ram.read_byte((first_dense + 1) * page_size) == second[0],
       "backing preparation changed ordinary RAM");
}

void test_indexed_clean_reclamation() {
  constexpr auto compact_prefix = 4 * cosmic_pc::SparseRam::kPagesPerTable;
  constexpr auto first = compact_prefix + 4;
  Ram ram((first + 10) * page_size, compact_prefix * Ram::kPatternSize + 5 * page_size);
  auto backing = std::make_unique<Backing>();
  auto* host = backing.get();
  ram.attach_page_backing(std::move(backing));
  ram.fill(0, 0x65, compact_prefix * page_size);
  for (unsigned index = 0; index < 5; ++index) {
    const auto bytes = varied(index);
    ram.write_block((first + 2 * index) * page_size, bytes.data(), bytes.size());
  }
  const auto deadline = Ram::ReclaimClock::time_point::max();
  for (unsigned batch = 0; batch < 4 && ram.clean_backing_pages() < 5; ++batch)
    ram.prepare_reclaim(5, deadline);
  need(ram.clean_backing_pages() == 5 && host->writes == 5,
       "clean index must track sparse high pages prepared after a compact prefix");

  constexpr auto pinned = first * page_size;
  constexpr auto excluded = (first + 2) * page_size;
  const std::array<std::uint8_t, 8> crossing{{0x91, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98}};
  {
    const auto pins = ram.pin_writes();
    ram.prepare_write(pinned, page_size);
    ram.write_block(excluded + page_size - 4, crossing.data(), crossing.size());
    need(ram.resident_span(pinned, page_size) && ram.resident_span(excluded, page_size),
         "indexed clean victim selection displaced pinned or excluded pages");
  }
  std::array<std::uint8_t, crossing.size()> restored_crossing{};
  ram.read_block(excluded + page_size - 4, restored_crossing.data(), restored_crossing.size());
  const auto metrics = ram.metrics();
  need(restored_crossing == crossing && metrics.backing_clean_pages == 3 &&
           metrics.backing_clean_reclaims == 1 && metrics.spilled_pages == 1 && host->writes == 5,
       "clean index did not reduce forced reclaim without writing or preserve the cross-page store");

  auto expected_excluded = varied(1);
  std::copy_n(crossing.begin(), 4, expected_excluded.end() - 4);
  for (unsigned index = 0; index < 5; ++index) {
    auto expected = index == 1 ? expected_excluded : varied(index);
    Page restored{};
    ram.read_block((first + 2 * index) * page_size, restored.data(), restored.size());
    need(restored == expected, "clean victim selection restored a stale guest value");
  }

  ram.fill(pinned, 0, page_size);
  need(ram.clean_backing_pages() == 2 && !host->pages.count(first),
       "erasing a clean page left its backing or its index entry live");
  const auto target = ram.allocated_bytes() - page_size;
  need(ram.adjust_payload_budget(target, 0, deadline, 1) == Ram::BudgetAdjustment::Applied &&
           ram.clean_backing_pages() == 1 && host->writes == 5,
       "paced maintenance did not reuse one remaining indexed clean page");
  ram.reset_zero();
  need(ram.clean_backing_pages() == 0 && ram.allocated_bytes() == 0 && host->pages.empty(),
       "reset retained indexed clean pages or backing copies");

  constexpr std::uint64_t pattern = 0x2222222222222222ULL;
  need(ram.try_fill_repeating_page(pinned, pattern) &&
           ram.adjust_payload_budget(0, 1) == Ram::BudgetAdjustment::Applied &&
           ram.adjust_payload_budget(2 * page_size, 0) == Ram::BudgetAdjustment::Applied,
       "could not create a backed compact page for promotion");
  ram.prepare_write(pinned, page_size);
  need(ram.clean_backing_pages() == 1 && ram.compact_exact_repeating_page(pinned) &&
           ram.clean_backing_pages() == 0 && !host->pages.count(first) && ram.read_byte(pinned) == 0x22,
       "compacting a promoted clean page retained stale indexing or altered data");
}

void test_staged_group_reclaim() {
  Ram ram(32 * page_size, 16 * page_size);
  auto backing = std::make_unique<Backing>();
  auto* host = backing.get();
  host->grouped = true;
  host->group_limit = 2;
  ram.attach_page_backing(std::move(backing));
  for (unsigned page = 0; page < 8; ++page) {
    const auto bytes = varied(page);
    ram.write_block(page * page_size, bytes.data(), bytes.size());
  }
  const auto prepare = ram.prepare_reclaim(1, Ram::ReclaimClock::time_point::max());
  need(prepare.backed_pages == 1 && host->writes == 1, "clean reclaim fixture failed to prewrite a page");
  const auto deadline = [] { return Ram::ReclaimClock::now() + std::chrono::seconds(1); };
  const auto first = ram.adjust_payload_budget(0, 4, deadline(), 1);
  need(first == Ram::BudgetAdjustment::Reclaiming && host->group_sizes == std::vector<std::size_t>{4} &&
           host->writes == 3 && ram.spilled_pages() == 3 && ram.clean_backing_pages() == 0,
       "paced reclaim did not release clean backing and the dirty group's committed prefix");
  need(ram.allocated_bytes() == 5 * page_size && ram.budget_bytes() == 7 * page_size &&
           host->paced_starts == 1 && host->paced_ends == 1 && !host->paced,
       "partial progress did not restrict paused admission or close the paced scope");

  host->fail_write = true;
  bool reported = false;
  try { (void)ram.adjust_payload_budget(0, 4, deadline()); }
  catch (const std::runtime_error& error) { reported = std::string(error.what()) == "injected group write failure"; }
  need(reported && ram.allocated_bytes() == 5 * page_size && ram.spilled_pages() == 3 &&
           host->paced_starts == 2 && host->paced_ends == 2 && !host->paced,
       "failed pressure write hid its error, dropped resident data or leaked the paced scope");
  host->fail_write = false;
  host->group_limit = Backing::kMaxWritePages;
  need(ram.adjust_payload_budget(0, 8, deadline()) == Ram::BudgetAdjustment::Applied &&
           ram.allocated_bytes() == 0 && ram.budget_bytes() == 0 && ram.spilled_pages() == 8,
       "staged pressure did not resume and publish the exact final cap");
  for (unsigned page = 0; page < 8; ++page) {
    Page restored{};
    ram.read_block(page * page_size, restored.data(), restored.size());
    need(restored == varied(page), "pressure writes changed guest bytes");
  }
}

void test_compact_budget_and_fill_preflight() {
  Ram edges(4 * page_size, page_size);
  rejects([&] { edges.fill(page_size - 1, 0x5a, page_size + 2); },
          "separate fill edges lost their prepared pins under pressure");
  need(edges.read_byte(page_size - 1) == 0 && edges.read_byte(2 * page_size) == 0,
       "failed fill preflight changed guest bytes");

  Ram ram(20 * page_size, 4 * page_size);
  auto backing = std::make_unique<Backing>(); auto* host = backing.get();
  ram.attach_page_backing(std::move(backing));
  for (unsigned i = 0; i < 20; ++i) {
    const std::uint32_t first = 0x12120000U + i, last = 0xaabbcc00U + i;
    ram.write_block(i * page_size, reinterpret_cast<const std::uint8_t*>(&first), sizeof(first));
    ram.write_block((i + 1) * page_size - sizeof(last),
                    reinterpret_cast<const std::uint8_t*>(&last), sizeof(last));
  }
  constexpr auto compact_bytes = 20 * (8 + 2 * 10);
  need(ram.adjust_payload_budget(compact_bytes, 20) == Ram::BudgetAdjustment::Applied,
       "packed basis deltas did not fit the exact resident budget");
  const auto compact = ram.metrics();
  need(compact.allocated_bytes == compact_bytes && compact.pattern_delta_bytes == compact_bytes &&
       compact.pattern_delta_pages == 20 && host->writes == 0,
       "delta accounting hid padding or unnecessarily used backing");
  need(ram.adjust_payload_budget(0, 20) == Ram::BudgetAdjustment::Applied && host->pages.size() == 20,
       "complete compact states were not transferable to backing");
  for (unsigned i = 0; i < 20; ++i) {
    std::uint32_t first{}, last{};
    ram.read_block(i * page_size, reinterpret_cast<std::uint8_t*>(&first), sizeof(first));
    ram.read_block((i + 1) * page_size - sizeof(last), reinterpret_cast<std::uint8_t*>(&last), sizeof(last));
    need(first == 0x12120000U + i && last == 0xaabbcc00U + i,
         "packed state changed during backing transfer");
  }
}

void test_implicit_zero_fill_inside_journal() {
  constexpr std::uint64_t image_bytes = 7680ULL * 4320 * 4;
  Ram ram(2 * image_bytes, 2 * page_size);
  auto backing = std::make_unique<Backing>(); ram.attach_page_backing(std::move(backing));
  ram.write_byte(0, 41);
  {
    const auto pins = ram.pin_writes();
    ram.prepare_write(0, 1);
    const auto before = ram.allocated_bytes();
    ram.fill(0, 0, image_bytes);
    need(ram.allocated_bytes() == before && ram.read_byte(image_bytes - 1) == 0,
         "pinned zero fill materialized the untouched 8K image");
    need(ram.restore_byte(0, 41) && ram.read_byte(0) == 41,
         "implicit zero fill released a journal's resident rollback page");
    ram.prepare_write(page_size, 1);
    bool contextual = false;
    try { ram.write_byte(2 * page_size, 99); }
    catch (const Ram::BudgetExceeded& error) {
      contextual = std::string(error.what()).find("budget exceeded") != std::string::npos &&
          std::string(error.what()).find("unpinned") != std::string::npos;
    }
    need(contextual, "budget failure lost its recognizable context or pin cause");
  }
}

void test_seeded_redundant_partial_fill() {
  constexpr std::uint64_t target = 2 * page_size;
  Fabric ram(64ULL << 30, 8 * page_size);
  ram.configure_seeded_field(0, page_size, true);
  need(ram.try_fill_repeating_page(target, 0), "could not establish a uniform zero page");
  const auto payload = ram.allocated_bytes();
  ram.enable_code_page_versions(true);
  const auto version = ram.watch_code_page(target);
  ram.watch_page_table(target);
  ram.fill(target + 128, 0, 256);
  Page actual{}, expected{};
  ram.read_block(target, actual.data(), actual.size());
  need(actual == expected && ram.allocated_bytes() == payload,
       "redundant partial zero fill allocated a dense page");
  const auto redundant = ram.range_rule_stats();
  need(redundant.partial_uniform_redundant_bytes == 256 && !redundant.zero_suffix_rule_pages,
       "redundant fill was confused with a first-time page clear");
  need(version != 0 && ram.code_page_version(target) != version && !ram.page_table_epoch(),
       "redundant partial fill skipped fabric write notifications");

  // A generated page, a guest correction and a media reference each take
  // precedence over the field default. Preserve every byte outside the fill.
  const auto generated = target + page_size;
  ram.read_block(generated, expected.data(), expected.size());
  need(std::any_of(expected.begin(), expected.begin() + 256, [](auto b) { return b != 0; }),
       "generated page unexpectedly started with zeros");
  std::fill_n(expected.begin(), 256, 0);
  ram.fill(generated, 0, 256);
  ram.read_block(generated, actual.data(), actual.size());
  need(actual == expected, "partial zero fill changed the wrong generated bytes");

  ram.write_byte(target + 147, 0xe2);
  ram.write_byte(target + 383, 0x71);
  ram.fill(target + 128, 0, 255);
  need(!ram.read_byte(target + 147) && ram.read_byte(target + 383) == 0x71,
       "field default hid a guest correction");

  const auto media = varied(59);
  need(ram.attach_readonly_media(media.size(), [&](auto offset, auto* dest, auto count) {
    if (offset > media.size() || count > media.size() - offset) return false;
    std::memcpy(dest, media.data() + offset, count);
    return true;
  }), "could not attach partial-fill media fixture");
  ram.write_block(target, media.data(), media.size());
  need(ram.reference_media_transfer(target, 0, media.data(), media.size()) == 1,
       "could not install a partial-fill media reference");
  expected = media;
  std::fill_n(expected.begin() + 128, 256, 0);
  ram.fill(target + 128, 0, 256);
  ram.read_block(target, actual.data(), actual.size());
  need(actual == expected, "partial zero fill did not copy on write from media");

  // Each end of a three-page fill must be classified independently.
  for (bool match_first : {false, true}) {
    Ram edges(3 * page_size, page_size);
    edges.configure_seeded_field(17, 0, true);
    const auto matching = match_first ? 0 : 2 * page_size;
    need(edges.try_fill_repeating_page(matching, 0), "could not establish matching edge");
    std::array<std::uint8_t, 3 * page_size> before{}, result{};
    edges.read_block(0, before.data(), before.size());
    std::fill(before.begin() + 128, before.end() - 128, 0);
    edges.fill(128, 0, result.size() - 256);
    edges.read_block(0, result.data(), result.size());
    need(result == before, "mixed seeded edges lost bytes around a full-page fill");
  }

  Ram coherent(4 * page_size, 4 * page_size);
  coherent.configure_seeded_field(17, coherent.size(), true);
  auto cells = std::make_shared<Cells>();
  coherent.attach_quantum_authority(cells);
  const auto at = cells->base;
  coherent.bind_quantum_byte(at, [&](auto value) { cells->bind(at, value); });
  cells->write({{at, 0x42}});
  coherent.fill(at - 1, 0, 3);
  need(cells->read(at) == 0 && coherent.read_byte(at) == 0,
       "matching field skipped the quantum cell's write");
}

enum class ZeroPrefixWrite { Fill, VectorStores };

void test_seeded_zero_page_completion(ZeroPrefixWrite prefix_write) {
  constexpr auto target = 2 * page_size;
  constexpr std::size_t prefix = 128;
  std::array<std::uint8_t, 3 * page_size> expected{}, actual{};
  for (const bool nonzero_prefix : {false, true}) {
    Fabric ram(64ULL << 30, 8 * page_size);
    ram.configure_seeded_field(57, page_size, true);
    ram.read_block(target - page_size, expected.data(), expected.size());
    std::fill_n(expected.begin() + page_size, page_size, 0);
    if (prefix_write == ZeroPrefixWrite::VectorStores) {
      const std::array<std::uint8_t, 16> xmm0{};
      for (std::size_t offset = 0; offset < prefix; offset += xmm0.size())
        ram.write_block(target + offset, xmm0.data(), xmm0.size());
    } else {
      ram.fill(target, 0, prefix);
    }
    if (nonzero_prefix) {
      ram.write_byte(target + prefix - 1, 0x59);
      expected[page_size + prefix - 1] = 0x59;
    }
    if (prefix_write == ZeroPrefixWrite::VectorStores) {
      need(ram.allocated_bytes() > 0 && ram.allocated_bytes() < page_size &&
               !ram.resident_read_view(target, prefix).bytes,
           "eight XMM-sized writes did not establish a compact prefix");
    } else {
      need(ram.allocated_bytes() == page_size, "seeded partial overwrite did not use a dense page");
    }
    ram.enable_code_page_versions(true);
    const auto version = ram.watch_code_page(target);
    const auto before = ram.range_rule_stats();
    ram.fill(target + prefix, 0, page_size - prefix);
    const auto after = ram.range_rule_stats();
    ram.read_block(target - page_size, actual.data(), actual.size());
    need(actual == expected, "finishing a seeded zero page lost bytes inside or around it");
    need(ram.code_page_version(target) != version, "final zero suffix skipped code invalidation");
    const auto completed = nonzero_prefix ? 0U : 1U;
    need((nonzero_prefix || ram.allocated_bytes() == 0) &&
             after.zero_suffix_rule_pages - before.zero_suffix_rule_pages == completed &&
             after.zero_suffix_rule_bytes - before.zero_suffix_rule_bytes == completed * (page_size - prefix) &&
             after.partial_uniform_redundant_bytes == before.partial_uniform_redundant_bytes,
         "seeded zero suffix did not distinguish a completed zero page from a changed prefix");
  }
}

void test_full_overwrite_and_lazy_shared_cache() {
  constexpr std::size_t rows = 96, rounds = 12;
  constexpr std::uint64_t mib = 1024 * 1024;
  for (auto policy : {Ram::BackingCachePolicy::Fixed, Ram::BackingCachePolicy::Adaptive}) {
    Ram ram(128 * page_size, 64 * mib);
    auto backing = std::make_unique<Backing>(); auto* host = backing.get();
    ram.attach_page_backing(std::move(backing), policy);
    need(ram.backing_cache_bytes() == 0, "cache eagerly allocated unused decoded payload");
    for (unsigned row = 0; row < rows; ++row) {
      const auto data = varied(row);
      ram.write_block(row * page_size, data.data(), data.size());
    }
    need(ram.adjust_payload_budget(0, rows) == Ram::BudgetAdjustment::Applied &&
         ram.adjust_payload_budget(64 * mib, 0) == Ram::BudgetAdjustment::Applied,
         "shared-cache fixture did not spill and restore the resident budget");
    Page result;
    for (unsigned round = 0; round < rounds; ++round)
      for (unsigned pass = 0; pass < 3; ++pass)
        for (unsigned row = 0; row < rows; ++row) {
          ram.read_block(row * page_size, result.data(), pass == 1 ? page_size : 4);
          need(result[0] == varied(row)[0], "shared-cache read changed guest bytes");
        }
    const auto before = ram.metrics();
    if (policy == Ram::BackingCachePolicy::Adaptive) {
      need(before.backing_reads == rows && before.backing_cache_hits == 3 * rows * rounds - rows &&
           before.backing_cache_bytes == rows * page_size &&
           before.backing_cache_capacity_bytes == 128 * page_size,
           "adaptive cache did not distinguish used payload from reserved capacity");
      need(ram.adjust_payload_budget(16 * mib, 0) == Ram::BudgetAdjustment::Applied &&
           ram.backing_cache_bytes() > 0 && ram.backing_cache_bytes() <= 128 * 1024 &&
           ram.metrics().backing_cache_capacity_bytes == 128 * 1024,
           "cache shrink did not retain valid pages within its reserved capacity");
    } else need(before.backing_reads == 3 * rows * rounds, "fixed cache did not exercise misses");
    auto replacement = varied(129);
    host->fail_read = true;
    ram.write_block(0, replacement.data(), replacement.size());
    host->fail_read = false;
    need(ram.metrics().backing_reads == before.backing_reads &&
         ram.metrics().backing_overwrite_pages == 1 && !host->pages.count(0),
         "full overwrite recovered or retained the obsolete backed page");
    ram.read_block(0, result.data(), result.size());
    need(result == replacement, "full overwrite did not publish its replacement");
  }

  // Recovering a partial suffix can fail after a complete prefix is staged.
  // The complete old page must stay authoritative until all preflight succeeds.
  Ram ram(3 * page_size, 3 * page_size);
  auto backing = std::make_unique<Backing>(); auto* host = backing.get();
  ram.attach_page_backing(std::move(backing));
  const auto first = varied(1), second = varied(2);
  ram.write_block(0, first.data(), first.size());
  ram.write_block(page_size, second.data(), second.size());
  need(ram.adjust_payload_budget(0, 2) == Ram::BudgetAdjustment::Applied &&
       ram.adjust_payload_budget(3 * page_size, 0) == Ram::BudgetAdjustment::Applied,
       "overwrite failure fixture");
  std::vector<std::uint8_t> replacement(2 * page_size - 1, 0xa7);
  host->fail_read = true;
  rejects([&] { ram.write_block(0, replacement.data(), replacement.size()); },
          "partial recovery failure did not reject a mixed overwrite");
  host->fail_read = false;
  Page recovered;
  ram.read_block(0, recovered.data(), recovered.size());
  need(recovered == first && ram.metrics().backing_overwrite_pages == 0 && host->pages.count(0),
       "failed preflight discarded or published its full-page candidate");
  ram.read_block(page_size, recovered.data(), recovered.size());
  need(recovered == second, "failed preflight altered its partial suffix");

  // Quantum rejection must retain the complete old page even when the caller
  // offers a full replacement and requests no classical undo operand.
  Ram coherent(2 * page_size, 2 * page_size);
  auto quantum_backing = std::make_unique<Backing>(); auto* quantum_host = quantum_backing.get();
  coherent.attach_page_backing(std::move(quantum_backing));
  auto cells = std::make_shared<Cells>(); coherent.attach_quantum_authority(cells);
  coherent.write_block(0, first.data(), first.size());
  coherent.bind_quantum_byte(cells->base, [&](std::uint8_t value) { cells->bind(cells->base, value); });
  need(coherent.adjust_payload_budget(0, 2) == Ram::BudgetAdjustment::Applied &&
       coherent.adjust_payload_budget(2 * page_size, 0) == Ram::BudgetAdjustment::Applied,
       "coherent full overwrite fixture");
  cells->fail_store = true;
  rejects([&] { coherent.write_block(0, second.data(), second.size()); },
          "full replacement bypassed quantum rejection");
  cells->fail_store = false;
  coherent.read_block(0, recovered.data(), recovered.size());
  need(recovered == first && coherent.metrics().backing_overwrite_pages == 0 && quantum_host->pages.count(0),
       "quantum failure discarded the previous full-page authority");
}

void test_decoded_cache_hints() {
  constexpr std::size_t mib = 1024 * 1024;
  // Pages 0 and 2056 share the current decoded-cache hint bucket.
  constexpr std::uint64_t colliding_page = 2056;
  constexpr auto colliding = colliding_page * page_size;
  constexpr unsigned regular = 39;
  Ram ram(colliding + page_size, 32 * mib);
  auto backing = std::make_unique<Backing>();
  auto* host = backing.get();
  ram.attach_page_backing(std::move(backing), Ram::BackingCachePolicy::Adaptive);
  for (unsigned index = 0; index < regular; ++index) {
    const auto data = varied(index);
    ram.write_block(index * page_size, data.data(), data.size());
  }
  const auto collision_data = varied(0xa7);
  ram.write_block(colliding, collision_data.data(), collision_data.size());
  need(ram.adjust_payload_budget(0, regular + 1) == Ram::BudgetAdjustment::Applied &&
           ram.adjust_payload_budget(32 * mib, 0) == Ram::BudgetAdjustment::Applied,
       "decoded cache collision fixture did not spill its pages");
  for (unsigned index = 0; index < regular; ++index)
    need(ram.read_byte(index * page_size) == varied(index).front(), "warm cache read returned a different tag");

  Page restored{};
  ram.read_block(colliding, restored.data(), restored.size());
  need(restored == collision_data, "cache missed the colliding tag's contents");
  const auto reads = ram.metrics().backing_reads;
  for (unsigned iteration = 0; iteration < 8; ++iteration) {
    need(ram.read_byte(0) == varied(0).front(), "colliding hint redirected the first page");
    ram.read_block(colliding, restored.data(), restored.size());
    need(restored == collision_data, "colliding hint redirected a later cache hit");
  }
  need(ram.metrics().backing_reads == reads && ram.metrics().backing_cache_hits == 16,
       "tag collisions must keep both decoded pages as cache hits");
  need(ram.adjust_payload_budget(16 * mib, 0) == Ram::BudgetAdjustment::Applied &&
           ram.read_byte(0) == varied(0).front() && ram.read_byte(colliding) == collision_data.front() &&
           ram.metrics().backing_reads == reads,
       "shrinking and reordering decoded cache entries lost a hot tag or its contents");
  host->fail_read = true;
  rejects([&] { (void)ram.read_byte(page_size); }, "decoded cache resize kept a cold page ahead of hotter tags");
  need(ram.read_byte(colliding) == collision_data.front() && ram.metrics().backing_reads == reads,
       "a failed backing read published an invalid cache replacement");

  Ram dirty(colliding + page_size, 3 * page_size);
  auto dirty_backing = std::make_unique<Backing>();
  auto* dirty_host = dirty_backing.get();
  dirty.attach_page_backing(std::move(dirty_backing));
  const auto previous = varied(3), current = varied(99);
  dirty.write_block(0, previous.data(), previous.size());
  dirty.write_block(colliding, collision_data.data(), collision_data.size());
  need(dirty.adjust_payload_budget(0, 2) == Ram::BudgetAdjustment::Applied &&
           dirty.read_byte(0) == previous.front() && dirty.read_byte(0) == previous.front() &&
           dirty.read_byte(colliding) == collision_data.front() &&
           dirty.adjust_payload_budget(3 * page_size, 0) == Ram::BudgetAdjustment::Applied,
       "could not warm colliding decoded lines before writing");
  dirty_host->fail_read = true;
  for (unsigned offset = 0; offset < current.size(); offset += 4)
    dirty.write_block(page_size + offset, current.data() + offset, 4);
  need(dirty.read_byte(0) == previous.front() && dirty.read_byte(colliding) == collision_data.front(),
       "ordinary dirty writes displaced an unrelated decoded cache line");
  dirty.write_block(1, current.data() + 1, current.size() - 1);
  auto changed = current;
  changed[0] = previous.front();
  dirty.read_block(0, restored.data(), restored.size());
  need(restored == changed && !dirty_host->pages.count(0),
       "the first write after promotion left a stale clean copy or damaged unwritten bytes");
  dirty_host->fail_read = false;
  need(dirty.adjust_payload_budget(0, 2) == Ram::BudgetAdjustment::Applied,
       "could not write back the replacement page");
  dirty.read_block(0, restored.data(), restored.size());
  need(restored == changed && dirty.read_byte(colliding) == collision_data.front() &&
           dirty.metrics().backing_reads == 3,
       "a stale decoded cache line survived promotion, mutation, and eviction");
  need(dirty.adjust_payload_budget(3 * page_size, 0) == Ram::BudgetAdjustment::Applied,
       "could not restore the budget for a fully overwritten page");
  dirty.write_block(0, current.data(), current.size());
  need(dirty.adjust_payload_budget(0, 1) == Ram::BudgetAdjustment::Applied,
       "could not write back the fully replaced page");
  dirty.read_block(0, restored.data(), restored.size());
  need(restored == current && dirty.metrics().backing_reads == 4,
       "a stale decoded-cache hint survived a full write and eviction");
  need(dirty.adjust_payload_budget(3 * page_size, 0) == Ram::BudgetAdjustment::Applied &&
           dirty.try_fill_repeating_page(colliding, 0x8181818181818181ULL) &&
           dirty.read_byte(colliding) == 0x81 && !dirty_host->pages.count(colliding_page),
       "replacing a spilled page with a repeating rule retained obsolete backing bytes");
  dirty.reset_zero();
  need(dirty.read_byte(0) == 0 && dirty.backing_cache_bytes() == 0,
       "reset retained cached data or an address hint");
}

void test_resident_point_lookup() {
  Fabric ram(64ULL << 30, 4 * page_size);
  // These guest page numbers collide in the point-lookup table.
  constexpr auto alias = 1025ULL * page_size;
  constexpr auto high = (64ULL << 30) - page_size;
  const auto low_data = varied(6), alias_data = varied(91), high_data = varied(122);
  ram.write_block(0, low_data.data(), page_size);
  ram.write_block(alias, alias_data.data(), page_size);
  ram.write_block(high, high_data.data(), page_size);

  std::array<bool, 2> valid{};
  std::array<std::thread, 2> readers;
  for (unsigned i = 0; i < readers.size(); ++i) {
    readers[i] = std::thread([&, i] {
      const auto address = i == 0 ? 0 : alias;
      const auto& expected = i == 0 ? low_data : alias_data;
      Page restored{};
      valid[i] = true;
      for (unsigned pass = 0; pass < 256; ++pass) {
        ram.read_parallel_ram_block(address, restored.data(), restored.size());
        valid[i] = valid[i] && restored == expected;
      }
    });
  }
  for (auto& reader : readers) reader.join();
  need(valid[0] && valid[1], "parallel point hints redirected a colliding guest page");
  need(ram.read_byte(high + 19) == high_data[19], "the highest logical page has the wrong tag");

  constexpr std::size_t offset = 93;
  const std::array<std::uint8_t, 4> source{0x13, 0x14, 0x15, 0x16};
  std::array<std::uint8_t, 4> previous{};
  {
    const auto pins = ram.pin_writes();
    ram.write_ram_block_with_previous(high + offset, source.data(), previous.data(), source.size());
    need(std::equal(previous.begin(), previous.end(), high_data.begin() + offset) &&
             ram.read_byte(high + offset) == source.front(),
         "dense write did not capture old bytes and publish the new word");
    for (unsigned i = 0; i < previous.size(); ++i)
      need(ram.restore_byte(high + offset + i, previous[i]), "ordinary rollback rejected the dense page");
  }
  Page restored{};
  ram.read_block(high, restored.data(), restored.size());
  need(restored == high_data, "ordinary rollback missed a byte of the dense operand");

  need(ram.read_byte(alias + 19) == alias_data[19], "wrong value immediately before erasing a hinted page");
  ram.fill(alias, 0, page_size);
  need(ram.read_byte(alias + 19) == 0 && ram.read_byte(19) == low_data[19],
       "erasing a hinted page changed a colliding page or kept freed bytes");
  ram.write_block(alias, high_data.data(), high_data.size());
  need(ram.read_byte(alias + 19) == high_data[19] && ram.read_byte(19) == low_data[19],
       "recreating an erased page reused its previous identity or bytes");
  ram.fill(high, 0x72, page_size);
  need(ram.read_byte(high + offset) == 0x72 && !ram.resident_ram_span(high, 1),
       "a compacted hinted page returned its old resident state");
  ram.reset_zero();
  need(ram.read_byte(19) == 0 && ram.read_byte(alias + 19) == 0 && ram.read_byte(high + offset) == 0,
       "RAM reset left entries in the point lookup table");
}

void test_shared_basis_projections() {
  constexpr std::uint64_t logical = 64ULL << 30;
  constexpr auto target = logical - page_size;
  const auto initial = varied(83);
  Fabric ram(logical, 3 * page_size);
  ram.write_block(0, initial.data(), initial.size());
  ram.enable_code_page_versions(true);
  const auto version = ram.watch_code_page(target);
  need(version && ram.try_copy_to_implicit_page(0, target) && ram.code_page_version(target) != version,
       "sharing a page failed to invalidate its destination code");
  need(ram.allocated_bytes() == page_size && ram.resident_ram_span(0, page_size) ==
           ram.resident_ram_span(target, page_size), "equal projections should share one basis vector");

  const std::array<std::uint8_t, 2> store{37, 91};
  std::array<std::uint8_t, 2> previous{};
  {
    const auto pins = ram.pin_writes();
    ram.write_ram_block_with_previous(target + 5, store.data(), previous.data(), store.size());
    need(ram.read_byte(target + 6) == 91 && ram.read_byte(6) == initial[6] &&
             std::equal(previous.begin(), previous.end(), initial.begin() + 5),
         "a journaled store corrupted the source projection or its undo bytes");
    for (unsigned i = 0; i < previous.size(); ++i)
      need(ram.restore_byte(target + 5 + i, previous[i]), "private projection could not roll back");
  }
  Page restored{};
  ram.read_parallel_ram_block(target, restored.data(), restored.size());
  need(restored == initial && ram.allocated_bytes() == 2 * page_size,
       "parallel projection or rollback changed the byte oracle");

  ram.write_byte(target + page_size - 1, initial.back() ^ 0xff);
  need(ram.try_copy_resident_block(8, target + 8, page_size - 16) &&
           ram.read_byte(target + page_size - 1) == (initial.back() ^ 0xff) &&
           ram.allocated_bytes() == 2 * page_size,
       "a partial copy must preserve a different byte outside its range");
  need(ram.try_copy_resident_block(8, target + 8, page_size - 8) &&
           ram.allocated_bytes() == page_size,
       "a REP tail did not share an equivalent whole-page projection");

  ram.fill(target + 7, 0, 3);
  need(ram.read_byte(target + 8) == 0 && ram.read_byte(8) == initial[8] &&
           ram.allocated_bytes() == 2 * page_size, "partial zero fill changed a shared source");
  ram.fill(target, 0x29, page_size);
  need(ram.read_byte(target + 8) == 0x29 && ram.read_byte(8) == initial[8] &&
           ram.allocated_bytes() == page_size + Ram::kPatternSize,
       "a fill rule changed the source or charged an abandoned vector");
  const auto totals = ram.metrics();
  need(totals.backing_reads == 0 && totals.backing_writes == 0, "resident projections used backing I/O");
  ram.reset_zero();
  need(ram.allocated_bytes() == 0 && ram.read_byte(target) == 0, "reset retained an old projection");
}

void test_compact_guest_writes() {
  constexpr std::uint64_t capacity = 64ULL << 30;
  constexpr auto high = capacity - page_size;
  Fabric ram(capacity, 4 * page_size);
  ram.enable_compact_writes();
  ram.write_byte(capacity - 1, 37);
  const auto single_write_bytes = ram.allocated_bytes();
  need(single_write_bytes < 64 && ram.allocated_pages() == 0 && ram.read_byte(capacity - 1) == 37,
       "a small store allocated a dense page instead of a rule");

  std::array<std::uint8_t, 16> payload{}, previous{}, restored{};
  payload.fill(91);
  const auto address = high + 7; // Span three basis words in one store.
  {
    const auto pins = ram.pin_writes();
    ram.write_ram_block_with_previous(address, payload.data(), previous.data(), payload.size());
    ram.read_block(address, restored.data(), restored.size());
    need(previous == std::array<std::uint8_t, 16>{} && restored == payload && ram.allocated_pages() == 0,
         "journaled compact store did not preserve the complete old operand");
    for (std::size_t i = 0; i < previous.size(); ++i)
      need(ram.restore_byte(address + i, previous[i]), "compact rollback needed allocation");
  }
  ram.read_block(address, restored.data(), restored.size());
  need(restored == previous && ram.read_byte(capacity - 1) == 37,
       "compact rollback changed a neighboring word");
  ram.write_byte(capacity - 1, 0);
  need(!ram.allocated_bytes() && !ram.metrics().page_state_vectors,
       "returning a rule to zero retained its state");

  const auto dense = varied(127);
  ram.write_block(0, dense.data(), dense.size());
  ram.write_block(high, dense.data(), 8);
  need(ram.allocated_bytes() < page_size + 64 &&
           ram.try_copy_resident_block(8, high + 8, page_size - 8) &&
           ram.allocated_bytes() == page_size,
       "copy from a dense page to a compact prefix could not share state");
  ram.write_byte(high + 8, dense[8] ^ 0xff);
  need(ram.read_byte(8) == dense[8] && ram.read_byte(high + 8) != dense[8],
       "writing a shared copy changed its source");

  Fabric tight(capacity, 32);
  tight.enable_compact_writes();
  tight.write_byte(high, 17);
  rejects([&] { tight.write_block(high + 15, payload.data(), payload.size()); },
          "an unaffordable rule update must fail before committing");
  need(tight.read_byte(high) == 17 && tight.read_byte(high + 15) == 0 && tight.allocated_bytes() < 32,
       "a failed update changed the compact state");
  const auto metrics = ram.metrics();
  need(!metrics.backing_reads && !metrics.backing_writes, "a resident write reached RAM backing");
  std::cout << "ETHER_COMPACT_WRITES_PASS single_write_bytes=" << single_write_bytes
            << " logical_bytes=" << capacity << '\n';
}

void test_compact_512_bit_store() {
  constexpr auto capacity = 64ULL << 30;
  constexpr auto address = capacity - page_size + 7;
  constexpr auto width = cosmic_pc::EtherStateRam::kCompactStoreBytes;
  static_assert(width == 64);
  for (const bool seeded : {false, true}) {
    Fabric ram(capacity, 4 * page_size);
    if (seeded) ram.configure_seeded_field(17, 1ULL << 20, true);
    else ram.configure_qram_packed();
    std::array<std::uint8_t, width> old{}, written{}, undo{}, actual{};
    ram.read_block(address, old.data(), old.size());
    for (std::size_t i = 0; i < width; ++i) written[i] = old[i] ^ std::uint8_t(i + 1);
    const auto before = ram.read_byte(address - 1), after = ram.read_byte(address + width);
    ram.enable_code_page_versions(true);
    const auto version = ram.watch_code_page(address);
    {
      const auto pins = ram.pin_writes();
      ram.write_ram_block_with_previous(address, written.data(), undo.data(), written.size());
      ram.read_block(address, actual.data(), actual.size());
      need(version && ram.code_page_version(address) != version &&
           undo == old && actual == written && ram.allocated_pages() == 0 && ram.allocated_bytes() < 256,
           "an unaligned 512-bit store failed to commit as a compact rule with exact undo bytes");
      const auto stats = ram.write_field_stats();
      need(stats.compact_store_64b == 1 && stats.extended_compact_store_bytes == width,
           "the compact store was not measured at its real width");
      for (std::size_t i = 0; i < width; ++i)
        need(ram.restore_byte(address + i, undo[i]), "the widened rule could not roll back");
    }
    ram.read_block(address, actual.data(), actual.size());
    need(actual == old && ram.read_byte(address - 1) == before && ram.read_byte(address + width) == after,
         "the widened store or its rollback changed adjacent bytes");
  }

  Fabric tight(capacity, 64);
  tight.configure_qram_packed();
  tight.write_byte(address - 1, 17);
  std::array<std::uint8_t, width> written{}, actual{};
  written.fill(0xa5);
  rejects([&] { tight.write_block(address, written.data(), written.size()); },
          "a 512-bit store must respect the backing budget");
  tight.read_block(address, actual.data(), actual.size());
  need(actual == decltype(actual){} && tight.read_byte(address - 1) == 17 &&
       !tight.write_field_stats().compact_store_64b, "a failed wide store changed RAM or telemetry");
  std::cout << "ETHER_COMPACT_512_PASS bytes=64 unaligned=1 qram=1 seeded=1 rollback=1 budget=1\n";
}

void test_seeded_field_on_ram_bus() {
  constexpr std::uint64_t capacity = 64ULL << 30;
  constexpr std::uint64_t prefix = 1ULL << 20;
  constexpr std::uint64_t address = capacity - 24;
  const std::array<std::uint8_t, 8> expected{0x06,0x0b,0xbf,0x05,0x4d,0xa4,0x37,0x1b};
  const std::array<std::uint8_t, 8> stored{37,91,13,14,15,16,17,18};
  const std::array<std::uint8_t, 8> zero{};
  Fabric ram(capacity, 8 * page_size);
  ram.configure_seeded_field(0, prefix);
  std::array<std::uint8_t, 8> word{};
  ram.read_block(address, word.data(), word.size());
  need(word == expected && !ram.allocated_bytes() && !ram.metrics().page_state_vectors,
       "an untouched coordinate did not match the prototype or allocated page state");
  need(ram.read_byte(0) == 0 && ram.read_byte(prefix - 1) == 0,
       "the BIOS initialization range did not use its explicit zero rule");
  ram.write_block(address, stored.data(), stored.size());
  ram.read_block(address, word.data(), word.size());
  need(word == stored && ram.allocated_bytes() < page_size,
       "the ordinary guest store did not override the coordinate rule exactly");
  ram.write_block(address, expected.data(), expected.size());
  need(!ram.allocated_bytes() && !ram.metrics().page_state_vectors,
       "reinstating the generated word retained a literal override");

  const auto target = 2 * prefix;
  need(ram.try_copy_compact_page(capacity - page_size, target) && ram.allocated_bytes() < 64,
       "copying a generated page materialized the vector instead of mapping its rule");
  ram.write_byte(address, 37);
  ram.read_block(target + page_size - 24, word.data(), word.size());
  need(word == expected, "writing the source changed a copied field projection");
  ram.fill(target, 0, capacity - target - page_size);
  ram.read_block(address, word.data(), word.size());
  need(word.front() == 37 && ram.read_byte(target) == 0 && ram.read_byte(capacity - page_size - 1) == 0 &&
           ram.metadata_bytes() < 64 * page_size,
       "an aligned zero range lost its boundaries or allocated per-page state");
  ram.fill(target + 1, 0x5a, page_size + 2);
  need(ram.read_byte(target) == 0 && ram.read_byte(target + 1) == 0x5a &&
           ram.read_byte(target + page_size + 2) == 0x5a && ram.read_byte(target + page_size + 3) == 0,
       "an unaligned fill overwrote bytes outside its range");
  {
    const auto pins = ram.pin_writes();
    ram.write_ram_block_with_previous(address, zero.data(), word.data(), word.size());
    for (std::size_t i = 0; i < word.size(); ++i)
      need(ram.restore_byte(address + i, word[i]), "journal rollback failed on a seeded page");
  }
  ram.read_block(address, word.data(), word.size());
  need(word.front() == 37 && std::equal(word.begin() + 1, word.end(), expected.begin() + 1),
       "rollback changed the seed or another byte of the store");
  ram.reset_for_boot();
  ram.read_block(address, word.data(), word.size());
  const auto metrics = ram.metrics();
  need(word == expected && !metrics.allocated_bytes && !metrics.backing_reads && !metrics.backing_writes,
       "boot reset did not recreate the field solely from its seed");
  std::cout << "ETHER_SEEDED_FIELD_PASS logical_bytes=" << capacity
            << " coordinate=" << address << " zero_prefix_bytes=" << prefix << '\n';
}

void test_g2ram_complete_stores() {
  constexpr std::uint64_t logical = 64ULL << 30;
  constexpr std::uint64_t address = 2ULL << 20;
  Fabric memory(logical, 4 * page_size);
  memory.configure_seeded_field(0, 0);
  Page generated{}, observed{};
  memory.read_block(address, generated.data(), generated.size());
  memory.write_block(address, generated.data(), generated.size());
  need(!memory.allocated_bytes() && !memory.metrics().page_state_vectors,
       "a whole generated page acquired redundant resident bytes");

  Page structure{};
  structure.fill(0x5a);
  for (std::size_t i = 0; i < 64; ++i) structure[32 * i] = static_cast<std::uint8_t>(i);
  auto dense = varied(192);
  std::array<std::uint8_t, 2 * page_size> mixed{};
  std::copy(structure.begin(), structure.end(), mixed.begin());
  std::copy(dense.begin(), dense.end(), mixed.begin() + page_size);
  memory.write_block(address, mixed.data(), mixed.size());
  std::array<std::uint8_t, 2 * page_size> restored{};
  memory.read_block(address, restored.data(), restored.size());
  need(restored == mixed && memory.allocated_pages() == 1 && memory.pattern_pages() == 1,
       "an aligned mixed store must preserve a dense page and reconstruct the patterned page");
  const auto structured_bytes = memory.allocated_bytes() - page_size;
  need(structured_bytes < page_size / 4, "a sparse structured page retained too much state");

  memory.write_byte(address + 19, 37);
  structure[19] = 37;
  memory.read_block(address, observed.data(), observed.size());
  need(observed == structure && memory.allocated_pages() == 1,
       "a small correction promoted an existing structured page");
  memory.write_block(address, generated.data(), generated.size());
  need(memory.allocated_bytes() == page_size, "a regenerated page retained its old corrections");

  Fabric tight(logical, page_size);
  tight.configure_seeded_field(0, 0);
  tight.write_byte(address, 12);
  rejects([&] { tight.write_block(address, mixed.data(), mixed.size()); },
          "an unaffordable mixed write did not fail before committing");
  need(tight.read_byte(address) == 12 && tight.metrics().page_state_vectors == 1,
       "a rejected mixed write left a partial result");
  const auto metrics = memory.metrics();
  need(!metrics.backing_reads && !metrics.backing_writes, "G2Ram reached paging storage");
  std::cout << "G2RAM_COMPLETE_STORES_PASS generated_bytes=0 structured_bytes=" << structured_bytes
            << " dense_bytes=" << page_size << '\n';
}

void test_g2ram_media_reconstruction() {
  Ram ram(8 * page_size, 8 * page_size);
  ram.configure_seeded_field(0, 0);
  const auto input = varied(117);
  constexpr std::uint64_t media_offset = 8192 + 27;
  bool available = true;
  std::size_t media_reads = 0;
  std::vector<std::uint8_t> file(media_offset + input.size());
  std::copy(input.begin(), input.end(), file.begin() + media_offset);
  need(ram.attach_readonly_media(file.size(), [&](auto offset, auto* out, auto count) {
    ++media_reads;
    if (!available || offset > file.size() || count > file.size() - offset) return false;
    std::memcpy(out, file.data() + offset, count);
    return true;
  }), "G2Ram could not register its immutable input");
  ram.write_block(page_size, input.data(), input.size());
  auto wrong = input;
  wrong[87] ^= 1;
  need(ram.reference_media_transfer(page_size, media_offset, wrong.data(), wrong.size()) == 0,
       "changed bytes matched a media reference");
  {
    const auto pinned = ram.pin_writes();
    need(ram.reference_media_transfer(page_size, media_offset, input.data(), input.size()) == 0,
         "a live write journal accepted a new media reference");
  }
  need(ram.reference_media_transfer(page_size, media_offset, input.data(), input.size()) == 1 &&
       ram.media_reference_pages() == 1 && ram.allocated_pages() == 0 &&
       ram.allocated_bytes() == sizeof(media_offset), "G2Ram retained a duplicate input page");
  need(ram.try_copy_compact_page(page_size, 2 * page_size), "a guest copy lost its media origin");
  need(ram.allocated_bytes() == 2 * sizeof(media_offset) && ram.media_reference_pages() == 2,
       "a guest copy allocated the input bytes");
  auto actual = input;
  ram.read_block(2 * page_size, actual.data(), actual.size());
  need(actual == input && ram.read_byte(page_size + 87) == input[87], "media reconstruction changed guest bytes");
  {
    const auto window = ram.media_read_window();
    const auto before = media_reads;
    ram.read_block(page_size, actual.data(), actual.size());
    need(actual == input && media_reads == before + 2 && ram.read_byte(page_size + 87) == input[87] &&
         media_reads == before + 2, "one execution window did not reuse its input reads");
  }
  const auto before = media_reads;
  need(ram.read_byte(page_size + 87) == input[87] && media_reads == before + 1,
       "input bytes survived the execution window that borrowed them");
  ram.write_byte(2 * page_size + 87, input[87] ^ 1);
  need(ram.media_reference_pages() == 1 && ram.read_byte(page_size + 87) == input[87] &&
       ram.read_byte(2 * page_size + 87) == (input[87] ^ 1), "a guest edit changed the origin or its source copy");
  available = false;
  rejects([&] { (void)ram.read_byte(page_size + 87); }, "unavailable media produced a guest byte");
  need(!ram.metrics().backing_reads && !ram.metrics().backing_writes, "media recipes used the paging store");
  ram.reset_for_boot();
  need(!ram.media_reference_pages() && !ram.allocated_bytes(), "reset retained references from the preceding boot");
  std::cout << "G2RAM_MEDIA_RECONSTRUCTION_PASS input_page=4096 rule_bytes=8\n";
}

void test_field_writes_before_return() {
  constexpr auto field_address = page_size, dense_address = 2 * page_size;
  constexpr auto copy_address = 3 * page_size, sparse_address = 5 * page_size;
  Fabric ram(8 * page_size, 8 * page_size);
  ram.configure_seeded_field(57, ram.size(), true);
  ram.observe_connector_reads(true);
  Page mixed{}, dense, actual;
  std::mt19937 random(5909);
  for (auto& byte : dense) byte = static_cast<std::uint8_t>(random());
  std::copy_n(dense.begin(), 1024, mixed.begin());
  for (std::size_t word = 128; word < mixed.size() / 8; ++word)
    mixed[8 * word] = static_cast<std::uint8_t>(1 + word % 15);

  ram.write_block(field_address, mixed.data(), mixed.size());
  const auto compact = ram.allocated_bytes();
  need(ram.field_writes() && ram.connector_pages() == 1 && compact < page_size / 2 &&
       ram.write_field_stats().saved_bytes == page_size - compact,
       "the completed write did not publish its compacted connector");
  ram.read_block(field_address, actual.data(), actual.size());
  const auto reads = ram.connector_reads();
  need(mixed == actual && reads.field == 4 && !reads.literal && !reads.decodes &&
       reads.materialized_bytes == page_size,
       "the mixed compressed page used a literal fragment or lost data");

  ram.write_block(dense_address, dense.data(), dense.size());
  need(ram.allocated_bytes() == compact + page_size &&
       !ram.resident_ram_span(dense_address, page_size) &&
       ram.has_writable_ram_representation(dense_address, page_size) &&
       ram.write_field_stats().coefficient_pages == 1,
       "a full-width coefficient page leaked a raw span or changed its budget");
  ram.read_parallel_ram_block(dense_address, actual.data(), actual.size());
  need(actual == dense, "a parallel reader did not reconstruct exact high-entropy data");
  need(ram.try_copy_to_implicit_page(dense_address, copy_address) &&
       ram.allocated_bytes() == compact + page_size, "the same state acquired a duplicate vector");
  ram.write_byte(copy_address + 4, dense[4] ^ 0xff);
  need(ram.read_byte(dense_address + 4) == dense[4] && ram.read_byte(copy_address + 4) == (dense[4] ^ 0xff),
       "a coefficient store changed its shared source");

  std::array<std::uint8_t, 8> previous{}, replacement{};
  replacement.fill(0xa5);
  {
    const auto pins = ram.pin_writes();
    constexpr auto split = dense_address - 4;
    ram.write_ram_block_with_previous(split, replacement.data(), previous.data(), replacement.size());
    need(std::equal(previous.begin(), previous.begin() + 4, mixed.end() - 4) &&
         std::equal(previous.begin() + 4, previous.end(), dense.begin()),
         "the undo operand changed across two representations");
    for (std::size_t i = 0; i < previous.size(); ++i)
      need(ram.restore_byte(split + i, previous[i]), "coefficient rollback failed");
  }
  ram.read_block(field_address, actual.data(), actual.size());
  need(actual == mixed, "rollback changed a formerly compacted page");
  const auto before_sparse = ram.allocated_bytes();
  ram.write_byte(sparse_address + 1, 91);
  need(ram.read_byte(sparse_address + 1) == 91 && ram.allocated_bytes() - before_sparse < 64,
       "a small store did not publish its correction on the first read");
  ram.write_byte(sparse_address + 1, 0);
  need(ram.allocated_bytes() == before_sparse, "the implicit rule retained a redundant correction");

  need(ram.attach_readonly_media(dense.size(), [&](auto offset, auto* out, auto count) {
         if (offset > dense.size() || count > dense.size() - offset) return false;
         std::copy_n(dense.data() + offset, count, out);
         return true;
       }) && ram.reference_media_transfer(dense_address, 0, dense.data(), dense.size()) == 1,
       "an ISO projection could not replace the full-width coefficients");
  {
    const auto window = ram.media_read_window();
    ram.read_block(dense_address + 23, replacement.data(), replacement.size());
    need(std::equal(replacement.begin(), replacement.end(), dense.begin() + 23) &&
         ram.read_byte(dense_address + 24) == dense[24], "the ISO connector changed after a cache hit");
  }
  need(!ram.metrics().backing_reads && !ram.metrics().backing_writes, "the field used a RAM backing file");
  ram.reset_for_boot();
  need(ram.field_writes() && ram.read_byte(dense_address) == 0 && !ram.allocated_bytes(),
       "reset retained an old coefficient or lost the selected mode");

  Fabric tight(4 * page_size, page_size);
  tight.configure_seeded_field(57, tight.size(), true);
  std::array<std::uint8_t, 2 * page_size> batch;
  std::copy(mixed.begin(), mixed.end(), batch.begin());
  std::copy(dense.begin(), dense.end(), batch.begin() + page_size);
  rejects([&] { tight.write_block(0, batch.data(), batch.size()); },
          "an unaffordable mixed coefficient batch should fail");
  need(!tight.allocated_bytes() && !tight.connector_pages() && tight.read_byte(25) == 0,
       "a failed batch exposed a partially committed connector");
  std::cout << "G2RAM_WRITE_FIELD_PASS compacted_bytes=" << compact
            << " full_width_bytes=" << page_size << " literal_fragments=" << reads.literal << '\n';
}

void test_field_rank_and_budget() {
  using Field = cosmic_pc::EtherFieldFragment;
  constexpr Field::Rule origin{0x8182a0b3d4e50716ULL, 41};
  constexpr std::size_t first = 64;
  constexpr std::size_t tile_words = 32;
  using Fragment = std::array<std::uint8_t, Field::kBytes>;
  const auto make_fragment = [&](const std::array<unsigned, 4>& ranks, bool high_only = false) {
    Fragment bytes{};
    for (std::size_t tile = 0; tile < ranks.size(); ++tile) {
      for (std::size_t row = 0; row < tile_words; ++row) {
        const auto rank = ranks[tile];
        std::uint64_t difference = 0;
        if (rank) {
          const auto bit = row % rank;
          difference = (std::uint64_t{1} << (bit + (high_only ? 32 : 0))) |
                       (bit % 2 ? 0 : (std::uint64_t{1} << 63)) |
                       (high_only ? 1 : 0);
        }
        const auto at = tile * tile_words + row;
        const auto word = origin.word(first + at) ^ difference;
        for (unsigned i = 0; i < 8; ++i) bytes[at * 8 + i] = std::uint8_t(word >> (8 * i));
      }
    }
    return bytes;
  };
  Fragment encoded{}, actual{};
  const auto fits = make_fragment({21, 21, 21, 21});
  constexpr std::size_t exact = 8 + 4 * (1 + 21 * 12);
  need(Field::translate(fits.data(), origin, first, encoded.data(), exact) == exact &&
       Field::read(encoded.data(), exact, origin, first, 0, actual.data(), actual.size()) && actual == fits,
       "a rank-21 fragment failed at its exact budget");
  need(!Field::translate(fits.data(), origin, first, encoded.data(), exact - 1),
       "a fragment exceeded its exact budget");
  const auto exceeds = make_fragment({22, 22, 22, 22});
  need(!Field::translate(exceeds.data(), origin, first, encoded.data(), Field::kBytes - 1),
       "a projected rank above the coefficient limit was accepted");
  const auto high_only = make_fragment({22, 22, 22, 22}, true);
  need(!Field::translate(high_only.data(), origin, first, encoded.data(), Field::kBytes - 1),
       "a low-bit projection incorrectly replaced the full-rank check");

  const auto mixed = make_fragment({22, 21, 3, 0});
  const auto retained = Field::translate(mixed.data(), origin, first, encoded.data(), Field::kBytes - 1);
  need(retained && *retained == 8 + 256 + (1 + 21 * 12) + (1 + 3 * 12) + 1,
       "dense and encoded tiles were not committed in one verified fragment");
  std::array<std::uint8_t, 23> cross{};
  need(Field::read(encoded.data(), *retained, origin, first, 251, cross.data(), cross.size()) &&
       std::equal(cross.begin(), cross.end(), mixed.begin() + 251),
       "a partial read across the deferred dense tile changed bytes");
}

void test_seeded_rule_rejection_boundary() {
  Fabric ram(4 * page_size, 4 * page_size);
  ram.configure_seeded_field(0x5dedc0de11223344ULL, 0, true);
  constexpr auto patches = (page_size / 2 - 16) / 10;
  Page original{}, corrected{}, repeated{}, actual{};
  ram.read_block(0, original.data(), original.size());
  corrected = original;
  for (std::size_t i = 0; i < patches; ++i) corrected[8 * i] ^= 0xe7;
  ram.write_block(0, corrected.data(), corrected.size());
  ram.read_block(0, actual.data(), actual.size());
  need(actual == corrected && ram.metrics().pattern_delta_pages == 1,
       "the last admissible generated-page correction was rejected");

  repeated.fill(0x6e);
  std::copy_n(original.begin(), patches * 8, repeated.begin());
  ram.write_block(page_size, repeated.data(), repeated.size());
  ram.read_block(page_size, actual.data(), actual.size());
  need(actual == repeated && ram.metrics().pattern_delta_pages == 2,
       "a repeating suffix lost its rule after a dense prefix");
}

void test_shared_basis_budget() {
  const auto initial = varied(97);
  Ram ram(3 * page_size, page_size);
  ram.write_block(0, initial.data(), initial.size());
  need(ram.try_copy_to_implicit_page(0, page_size), "copy required a second budgeted vector");
  bool exhausted = false;
  try { ram.write_byte(page_size + 9, initial[9] ^ 1); }
  catch (const Ram::BudgetExceeded&) { exhausted = true; }
  need(exhausted && ram.read_byte(9) == initial[9] && ram.read_byte(page_size + 9) == initial[9] &&
           ram.allocated_bytes() == page_size, "failed copy-on-write mutated or lost a projection");
  ram.fill(0, 0x39, 2 * page_size);
  need(ram.read_byte(9) == 0x39 && ram.read_byte(page_size + 9) == 0x39 &&
           ram.allocated_bytes() == 2 * Ram::kPatternSize,
       "replacing every projection did not release the common vector");
}

void test_quantum_routes_and_rollback() {
  Fabric ram(3 * page_size, 3 * page_size);
  need(std::string(ram.backend_name()) == "ether-state-ram", "fabric selected old RAM");
  auto cells = std::make_shared<Cells>(); ram.attach_quantum_authority(cells);
  const auto first = cells->base;
  ram.fill(first - 4, 7, 24);
  for (auto at : {first, first + 7})
    ram.bind_quantum_byte(at, [&](std::uint8_t value) { cells->bind(at, value); });
  rejects([&] { ram.attach_window(first, 1, [](std::uint64_t) { return std::uint8_t{0}; },
                                  [](std::uint64_t, std::uint8_t) {}); },
          "device window concealed an existing quantum RAM cell");
  need(cells->read(first) == 7 && ram.resident_ram_span(first - 1, 2) == nullptr,
       "bind did not transfer authority or bypassed coherent span");
  cells->unresolved[7] = true;
  std::array<std::uint8_t, 16> operand{}; operand.fill(0x55);
  rejects([&] { ram.read_parallel_ram_block(first - 1, operand.data(), operand.size()); },
          "parallel read silently measured a cell");
  need(std::all_of(operand.begin(), operand.end(), [](auto value) { return value == 0x55; }),
       "failed coherent operand exposed partial bytes");
  const auto scan = ram.scan_ram_until_byte(first - 1, 16, 7);
  need(scan.examined == 1 && scan.last == 7, "scan accessed beyond its first matching byte");
  rejects([&] { ram.write_block(first - 1, operand.data(), operand.size()); },
          "mixed write accepted unresolved cell");
  need(ram.read_byte(first - 1) == 7 && cells->read(first) == 7, "mixed write failure changed one authority");
  cells->unresolved[7] = false;
  {
    const auto pins = ram.pin_writes();
    ram.write_byte(first, 41); ram.write_byte(first + 7, 42);
    cells->fail_store = true;
    need(ram.restore_byte(first, 7) && ram.restore_byte(first + 7, 7), "checkpoint rollback allocated a store");
    need(cells->read(first) == 7 && cells->read(first + 7) == 7, "checkpoint failed to restore full authority");
    cells->fail_store = false;
  }
  ram.fill(0, 9, 2 * page_size);
  need(ram.read_byte(first) == 9 && ram.read_byte(first + 7) == 9 && ram.read_byte(10) == 9,
       "full-page fill split quantum and basis values");
  ram.enable_code_page_versions(true);
  need(ram.watch_code_page(first) != 0, "code page version missing");
  ram.watch_page_table(first);
  ram.enable_write_watch(0, 2 * page_size, 2 * page_size); ram.acknowledge_write_watch();
  cells->write({{first, 33}}); // Intentionally omit the explicit notification hook.
  need(ram.code_page_version(first) == 0 && ram.page_table_epoch() == 0 && ram.write_watch()->full(),
       "external quantum revision left stale code, translations or video");
  ram.unbind_quantum_byte(first, [&] { return cells->unbind(first); });
  need(ram.read_byte(first) == 33 && !cells->contains(first), "unbind lost the authoritative value");
  ram.reset_zero();
  need(ram.read_byte(first) == 0 && ram.quantum_state_bytes() == cells->state_bytes(), "reset retained guest state");
}
}  // namespace

int main(int argc, char** argv) {
  try {
    if (argc == 2 && std::string(argv[1]) == "--metrics-benchmark") {
      benchmark_delta_metrics();
      return 0;
    }
    test_capacity_and_rules();
    test_incremental_delta_metrics();
    test_incremental_delta_seeded_and_media();
    test_packed_scan_first_match();
    test_incremental_delta_backing();
    test_periodic_compaction_budget();
    test_pressure_and_reference();
    test_failures_pins_and_clean_reclaim();
    test_incremental_reclaim_preparation();
    test_indexed_clean_reclamation();
    test_staged_group_reclaim();
    test_compact_budget_and_fill_preflight();
    test_implicit_zero_fill_inside_journal();
    test_seeded_redundant_partial_fill();
    test_seeded_zero_page_completion(ZeroPrefixWrite::Fill);
    test_seeded_zero_page_completion(ZeroPrefixWrite::VectorStores);
    test_full_overwrite_and_lazy_shared_cache();
    test_decoded_cache_hints();
    test_resident_point_lookup();
    test_shared_basis_projections();
    test_compact_guest_writes();
    test_compact_512_bit_store();
    test_seeded_field_on_ram_bus();
    test_g2ram_complete_stores();
    test_g2ram_media_reconstruction();
    test_field_writes_before_return();
    test_field_rank_and_budget();
    test_seeded_rule_rejection_boundary();
    test_shared_basis_budget();
    test_quantum_routes_and_rollback();
    std::cout << "ETHER_STATE_RAM_PASS checks=" << checks << " logical_bytes=" << (64ULL << 30) << '\n';
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "ETHER_STATE_RAM_FAIL check=" << checks << " reason=" << error.what() << '\n';
    return 1;
  }
}
