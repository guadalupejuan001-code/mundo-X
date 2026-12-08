#include "../x86_ether_arm64.hpp"
#include "../x86_ether_lazy_flags.hpp"

#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <vector>

// Measure the compiled ARM64 ABI: stable entry headers, lazy decoded payloads
// and native links. Metadata excludes allocator overhead and executable
// mappings; this is not a physical Android resident-memory estimate.
int main() {
#if defined(MUNDO_X_ETHER_ARM64_BLOCKS)
  using namespace cosmic_pc::ether_arm64;
  try {
    static_assert(sizeof(void*) == 8);
    static_assert(Cache::kSets * Cache::kWays == 32768);
    Cache cache(Cache::kLogicalBytes);
    if (cache.allocated_sets() != 0) throw std::runtime_error("cache allocated sets eagerly");
    const auto found = cache.lookup(0xa940);
    if (!found || cache.allocated_sets() != 1 || !found->pending || cache.decoded_payloads())
      throw std::runtime_error("first lookup failed to allocate one local probe set");
    const auto one_set = sizeof(Cache) + sizeof(Cache::Set);
    cache.clear();
    if (cache.allocated_sets() != 0) throw std::runtime_error("clear retained cache sets");
    if (cache.metadata_mappings() != 1) throw std::runtime_error("cold metadata reservation was lost");

    const auto page_bytes = static_cast<std::size_t>(getpagesize());
    CodeArena arena(page_bytes);
    NativeCode first, second, pressure;
    Frame frame;
    constexpr std::array<std::uint32_t, 3> return_one{0xd50324df, 0x52800020, 0xd65f03c0};
    auto return_two = return_one;
    return_two[1] = 0x52800040;
    if (!first.build(arena, return_one.data(), return_one.size(), true) ||
        !second.build(arena, return_two.data(), return_two.size(), true) ||
        first.run(frame) != 1 || second.run(frame) != 2 || arena.bytes_used() != 32)
      throw std::runtime_error("two blocks did not share a published executable page");
    const auto oldest_entry = first.entry_point();
    std::vector<std::uint32_t> full_page(page_bytes / sizeof(std::uint32_t), 0xd503201f); // NOP
    std::copy(return_two.begin(), return_two.end(), full_page.begin());
    if (pressure.build(arena, full_page.data(), full_page.size(), false) ||
        arena.flushes() != 0 || first.run(frame) != 1)
      throw std::runtime_error("optional publication displaced a running generation");
    if (!pressure.build(arena, full_page.data(), full_page.size(), true) ||
        pressure.run(frame) != 2 || pressure.entry_point() != oldest_entry ||
        arena.flushes() != 1 || arena.bytes_used() != page_bytes ||
        first.entry_point() || first.run(frame) || second)
      throw std::runtime_error("arena flush did not invalidate stale executable handles");
    if (!first.build(arena, return_one.data(), return_one.size(), true) ||
        first.run(frame) != 1 || arena.flushes() != 2 || pressure)
      throw std::runtime_error("arena did not recompile immediately on a second flush");

    const auto total_entries = std::uint64_t(Cache::kSets) * Cache::kWays;
    const auto maximum_headers = sizeof(Cache) + std::uint64_t(Cache::kSets) * sizeof(Cache::Set);
    // All four resident entries and four probes may hold positive blocks.
    // This upper bound differs from the lazy bytes actually materialized.
    const auto maximum_payloads = total_entries * 2 * sizeof(Cache::DecodedBlock);
    const auto maximum_metadata = maximum_headers + maximum_payloads;
    std::cout << "{\"status\":\"PASS\",\"abi\":\"aarch64\",\"pointer_bytes\":" << sizeof(void*)
      << ",\"sets\":" << Cache::kSets << ",\"ways\":" << Cache::kWays
      << ",\"translated_block_capacity\":" << total_entries
      << ",\"pending_probe_capacity\":" << total_entries
      << ",\"entry_bytes\":" << sizeof(Cache::Entry)
      << ",\"compiled_entry_bytes_per_set\":" << sizeof(Cache::Set::entries)
      << ",\"pending_probe_bytes_per_set\":" << sizeof(Cache::Set::probes)
      << ",\"set_bytes\":" << sizeof(Cache::Set)
      << ",\"cache_object_bytes\":" << sizeof(Cache)
      << ",\"cold_metadata_bytes_per_cpu\":" << sizeof(Cache)
      << ",\"one_set_metadata_bytes_per_cpu\":" << one_set
      << ",\"maximum_header_bytes_per_cpu\":" << maximum_headers
      << ",\"maximum_decoded_payload_bytes_per_cpu\":" << maximum_payloads
      << ",\"decoded_block_payload_bytes\":" << sizeof(Cache::DecodedBlock)
      << ",\"maximum_metadata_bytes_per_cpu\":" << maximum_metadata
      << ",\"maximum_metadata_bytes_16_cpus\":" << maximum_metadata * 16
      << ",\"frame_bytes\":" << sizeof(Frame)
      << ",\"native_code_descriptor_bytes\":" << sizeof(NativeCode)
      << ",\"lazy_flags_bytes\":" << sizeof(LazyFlags)
      << ",\"lazy_producer_bytes\":" << sizeof(LazyFlags::Producer)
      << ",\"runner_page_bytes\":" << getpagesize()
      << ",\"arena_pressure_flushes\":" << arena.flushes()
      << ",\"arena_reused_address\":true,\"stale_code_invalidation\":true"
      << ",\"cold_allocated_sets\":0,\"first_lookup_allocated_sets\":1,\"after_clear_allocated_sets\":0"
      << ",\"metadata_excludes_allocator_overhead\":true,\"metadata_excludes_executable_mappings\":true}\n";
  } catch (const std::exception& e) {
    std::cerr << "CACHE_ABI_FAIL " << e.what() << '\n';
    return 1;
  }
  return 0;
#else
  std::cout << "CACHE_ABI_SKIP requires_aarch64=1\n";
  return 77;
#endif
}
