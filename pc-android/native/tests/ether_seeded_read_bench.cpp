// Canonical fixture derived from the Prime v87 RAM experiments; extended for v88.
// Variable-size reads through the actual MemoryFabric and EtherStateRam.
// The byte oracle below independently evaluates the documented coordinate
// projection; it does not call the implementation's copy_rule/rule.read.
#include "memory_fabric.hpp"

#ifndef MUNDO_X_EXPERIMENTAL_RAM_READ_SPANS
#define MUNDO_X_EXPERIMENTAL_RAM_READ_SPANS 0
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>
#if defined(__unix__) || defined(__APPLE__)
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace {
using Fabric = cosmic_pc::MemoryFabric;
using Clock = std::chrono::steady_clock;
constexpr std::uint64_t kLogicalBytes = 64ULL << 30;
constexpr std::uint64_t kBudgetBytes = 4ULL << 20;
constexpr std::uint64_t kBase = (1ULL << 32) + 8192;
constexpr std::uint64_t kSeed = 0x73412956bcd8a7f3ULL;
constexpr std::size_t kPage = Fabric::kPageSize;
constexpr std::size_t kMaxRead = 4096;
using Buffer = std::array<std::uint8_t, kMaxRead>;
static_assert(Fabric::kUsesStateRam, "this benchmark requires real EtherStateRam");

struct Options {
  std::string fixture = "zero_packed8";
  std::size_t bytes = 32, offset = 0, pages = 256, iterations = 200000, samples = 2048;
};
void require(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }
std::uint64_t ns(Clock::duration d) {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(d).count();
}
std::uint64_t avalanche(std::uint64_t value) {
  value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
  value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
  return value ^ (value >> 31);
}
std::uint64_t seed_word(std::uint64_t absolute_word) {
  return avalanche(kSeed + (absolute_word + 1) * 0x9e3779b97f4a7c15ULL);
}
void store_le64(std::uint8_t* out, std::uint64_t value) {
  for (unsigned i = 0; i < 8; ++i) out[i] = std::uint8_t(value >> (8 * i));
}
std::uint64_t load_le64(const std::uint8_t* in) {
  std::uint64_t value = 0;
  for (unsigned i = 0; i < 8; ++i) value |= std::uint64_t(in[i]) << (8 * i);
  return value;
}
std::uint64_t sample_bytes(const std::uint8_t* data, std::size_t bytes) {
  return std::uint64_t(data[0]) | (std::uint64_t(data[bytes / 2]) << 8) |
         (std::uint64_t(data[bytes - 1]) << 16);
}
void consume(const Buffer& bytes) {
#if defined(__GNUC__) || defined(__clang__)
  asm volatile("" : : "m"(bytes) : "memory");
#else
  std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}
std::uint64_t rss() {
#if defined(__linux__)
  std::ifstream input("/proc/self/statm");
  std::uint64_t total = 0, resident = 0;
  if (input >> total >> resident) return resident * std::uint64_t(sysconf(_SC_PAGESIZE));
#endif
  return 0;
}
std::uint64_t peak_rss() {
#if defined(__unix__) || defined(__APPLE__)
  rusage usage{};
  if (getrusage(RUSAGE_SELF, &usage) == 0) {
#if defined(__APPLE__)
    return std::uint64_t(usage.ru_maxrss);
#else
    return std::uint64_t(usage.ru_maxrss) * 1024;
#endif
  }
#endif
  return 0;
}
std::string hex(std::uint64_t value) {
  std::ostringstream text;
  text << "0x" << std::hex << std::setw(16) << std::setfill('0') << value;
  return text.str();
}
std::uint64_t percentile(std::vector<std::uint64_t> values, unsigned p) {
  const auto index = (values.size() - 1) * p / 100;
  std::nth_element(values.begin(), values.begin() + index, values.end());
  return values[index];
}
std::uint64_t clock_pair_cost() {
  std::vector<std::uint64_t> values;
  values.reserve(2048);
  for (unsigned i = 0; i < 2048; ++i) {
    const auto start = Clock::now();
    values.push_back(ns(Clock::now() - start));
  }
  return percentile(std::move(values), 50);
}

struct Fixture {
  Fabric ram{kLogicalBytes, kBudgetBytes};
  std::vector<std::uint8_t> reference;
  bool seeded, dense;
  unsigned patches;
  explicit Fixture(const Options& opt)
      : reference((opt.pages + 1) * kPage, 0),
        seeded(opt.fixture.rfind("seeded_", 0) == 0), dense(opt.fixture == "dense"),
        patches(opt.fixture.find("spread128") != std::string::npos ? 128 :
                opt.fixture.find("spread64") != std::string::npos ? 64 :
                opt.fixture.find("packed8") != std::string::npos ? 8 :
                opt.fixture.find("spread16") != std::string::npos ? 16 : 0) {
    if (seeded) ram.configure_seeded_field(kSeed, 0, true);
    else ram.configure_qram_packed();
    for (std::size_t word = 0; word < reference.size() / 8; ++word) {
      const auto absolute = kBase / 8 + word;
      const auto value = seeded ? seed_word(absolute) :
          dense ? avalanche((absolute + 17) ^ kSeed) : 0;
      store_le64(reference.data() + word * 8, value);
    }
    if (dense) {
      const auto pins = ram.pin_writes();
      ram.prepare_write(kBase, reference.size());
      ram.write_block(kBase, reference.data(), reference.size());
    } else if (patches) {
      for (std::size_t page = 0; page <= opt.pages; ++page) {
        for (unsigned patch = 0; patch < patches; ++patch) {
          const auto word = patches == 8 ? patch : patch * (512 / patches);
          const auto at = page * kPage + word * 8;
          const auto delta = avalanche(kSeed ^ (page * 128 + patch + 1)) | 1ULL;
          const auto changed = load_le64(reference.data() + at) ^ delta;
          store_le64(reference.data() + at, changed);
          ram.write_block(kBase + at, reference.data() + at, 8);
        }
      }
    }
    if (!dense) require(ram.allocated_pages() == 0, "compact fixture became dense");
    if (seeded) require(ram.field_zero_prefix_bytes() == 0, "seeded fixture lost its generated background");
  }
};

Options parse(int argc, char** argv) {
  Options opt;
  for (int i = 1; i < argc; ++i) {
    const std::string key = argv[i];
    if (key == "--help") {
      std::cout << "ram_reads_bench --fixture NAME --bytes N --offset N [--pages 256]\n"
        "  [--iterations 200000] [--latency-samples 2048]\n"
        "Fixtures: dense, zero_plain, seeded_plain, zero_packed8, seeded_packed8, zero_spread16, seeded_spread16, seeded_spread64, seeded_spread128.\n"
        "One JSON row per process. Generated fields use zero_prefix=0 and a real coefficient basis.\n";
      std::exit(0);
    }
    if (i + 1 == argc) throw std::invalid_argument("missing option value");
    const std::string value = argv[++i];
    if (key == "--fixture") opt.fixture = value;
    else if (key == "--bytes") opt.bytes = std::stoull(value);
    else if (key == "--offset") opt.offset = std::stoull(value);
    else if (key == "--pages") opt.pages = std::stoull(value);
    else if (key == "--iterations") opt.iterations = std::stoull(value);
    else if (key == "--latency-samples") opt.samples = std::stoull(value);
    else throw std::invalid_argument("unknown argument: " + key);
  }
  const std::vector<std::string> names{"dense", "zero_plain", "seeded_plain", "zero_packed8",
    "seeded_packed8", "zero_spread16", "seeded_spread16", "seeded_spread64", "seeded_spread128"};
  require(std::find(names.begin(), names.end(), opt.fixture) != names.end(), "unknown fixture");
  require(opt.bytes > 0 && opt.bytes <= kMaxRead && opt.offset < kPage, "invalid request range");
  require(opt.pages >= 2 && opt.pages <= 512 && (opt.pages & (opt.pages - 1)) == 0, "pages must be a power of two in 2..512");
  require(opt.iterations > 0 && opt.iterations <= 100000000 && opt.samples > 0 && opt.samples <= 65536,
          "invalid iteration/sample count");
  return opt;
}

void run(const Options& opt) {
  const auto rss_before_fixture = rss();
  Fixture f(opt);
  alignas(64) Buffer output{};
  const auto page_mask = opt.pages - 1;
  // Verify every byte in every possible source range before taking timings.
  // The benchmark checksum samples bytes only; this complete oracle prevents
  // a broken middle/tail implementation from passing as a faster algorithm.
  for (std::size_t page = 0; page < opt.pages; ++page) {
    const auto at = page * kPage + opt.offset;
    std::array<std::uint8_t, kMaxRead + 2> guarded;
    guarded.fill(0xa5);
    f.ram.read_block(kBase + at, guarded.data() + 1, opt.bytes);
    require(std::memcmp(guarded.data() + 1, f.reference.data() + at, opt.bytes) == 0,
            "full scalar oracle mismatch before timing");
    require(guarded[0] == 0xa5 && guarded[opt.bytes + 1] == 0xa5, "read overran destination");
  }
  std::uint64_t expected_throughput_checksum = 0;
  for (std::size_t i = 0; i < opt.iterations; ++i) {
    const auto at = ((i * 73 + 7) & page_mask) * kPage + opt.offset;
    expected_throughput_checksum += sample_bytes(f.reference.data() + at, opt.bytes);
  }
  for (std::size_t i = 0; i < std::min<std::size_t>(4096, opt.iterations); ++i) {
    const auto at = ((i * 73 + 7) & page_mask) * kPage + opt.offset;
    f.ram.read_block(kBase + at, output.data(), opt.bytes);
    consume(output);
  }
  std::vector<std::uint64_t> latencies;
  latencies.reserve(opt.samples);
  const auto timer_cost = clock_pair_cost();
  const auto before = f.ram.metrics();
  const auto rss_before_measurements = rss();
  std::uint64_t checksum = 0;
  const auto start = Clock::now();
  for (std::size_t i = 0; i < opt.iterations; ++i) {
    const auto at = ((i * 73 + 7) & page_mask) * kPage + opt.offset;
    f.ram.read_block(kBase + at, output.data(), opt.bytes);
    consume(output);
    checksum += sample_bytes(output.data(), opt.bytes);
  }
  const auto elapsed = ns(Clock::now() - start);
  require(checksum == expected_throughput_checksum, "throughput checksum mismatch");
  // Individually timestamped dependent reads: the previous result helps choose
  // the next page. Raw latency includes both clock reads; no timer subtraction.
  std::uint64_t page_state = 7, latency_checksum = 0;
  for (std::size_t i = 0; i < opt.samples; ++i) {
    const auto at = (page_state & page_mask) * kPage + opt.offset;
    const auto read_start = Clock::now();
    f.ram.read_block(kBase + at, output.data(), opt.bytes);
    consume(output);
    latencies.push_back(ns(Clock::now() - read_start));
    const auto value = sample_bytes(output.data(), opt.bytes);
    latency_checksum += value;
    page_state = page_state * 1664525ULL + 1013904223ULL + value;
  }
  std::uint64_t expected_latency_checksum = 0, expected_page_state = 7;
  for (std::size_t i = 0; i < opt.samples; ++i) {
    const auto at = (expected_page_state & page_mask) * kPage + opt.offset;
    const auto value = sample_bytes(f.reference.data() + at, opt.bytes);
    expected_latency_checksum += value;
    expected_page_state = expected_page_state * 1664525ULL + 1013904223ULL + value;
  }
  require(latency_checksum == expected_latency_checksum && page_state == expected_page_state,
          "dependent latency checksum mismatch");
  const auto after = f.ram.metrics();
  require(after.logical_bytes == kLogicalBytes && !f.ram.has_page_backing() &&
          after.backing_reads == 0 && after.backing_writes == 0 && after.spilled_pages == 0,
          "64 GiB/no-spill contract changed");
  require(before.allocated_bytes == after.allocated_bytes && before.metadata_bytes == after.metadata_bytes &&
          before.allocated_pages == after.allocated_pages && before.pattern_pages == after.pattern_pages,
          "read-only workload changed the RAM representation");
  if (!f.dense) require(after.allocated_pages == 0, "reads materialized compact pages");
  const auto transferred = std::uint64_t(opt.iterations) * opt.bytes;
  const auto mean_latency = double(std::accumulate(latencies.begin(), latencies.end(), std::uint64_t{0})) / opt.samples;
  std::cout << std::setprecision(12)
    << "{\"schema\":\"reverse-ram-reads-bench-v1\",\"fixture\":\"" << opt.fixture
    << "\",\"request_bytes\":" << opt.bytes << ",\"source_offset\":" << opt.offset
    << ",\"transport_bits\":" << Fabric::kRamBusBits << ",\"logical_bytes\":" << after.logical_bytes
    << ",\"experimental_read_spans\":" << (MUNDO_X_EXPERIMENTAL_RAM_READ_SPANS ? "true" : "false")
    << ",\"active_pages\":" << opt.pages << ",\"fixture_pages\":" << opt.pages + 1
    << ",\"patch_words_per_page\":" << f.patches
    << ",\"generated_background\":" << (f.seeded ? "true" : "false")
    << ",\"seeded_zero_prefix_bytes\":" << (f.seeded ? f.ram.field_zero_prefix_bytes() : 0)
    << ",\"iterations\":" << opt.iterations << ",\"transferred_bytes\":" << transferred
    << ",\"elapsed_ns\":" << elapsed << ",\"ns_per_operation\":" << double(elapsed) / opt.iterations
    << ",\"effective_MiB_per_second\":" << double(transferred) * 1e9 / double(elapsed) / (1024.0 * 1024.0)
    << ",\"latency_samples\":" << opt.samples << ",\"latency_mean_ns\":" << mean_latency
    << ",\"latency_p50_ns\":" << percentile(latencies, 50)
    << ",\"latency_p95_ns\":" << percentile(latencies, 95)
    << ",\"latency_p99_ns\":" << percentile(latencies, 99)
    << ",\"clock_pair_p50_ns\":" << timer_cost
    << ",\"throughput_instrumentation\":\"batched-clock;sparse-checksum;compiler-consume-full-buffer\""
    << ",\"latency_instrumentation\":\"individual-clock-pairs;dependent-address;raw-no-subtraction\""
    << ",\"payload_before_bytes\":" << before.allocated_bytes << ",\"payload_after_bytes\":" << after.allocated_bytes
    << ",\"metadata_before_bytes\":" << before.metadata_bytes << ",\"metadata_after_bytes\":" << after.metadata_bytes
    << ",\"dense_pages\":" << after.allocated_pages << ",\"rule_pages\":" << after.pattern_pages
    << ",\"rule_delta_pages\":" << after.pattern_delta_pages << ",\"oracle_bytes\":" << f.reference.size()
    << ",\"rss_before_fixture_bytes\":" << rss_before_fixture
    << ",\"rss_before_measurements_bytes\":" << rss_before_measurements
    << ",\"rss_after_measurements_bytes\":" << rss() << ",\"process_peak_rss_bytes\":" << peak_rss()
    << ",\"rss_scope\":\"whole-process-including-oracle-and-latency-vector\""
    << ",\"has_page_backing\":false,\"spilled_pages\":" << after.spilled_pages
    << ",\"backing_reads\":" << after.backing_reads << ",\"backing_writes\":" << after.backing_writes
    << ",\"workload_seed\":\"" << hex(kSeed) << "\",\"checksum\":\"" << hex(checksum)
    << "\",\"latency_checksum\":\"" << hex(latency_checksum) << "\",\"verified\":true}\n";
}
}  // namespace
int main(int argc, char** argv) {
  try { run(parse(argc, argv)); return 0; }
  catch (const std::exception& error) {
    std::cerr << "RAM_READS_BENCH_FAILED: " << error.what() << '\n';
    return 1;
  }
}
