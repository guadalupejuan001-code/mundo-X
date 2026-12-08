#pragma once

#include "diagnostic_memory.hpp"

#include "ether_coordinate_field.hpp"
#include "ether_connector_window.hpp"
#include "ether_dense_page_pool.hpp"
#include "ram_bus.hpp"
#include "sparse_ram.hpp"  // Shared host-backing contracts, not a SparseRam instance.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <utility>
#include <vector>

#ifndef MUNDO_X_EXPERIMENTAL_RAM_READ_SPANS
#define MUNDO_X_EXPERIMENTAL_RAM_READ_SPANS 0
#endif
static_assert(MUNDO_X_EXPERIMENTAL_RAM_READ_SPANS == 0 ||
              MUNDO_X_EXPERIMENTAL_RAM_READ_SPANS == 1,
              "Experimental QRAM read spans must be 0 or 1");

namespace cosmic_pc {

// Guest RAM represented by computational-basis rules and optional coherent
// cells. Absent pages are views of the coordinate field. A resident page is
// a field rule with changed words or an exact packed basis vector. Only
// explicitly bound cells use amplitudes: their QuantumAuthority is their sole
// value authority, including CPU, DMA, journal and block accesses.
//
// This is a classical simulator: logical capacity does not create host memory,
// and the packed basis states/backing/amplitudes still consume host resources.
// Mutations and maintenance require the owner to join parallel readers first.
class EtherStateRam {
 public:
  static constexpr std::size_t kPageSize = SparseRam::kPageSize;
  static constexpr std::size_t kReadSpanMaxBytes = kPageSize;
  static constexpr std::size_t kPatternSize = SparseRam::kPatternSize;
  static constexpr std::size_t kCompactStoreBytes = 64;
  static constexpr std::size_t kPagesPerTable = SparseRam::kPagesPerTable;
  static constexpr std::uint64_t kDefaultPayloadLimit = SparseRam::kDefaultPayloadLimit;
  using BudgetExceeded = SparseRam::BudgetExceeded;
  using BudgetAdjustment = SparseRam::BudgetAdjustment;
  using BackingCachePolicy = SparseRam::BackingCachePolicy;
  using ReclaimClock = SparseRam::ReclaimClock;
  using PageBacking = SparseRam::PageBacking;
  using Metrics = SparseRam::Metrics;
  using PressureMetrics = SparseRam::PressureMetrics;
  using ReclaimPreparation = SparseRam::ReclaimPreparation;
  using ByteScan = SparseRam::ByteScan;
  using MediaRead = std::function<bool(std::uint64_t, std::uint8_t*, std::size_t)>;
  using MediaIdentity = std::function<bool()>;
  static constexpr std::size_t kMediaCachePages = 16;
  struct MediaReadStats { std::uint64_t hits = 0, misses = 0, source_reads = 0; };
  struct ConnectorTranslation {
    std::size_t visited = 0, translated = 0, seeded_fragments = 0, indexed_fragments = 0, field_fragments = 0;
    std::uint64_t released = 0;
    bool exhausted = false;
  };
  struct ConnectorReads {
    std::uint64_t seed = 0, literal = 0, cache_hits = 0, shared_hits = 0, decodes = 0;
    std::uint64_t indexed = 0, field = 0, materialized_bytes = 0, elapsed_ns = 0;
  };
  struct WriteFieldStats {
    std::uint64_t compacted_pages = 0, coefficient_pages = 0, saved_bytes = 0;
    std::uint64_t compact_store_64b = 0, extended_compact_store_bytes = 0;
  };
  struct RangeRuleStats {
    std::uint64_t uniform_pages_promoted = 0;
    std::uint64_t partial_uniform_redundant_bytes = 0;
    std::uint64_t zero_suffix_rule_bytes = 0, zero_suffix_rule_pages = 0;
    std::uint64_t periodic_compactions = 0;
    std::uint64_t periodic_saved_metadata_bytes = 0;
    std::uint64_t range_metadata_bytes = 0;
  };

  struct MediaCopyStats {
    std::uint64_t pages_recovered = 0, payload_released = 0;
  };

  class QuantumAuthority {
   public:
    class LocalCheckpoint {
     public:
      virtual ~LocalCheckpoint() = default;
      virtual void restore() noexcept = 0;
    };
    virtual ~QuantumAuthority() = default;
    virtual std::unique_ptr<LocalCheckpoint> checkpoint() { return {}; }
    virtual bool contains(std::uint64_t address) const noexcept = 0;
    virtual bool intersects(std::uint64_t first, std::size_t count) const noexcept {
      for (std::size_t i = 0; i < count; ++i) if (contains(first + i)) return true;
      return false;
    }
    // Return sorted unique addresses in this half-open range. Implementations
    // must support concurrent readers while their state is held stable.
    virtual std::vector<std::uint64_t> bound_addresses(std::uint64_t first,
                                                     std::size_t count) const = 0;
    // Reading an unresolved byte must throw, never measure it implicitly.
    virtual std::uint8_t read(std::uint64_t address) const = 0;
    // A batch either commits completely or leaves the full quantum state
    // unchanged, including phases, correlations, bindings and revision.
    virtual void write(const std::vector<std::pair<std::uint64_t, std::uint8_t>>& bytes) = 0;
    virtual std::uint64_t revision() const noexcept = 0;
    virtual std::size_t state_bytes() const noexcept = 0;
    virtual void reset() noexcept = 0;
    // Optional no-allocation instruction checkpoint. A successful restore
    // reverts all quantum stores in this outer pin scope exactly once; later
    // journal bytes return true without replaying intermediate classical bits.
    virtual void begin_write_scope() noexcept {}
    virtual void end_write_scope() noexcept {}
    virtual void commit_write_scope() noexcept {}
    virtual bool restore_write_scope() noexcept { return false; }
  };

 private:
#if defined(MUNDO_X_ETHER_STATE_RAM_TEST_ACCESS)
  friend struct EtherStateRamMetricsTestAccess;
#endif
  using Bytes = std::array<std::uint8_t, kPageSize>;
  using CoordinateRule = mundo_x::EtherCoordinateRule;
  using CoordinateField = mundo_x::EtherCoordinateField<kPageSize>;
  // Explicit byte encoding keeps every changed word at ten owned bytes on
  // every ABI; no alignment padding is hidden from the resident budget.
  struct Patch {
    static constexpr std::size_t kBytes = sizeof(std::uint16_t) + sizeof(std::uint64_t);
    static constexpr auto kBasis = 0xdacbe722956f41e7ULL;
    std::array<std::uint8_t, kBytes> bytes;
    Patch(std::uint16_t word, std::uint64_t coefficient) noexcept {
      std::memcpy(bytes.data(), &word, sizeof(word));
      coefficient ^= kBasis;
      std::memcpy(bytes.data() + sizeof(word), &coefficient, sizeof(coefficient));
    }
    std::uint16_t word() const noexcept {
      std::uint16_t value; std::memcpy(&value, bytes.data(), sizeof(value)); return value;
    }
    std::uint64_t coefficient() const noexcept {
      std::uint64_t value;
      std::memcpy(&value, bytes.data() + sizeof(std::uint16_t), sizeof(value));
      return value ^ kBasis;
    }
  };
  static_assert(sizeof(Patch) == 10);
  // Keep compact rules that save at least half a dense page, with a bounded
  // number of edits to examine on the read path.
  static constexpr std::size_t kG2MaxChangedWords = (kPageSize / 2 - sizeof(CoordinateRule)) / sizeof(Patch);
  static constexpr std::size_t kG2BatchPages = 64;
  static constexpr std::size_t kPeriodicRangeWindowPages = 64;
  struct PageRecipe {
    CoordinateRule rule;
    std::vector<Patch> changes;
    std::uint64_t payload;
  };
  static constexpr std::uint32_t kNoCleanSlot = UINT32_MAX;
  static constexpr std::uint64_t kNoMediaOffset = UINT64_MAX;
  // File offsets belong to this one immutable mount. Replacing the source also
  // replaces every line, even for another file of the same size.
  struct MediaSource {
    MediaSource(std::uint64_t size, MediaRead read, MediaRead peek, MediaIdentity validate)
        : bytes(size), read(std::move(read)), diagnostic_peek(std::move(peek)),
          validate(std::move(validate)) {}
    const std::uint64_t bytes;
    const MediaRead read;
    const MediaRead diagnostic_peek;
    const MediaIdentity validate;
    struct Line {
      Bytes bytes;
      std::uint64_t offset = kNoMediaOffset;
    };
    std::array<Line, kMediaCachePages> lines;
    std::mutex mutex;
    std::atomic<std::uint64_t> hits{0}, misses{0}, source_reads{0};
    bool needs_validation = true;
    void invalidate() noexcept {
      for (auto& line : lines) line.offset = kNoMediaOffset;
    }
  };

  // Connector lines depend on guest page contents and expire with each window.
  struct MediaReadScratch {
    struct Line {
      std::array<std::uint8_t, EtherPageConnector::kFragmentBytes> bytes;
      std::uint64_t offset = kNoMediaOffset;
    };
    std::mutex mutex;
    std::array<Line, 16> lines;
    std::unique_ptr<EtherConnectorWindow> linked;
  };
  struct BasisPage {
    // Field writes store the full-width coefficients in this vector. Two
    // guest pages can share its state until a writer obtains a private one.
    std::shared_ptr<Bytes> packed;
    std::unique_ptr<const EtherPageConnector> connector;
    std::optional<CoordinateRule> projection;
    std::vector<Patch> changes;
    // Contribution to the incremental delta metrics, not the resident budget.
    std::uint64_t payload_bytes = 0;
    std::uint64_t write_epoch = 0;
    std::uint64_t media_offset = kNoMediaOffset;
    std::uint32_t clean_slot = kNoCleanSlot;
    bool spilled = false;
    bool redundant_rule_words = false;
    bool has_changes = false;
    bool clean() const noexcept { return clean_slot != kNoCleanSlot; }
    bool writable() const noexcept { return packed && packed.unique(); }
    bool from_media() const noexcept { return media_offset != kNoMediaOffset; }
    std::size_t rule_bytes() const noexcept {
      return projection && projection->generated() ? sizeof(CoordinateRule) : kPatternSize;
    }
    std::uint64_t payload() const noexcept {
      if (from_media()) return sizeof(media_offset);
      if (connector) return connector->retained_bytes();
      return packed ? kPageSize : spilled || (!projection && changes.empty()) ? 0 :
          rule_bytes() + changes.capacity() * sizeof(Patch);
    }
    std::uint64_t released_payload() const noexcept {
      return packed && !packed.unique() ? 0 : payload();
    }
  };
  // Count a shared vector once if a write will replace all of its owners.
  struct ReplacementBudget {
    std::uint64_t released = 0;
    std::map<const Bytes*, long> remaining;
    void replace(const BasisPage& page) {
      if (!page.packed || page.packed.unique()) {
        released += page.payload();
        return;
      }
      auto it = remaining.try_emplace(page.packed.get(), page.packed.use_count()).first;
      if (--it->second == 0) released += kPageSize;
    }
  };
  struct CacheLine {
    std::uint64_t page = UINT64_MAX;
    std::uint64_t age = 0;
    std::unique_ptr<Bytes> bytes;
  };
  static constexpr std::size_t kMaxCacheLines = 512;
  static constexpr std::size_t kCacheHintSlots = 2048;
  static constexpr std::size_t kPageLookupSlots = 1024;
  static_assert(kMaxCacheLines <= UINT16_MAX);
  using PageMap = std::map<std::uint64_t, BasisPage>;
  using PageEntry = PageMap::value_type;
  struct PageLookupSlot {
    std::atomic<const PageEntry*> entry{nullptr};
  };
  enum class ConnectorRead { Seed, Literal, Hit, SharedHit, Decode, Indexed, Field, Count };
  static constexpr auto kConnectorReadKinds = static_cast<std::size_t>(ConnectorRead::Count);
  struct Storage {
    explicit Storage(std::uint64_t logical, std::uint64_t budget)
        : logical_bytes(logical), payload_cap(budget) {
      for (auto& count : connector_reads) std::atomic_init(&count, std::uint64_t{0});
    }
    std::uint64_t logical_bytes;
    std::uint64_t payload_cap;
    CoordinateField field;
    EtherDensePagePool<Bytes> dense_pages_pool;
    PageMap pages;
    std::unique_ptr<MediaSource> media;
    MediaReadScratch* media_scratch = nullptr;
    bool media_read_active = false;
    MediaCopyStats media_copy_stats;
    // Parallel readers may replace a hint. The owner joins them before
    // changing the page map, so a loaded entry remains valid for the read.
    mutable std::array<PageLookupSlot, kPageLookupSlots> page_lookup;
    // Map entries stay stable until explicitly erased. Clean eviction visits
    // this compact index instead of walking spilled and dirty guest pages.
    std::vector<PageMap::value_type*> clean_pages;
    std::shared_ptr<QuantumAuthority> quantum;
    std::unique_ptr<PageBacking> backing;
    mutable std::mutex read_mutex;
    mutable std::vector<CacheLine> cache;
    // A hint stores a one-based cache slot. Hits still require the exact tag.
    mutable std::array<std::uint16_t, kCacheHintSlots> cache_hints{};
    mutable std::uint64_t cache_age = 0, cache_hits = 0;
    mutable std::uint64_t backing_reads = 0, backing_read_failures = 0;
    mutable std::uint64_t backing_timed_attempts = 0, backing_read_ns = 0;
    mutable std::uint64_t backing_read_max_ns = 0, backing_lock_wait_ns = 0;
    std::uint64_t backing_writes = 0, backing_overwrites = 0, clean_reclaims = 0;
    std::uint64_t payload = 0;
    std::atomic<std::uint64_t> pattern_delta_pages{0}, pattern_delta_bytes{0};
    std::size_t dense_pages = 0, rule_pages = 0, spilled_pages = 0, media_pages = 0;
    std::size_t connector_pages = 0, linked_connector_pages = 0, materialized_connector_pages = 0;
    std::uint64_t connector_payload = 0, connector_cursor = 0;
    bool observe_connector_reads = false;
    mutable std::array<std::atomic<std::uint64_t>, kConnectorReadKinds> connector_reads{};
    mutable std::atomic<std::uint64_t> connector_materialized_bytes{0}, connector_read_ns{0};
    std::size_t pin_depth = 0, clean_history_pages = 512;
    std::uint64_t pin_epoch = 0, reclaim_cursor = 0, compact_cursor = 0, preparation_cursor = 0;
    bool backing_timing = false;
    bool compact_writes = false;
    bool qram_packed = false;
    std::unique_ptr<const Bytes> coefficient_mask;
    WriteFieldStats write_field_stats;
    RangeRuleStats range_rule_stats;
    std::uint64_t range_first = 0, range_end = 0;
    std::optional<std::uint64_t> pending_range;
    std::array<std::uint64_t, kG2BatchPages> completed_pages{};
    std::size_t completed_page_count = 0;
    BackingCachePolicy cache_policy = BackingCachePolicy::Fixed;
    PressureMetrics pressure;
  };

 public:
  class MediaReadWindow {
   public:
    explicit MediaReadWindow(Storage* state = nullptr) {
      if (!state || state->media_read_active) return;
      state_ = state;
      state_->media_read_active = true;
      if (auto& media = state->media) {
        media->needs_validation = true;
        if (!media->validate) media->invalidate();
      }
      if (state->connector_pages == state->materialized_connector_pages) return;
      scratch_.reset(new (std::nothrow) MediaReadScratch);
      if (!scratch_) return;
      if (state->linked_connector_pages) scratch_->linked.reset(new (std::nothrow) EtherConnectorWindow);
      state_->media_scratch = scratch_.get();
    }
    MediaReadWindow(const MediaReadWindow&) = delete;
    MediaReadWindow& operator=(const MediaReadWindow&) = delete;
    ~MediaReadWindow() {
      if (!state_) return;
      state_->media_scratch = nullptr;
      state_->media_read_active = false;
    }

   private:
    Storage* state_ = nullptr;
    std::unique_ptr<MediaReadScratch> scratch_;
  };

  [[nodiscard]] MediaReadWindow media_read_window() { return MediaReadWindow(&state()); }

  class WritePins {
   public:
    WritePins(const WritePins&) = delete;
    WritePins& operator=(const WritePins&) = delete;
    WritePins(WritePins&& other) noexcept
        : owner_(std::exchange(other.owner_, nullptr)), quantum_(std::move(other.quantum_)) {}
    ~WritePins() {
      if (owner_ && --owner_->pin_depth == 0 && quantum_) quantum_->end_write_scope();
    }
   private:
    friend class EtherStateRam;
    explicit WritePins(Storage* owner) noexcept : owner_(owner), quantum_(owner->quantum) {}
    Storage* owner_;
    std::shared_ptr<QuantumAuthority> quantum_;
  };

  static std::uint64_t default_budget(std::uint64_t logical_bytes) noexcept {
    return SparseRam::default_budget(logical_bytes);
  }
  explicit EtherStateRam(std::uint64_t logical_bytes)
      : EtherStateRam(logical_bytes, default_budget(logical_bytes)) {}
  EtherStateRam(std::uint64_t logical_bytes, std::uint64_t payload_cap_bytes)
      : storage_(std::make_unique<Storage>(logical_bytes, payload_cap_bytes)) {}
  EtherStateRam(const EtherStateRam&) = delete;
  EtherStateRam& operator=(const EtherStateRam&) = delete;
  EtherStateRam(EtherStateRam&&) noexcept = default;
  EtherStateRam& operator=(EtherStateRam&&) noexcept = default;

  const char* backend_name() const noexcept {
    if (qram_packed()) return "qram-packed";
    return seeded_field() ? "g2ram" : "ether-state-ram";
  }
  bool qram_packed() const noexcept { return state().qram_packed; }
  std::uint64_t size() const noexcept { return storage_ ? storage_->logical_bytes : 0; }
  bool empty() const noexcept { return size() == 0; }
  std::size_t allocated_pages() const noexcept { return state().dense_pages; }
  std::size_t pattern_pages() const noexcept { return state().rule_pages; }
  std::size_t spilled_pages() const noexcept { return state().spilled_pages; }
  std::uint64_t allocated_bytes() const noexcept { return state().payload; }
  std::uint64_t budget_bytes() const noexcept { return state().payload_cap; }
  std::uint64_t backing_cache_bytes() const noexcept {
    std::size_t allocated = 0;
    for (const auto& line : state().cache) allocated += bool(line.bytes);
    return allocated * kPageSize;
  }
  std::size_t clean_backing_pages() const noexcept { return state().clean_pages.size(); }
  bool has_page_backing() const noexcept { return bool(state().backing); }
  bool has_pinned_writes() const noexcept { return state().pin_depth != 0; }
  std::uint64_t quantum_revision() const noexcept {
    return state().quantum ? state().quantum->revision() : 0;
  }
  std::size_t quantum_state_bytes() const noexcept {
    return state().quantum ? state().quantum->state_bytes() : 0;
  }
  void attach_quantum_authority(std::shared_ptr<QuantumAuthority> authority) {
    if (!authority || state().quantum || has_pinned_writes())
      throw std::invalid_argument("EtherStateRam expects one unpinned quantum authority");
    const auto bindings = authority->bound_addresses(0, static_cast<std::size_t>(size()));
    for (auto address : bindings)
      if (address >= size()) throw std::out_of_range("Quantum cell outside guest RAM");
    const auto pins = pin_writes();
    for (auto address : bindings) prepare_write(address, 1);
    state().quantum = std::move(authority);
    for (auto address : bindings) {
      auto& page = *find_page(address / kPageSize);
      mark_write(address / kPageSize, page);
      store_basis_byte(*page.packed, address % kPageSize, 0);
    }
  }
  const std::shared_ptr<QuantumAuthority>& quantum_authority() const noexcept { return state().quantum; }
  std::unique_ptr<QuantumAuthority::LocalCheckpoint> checkpoint_quantum() {
    return state().quantum ? state().quantum->checkpoint() : nullptr;
  }

  // The callback publishes the corresponding binding in the provider. All
  // fallible basis preparation precedes it, so there is no second byte owner
  // and no allocation after the authority changes.
  template <class Binder>
  void bind_quantum_byte(std::uint64_t address, Binder&& binder) {
    check_range(address, 1);
    if (!state().quantum || is_quantum(address) || has_pinned_writes())
      throw std::invalid_argument("Quantum bind requires an unbound byte outside a write scope");
    const auto previous = read_byte(address);
    prepare_write(address, 1);
    std::forward<Binder>(binder)(previous);
    auto& page = *find_page(address / kPageSize);
    mark_write(address / kPageSize, page);
    store_basis_byte(*page.packed, address % kPageSize, 0);
  }
  template <class Unbinder>
  void unbind_quantum_byte(std::uint64_t address, Unbinder&& unbinder) {
    check_range(address, 1);
    if (!is_quantum(address) || has_pinned_writes())
      throw std::invalid_argument("Quantum unbind requires a bound byte outside a write scope");
    // Validate determinism before any representation work. The provider also
    // validates while unbinding, so no measurement is introduced by transfer.
    (void)state().quantum->read(address);
    prepare_write(address, 1);
    const auto value = std::forward<Unbinder>(unbinder)();
    auto& page = *find_page(address / kPageSize);
    mark_write(address / kPageSize, page);
    store_basis_byte(*page.packed, address % kPageSize, value);
  }

  void attach_page_backing(std::unique_ptr<PageBacking> backing,
                           BackingCachePolicy policy = BackingCachePolicy::Fixed,
                           std::size_t clean_history_pages = 512) {
    if (!backing || state().backing || seeded_field() || field_writes() || !clean_history_pages || has_pinned_writes())
      throw std::invalid_argument("EtherStateRam expects one backing and a clean page history");
    auto cache_pages = cache_capacity(state().payload_cap, policy);
    if (policy == BackingCachePolicy::Adaptive)
      cache_pages = std::min<std::size_t>(cache_pages,
          (state().payload_cap - std::min(state().payload, state().payload_cap)) / kPageSize);
    state().cache.resize(cache_pages);
    state().cache_policy = policy;
    state().clean_history_pages = clean_history_pages;
    state().backing = std::move(backing);
  }
  [[nodiscard]] WritePins pin_writes() noexcept {
    auto& s = state();
    if (s.pin_depth++ == 0) {
      if (++s.pin_epoch == 0) {
        for (auto& item : s.pages) item.second.write_epoch = 0;
        s.pin_epoch = 1;
      }
      if (s.quantum) s.quantum->begin_write_scope();
    }
    return WritePins(&s);
  }
  void commit_write_scope() noexcept {
    if (has_pinned_writes() && state().quantum) state().quantum->commit_write_scope();
  }
  void set_backing_read_timing_enabled(bool enabled) noexcept { state().backing_timing = enabled; }
  void enable_compact_writes() noexcept { state().compact_writes = true; }
  bool compact_writes_enabled() const noexcept { return state().compact_writes && !state().backing; }
  void configure_qram_packed() {
    auto& s = state();
    if (has_pinned_writes() || s.backing || s.media || seeded_field())
      throw std::invalid_argument("QRAM needs the boot-time zero background");
    s.qram_packed = true;
    enable_compact_writes();
  }
  void configure_seeded_field(std::uint64_t seed, std::uint64_t zero_prefix_bytes, bool field_writes = false) {
    if (state().qram_packed || has_pinned_writes() || has_page_backing() ||
        zero_prefix_bytes % kPageSize || zero_prefix_bytes > size())
      throw std::invalid_argument("Seeded Ether requires an unbacked field and a page-aligned boot prefix");
    std::unique_ptr<Bytes> mask;
    if (field_writes) {
      mask = std::make_unique<Bytes>();
      EtherFieldFragment::full_basis({seed, 0}).read(0, mask->data(), mask->size());
    }
    reset_zero();
    state().field.configure(seed, zero_prefix_bytes / kPageSize);
    state().coefficient_mask = std::move(mask);
    enable_compact_writes();
  }
  bool seeded_field() const noexcept { return state().field.active(); }
  bool field_writes() const noexcept { return storage_ && state().coefficient_mask; }
  WriteFieldStats write_field_stats() const noexcept { return state().write_field_stats; }
  RangeRuleStats range_rule_stats() const noexcept {
    auto result = state().range_rule_stats;
    result.range_metadata_bytes = state().field.range_bytes();
    return result;
  }
  std::uint64_t field_seed() const noexcept { return state().field.seed(); }
  std::uint64_t field_zero_prefix_bytes() const noexcept { return state().field.zero_prefix_bytes(); }
  std::size_t media_reference_pages() const noexcept { return state().media_pages; }
  MediaCopyStats media_copy_stats() const noexcept { return state().media_copy_stats; }
  std::size_t connector_pages() const noexcept { return state().connector_pages; }
  std::uint64_t connector_payload_bytes() const noexcept { return state().connector_payload; }
  void observe_connector_reads(bool enabled) noexcept { state().observe_connector_reads = enabled; }
  ConnectorReads connector_reads() const noexcept {
    const auto get = [&](ConnectorRead kind) {
      return state().connector_reads[static_cast<std::size_t>(kind)].load(std::memory_order_relaxed);
    };
    return {get(ConnectorRead::Seed), get(ConnectorRead::Literal), get(ConnectorRead::Hit),
            get(ConnectorRead::SharedHit), get(ConnectorRead::Decode), get(ConnectorRead::Indexed), get(ConnectorRead::Field),
            state().connector_materialized_bytes.load(std::memory_order_relaxed),
            state().connector_read_ns.load(std::memory_order_relaxed)};
  }

  MediaReadStats media_read_stats() const noexcept {
    const auto& media = state().media;
    if (!media) return {};
    return {media->hits.load(std::memory_order_relaxed), media->misses.load(std::memory_order_relaxed),
            media->source_reads.load(std::memory_order_relaxed)};
  }

  bool attach_readonly_media(std::uint64_t bytes, MediaRead read, MediaRead diagnostic_peek = {},
                             MediaIdentity validate = {}) {
    if (has_pinned_writes() || state().media_pages) return false;
    if ((!seeded_field() && !state().qram_packed) || !bytes || !read) {
      state().media.reset();
      return false;
    }
    state().media = std::make_unique<MediaSource>(bytes, std::move(read), std::move(diagnostic_peek), std::move(validate));
    return true;
  }

  // Replace already committed bytes only after comparing them to the media transfer.
  std::size_t reference_media_transfer(std::uint64_t address, std::uint64_t media_offset,
                                       const std::uint8_t* received, std::size_t count) noexcept {
    const auto& media = state().media;
    if (!media || !received || has_pinned_writes() || address > size() || count > size() - address ||
        media_offset > media->bytes || count > media->bytes - media_offset) return 0;
    const auto prefix = (kPageSize - address % kPageSize) % kPageSize;
    if (prefix >= count) return 0;
    std::size_t referenced = 0;
    for (std::size_t pos = prefix; count - pos >= kPageSize; pos += kPageSize) {
      const auto index = (address + pos) / kPageSize;
      auto* page = find_page(index);
      if (!page || page->spilled || page->from_media() ||
          (!field_writes() && !page->packed) || quantum_intersects(address + pos, kPageSize)) continue;
      if (field_writes()) {
        Bytes expected;
        try {
          read_block(address + pos, expected.data(), expected.size());
        } catch (const std::exception&) { continue; }
        if (std::memcmp(expected.data(), received + pos, kPageSize) != 0) continue;
      } else if (std::memcmp(page->packed->data(), received + pos, kPageSize) != 0) continue;
      install_media(index, *page, media_offset + pos);
      ++referenced;
    }
    return referenced;
  }

  std::uint64_t metadata_bytes() const noexcept {
    // std::map's three links/color are conservatively charged separately.
    return sizeof(*this) + sizeof(Storage) + state().pages.size() *
        (sizeof(std::pair<const std::uint64_t, BasisPage>) + 4 * sizeof(void*)) +
        (field_writes() ? kPageSize : 0) + (state().media ? sizeof(MediaSource) : 0) +
        state().field.range_bytes() +
        state().cache.capacity() * sizeof(CacheLine) +
        state().clean_pages.capacity() * sizeof(PageMap::value_type*);
  }
  Metrics metrics() const noexcept {
    auto result = Metrics{};
    result.logical_bytes = size();
    result.allocated_bytes = allocated_bytes();
    result.budget_bytes = budget_bytes();
    result.metadata_bytes = metadata_bytes();
    result.allocated_pages = allocated_pages();
    result.pattern_pages = pattern_pages();
    result.spilled_pages = spilled_pages();
    result.backing_bytes = static_cast<std::uint64_t>(spilled_pages()) * kPageSize;
    result.backing_reads = state().backing_reads;
    result.backing_writes = state().backing_writes;
    result.backing_cache_hits = state().cache_hits;
    result.backing_cache_bytes = backing_cache_bytes();
    result.backing_cache_capacity_bytes = state().cache.size() * kPageSize;
    result.backing_overwrite_pages = state().backing_overwrites;
    result.page_state_vectors = state().pages.size();
    result.backing_clean_pages = clean_backing_pages();
    result.backing_clean_reclaims = state().clean_reclaims;
    result.pattern_delta_pages = state().pattern_delta_pages.load(std::memory_order_relaxed);
    result.pattern_delta_bytes = state().pattern_delta_bytes.load(std::memory_order_relaxed);
    return result;
  }
  PressureMetrics pressure_metrics() const noexcept {
    auto result = state().pressure;
    result.backing_timing_enabled = state().backing_timing;
    result.backing_read_attempts = state().backing_reads + state().backing_read_failures;
    result.backing_read_failures = state().backing_read_failures;
    result.backing_timed_attempts = state().backing_timed_attempts;
    result.backing_read_ns = state().backing_read_ns;
    result.backing_read_max_ns = state().backing_read_max_ns;
    result.backing_lock_wait_ns = state().backing_lock_wait_ns;
    return result;
  }

  template <bool Synchronized = true>
  std::uint8_t read_byte(std::uint64_t address) const {
    check_range(address, 1);
    if (is_quantum(address)) return state().quantum->read(address);
    const auto index = address / kPageSize;
    const auto* page = find_page(index);
    const auto inside = static_cast<std::size_t>(address % kPageSize);
    if (!page) return state().field.rule_at(index).byte(inside);
    if (page->packed) return basis_byte(*page->packed, inside);
    if (!page->spilled) return rule_byte<Synchronized>(index, page, inside);
    std::uint8_t value;
    read_backing<Synchronized>(index, inside, &value, 1);
    return value;
  }
  // Borrowed from the current page representation. The owner must keep RAM
  // and mappings stable for the whole read grant, including COW and reclaim.
  struct ResidentReadView {
    const std::uint8_t* bytes = nullptr;
    const std::uint8_t* xor_base = nullptr;
  };
  ResidentReadView resident_read_view(std::uint64_t address, std::size_t count) const noexcept {
    const auto* packed = packed_span(address, count);
    if (!packed) return {};
    const auto inside = address % kPageSize;
    const auto* mask = state().coefficient_mask.get();
    return {packed->data() + inside, mask ? mask->data() + inside : nullptr};
  }
  const std::uint8_t* resident_span(std::uint64_t address, std::size_t count) const noexcept {
    if (field_writes()) return nullptr;
    const auto* bytes = packed_span(address, count);
    return bytes ? bytes->data() + address % kPageSize : nullptr;
  }
  bool has_writable_representation(std::uint64_t address, std::size_t count) const noexcept {
    return packed_span(address, count) != nullptr;
  }

 private:
  const Bytes* packed_span(std::uint64_t address, std::size_t count) const noexcept {
    if (!count || address >= size() || count > size() - address ||
        count > kPageSize - address % kPageSize || quantum_intersects(address, count)) return nullptr;
    const auto* page = find_page(address / kPageSize);
    return page ? page->packed.get() : nullptr;
  }

 public:
  // Copy ordinary bytes that can be resolved without backing I/O. Untouched
  // pages and compact rules have exact values without allocating memory.
  template <bool Synchronized = true>
  bool try_read_present_block(std::uint64_t address, std::uint8_t* destination,
                             std::size_t count) const {
    const auto inside = static_cast<std::size_t>(address % kPageSize);
    if (!destination || !count || address >= size() || count > size() - address ||
        count > kPageSize - inside || quantum_intersects(address, count)) return false;
    const auto index = address / kPageSize;
    const auto* page = find_page(index);
    if (page && page->from_media()) return false;
    if (page && page->packed) {
      transfer_basis(inside, page->packed->data() + inside, destination, count);
      return true;
    }
    if (!page || !page->spilled) {
      copy_rule<Synchronized>(index, page, inside, destination, count);
      return true;
    }
    const auto& s = state();
    std::unique_lock<std::mutex> lock(s.read_mutex, std::defer_lock);
    const auto lock_start = s.backing_timing ? ReclaimClock::now() : ReclaimClock::time_point{};
    if constexpr (Synchronized) lock.lock();
    if (s.backing_timing) s.backing_lock_wait_ns += elapsed(lock_start);
    return copy_cached_line(s, index, inside, destination, count);
  }

  template <bool Synchronized = true>
  void read_block(std::uint64_t address, std::uint8_t* destination, std::size_t count) const {
    check_range(address, count);
    if (count && !destination) throw std::invalid_argument("EtherStateRam null read destination");
    const auto cells = quantum_values(address, count); // Reject before exposing a partial operand.
    const auto first = address;
    auto* const output = destination;
    while (count) {
      const auto inside = static_cast<std::size_t>(address % kPageSize);
      const auto chunk = std::min(count, kPageSize - inside);
      const auto index = address / kPageSize;
      const auto* page = find_page(index);
      if (page && page->packed) transfer_basis(inside, page->packed->data() + inside, destination, chunk);
      else if (page && page->spilled) read_backing<Synchronized>(index, inside, destination, chunk);
      else copy_rule<Synchronized>(index, page, inside, destination, chunk);
      address += chunk; destination += chunk; count -= chunk;
    }
    for (const auto& cell : cells) output[cell.first - first] = cell.second;
  }

  // The caller owns the VM/RAM for the duration of acquisition, as for a DMA
  // read. The returned value owns every correction and survives later stores;
  // it is a content hint, never permission to read a stale page as current.
  std::optional<mundo_x::EtherSeedPageV1> seed_page_snapshot(std::uint64_t address) const {
    using SeedPage = mundo_x::EtherSeedPageV1;
    static_assert(kPageSize == SeedPage::page_bytes);
    if (!seeded_field() || address % kPageSize || address > size() ||
        kPageSize > size() - address || quantum_intersects(address, kPageSize)) return std::nullopt;
    const auto index = address / kPageSize;
    const auto* page = find_page(index);
    // Reject before allocating/copying a correction list. Dense and connector
    // formats keep their normal read path and are not reverse-engineered here.
    if (page && (page->packed || page->connector || page->spilled || page->from_media() ||
                 page->changes.size() > SeedPage::max_corrections)) return std::nullopt;
    const auto rule = rule_at(index, page);
    if (!rule.generated() || rule.coordinate % SeedPage::words) return std::nullopt;
    SeedPage result;
    result.seed = rule.value;
    result.first_word = rule.coordinate;
    if (page) {
      result.corrections.reserve(page->changes.size());
      for (const auto& change : page->changes)
        result.corrections.push_back({change.word(), change.coefficient()});
    }
    if (!result.valid()) return std::nullopt;
    return result;
  }

  // Strict observational read. Unlike read_block(), this does not populate
  // lookup/decode caches, touch LRU state, account timing, read ordinary providers,
  // or ask a quantum authority for a value. Immutable connector fragments are
  // decoded into local scratch only. Already cached media/backing is usable.
  // Uncached media is allowed only through the separately supplied immutable
  // diagnostic source. Its host I/O latency is not a hard real-time bound.
  // The owner must stop all guest writers for the entire diagnostic snapshot.
  // Failure leaves the caller's destination unchanged.
  DiagnosticReadStatus diagnostic_peek_block(std::uint64_t address,
      std::uint8_t* destination, std::size_t count) const {
    using Status = DiagnosticReadStatus;
    if (count > kDiagnosticReadMaxBytes || address > size() || count > size() - address ||
        (count && !destination)) return Status::InvalidRange;
    if (!count) return Status::Ok;
    if (quantum_intersects(address, count)) return Status::QuantumBound;
    std::array<std::uint8_t, kDiagnosticReadMaxBytes> staged;
    const auto total = count;
    auto* output = staged.data();
    const auto& s = state();
    while (count) {
      const auto index = address / kPageSize;
      const auto inside = static_cast<std::size_t>(address % kPageSize);
      const auto chunk = std::min(count, kPageSize - inside);
      // find_page() changes page_lookup even through a const reference.
      const auto it = s.pages.find(index);
      const BasisPage* page = it == s.pages.end() ? nullptr : &it->second;
      if (page && page->packed) {
        transfer_basis(inside, page->packed->data() + inside, output, chunk);
      } else if (page && page->spilled) {
        std::lock_guard<std::mutex> lock(s.read_mutex);
        const CacheLine* cached = nullptr;
        for (const auto& line : s.cache)
          if (line.page == index && line.bytes) { cached = &line; break; }
        if (!cached) return Status::BackingUnavailable;
        std::memcpy(output, cached->bytes->data() + inside, chunk);
      } else if (page && page->connector) {
        const auto& connector = *page->connector;
        constexpr auto fragment_bytes = EtherPageConnector::kFragmentBytes;
        std::array<std::uint8_t, fragment_bytes> fragment;
        for (std::size_t done = 0; done < chunk;) {
          const auto position = inside + done;
          const auto number = position / fragment_bytes;
          const auto offset = position % fragment_bytes;
          const auto part = std::min(chunk - done, fragment_bytes - offset);
          if (connector.fragment_kind(number) == EtherPageConnector::FragmentKind::Compressed) {
            if (!connector.read_fragment(number, fragment.data())) return Status::DecodeFailed;
            std::memcpy(output + done, fragment.data() + offset, part);
          } else if (!connector.read_addressable(number, offset, output + done, part)) {
            return Status::DecodeFailed;
          }
          done += part;
        }
      } else if (page && page->from_media()) {
        if (!s.media || page->media_offset > s.media->bytes ||
            inside > s.media->bytes - page->media_offset ||
            chunk > s.media->bytes - page->media_offset - inside) return Status::MediaUnavailable;
        std::unique_lock<std::mutex> lock;
        if (s.media_read_active) lock = std::unique_lock<std::mutex>(s.media->mutex);
        for (std::size_t done = 0; done < chunk;) {
          const auto position = page->media_offset + inside + done;
          const auto number = position / kPageSize;
          const auto offset = static_cast<std::size_t>(position % kPageSize);
          const auto part = std::min(chunk - done, kPageSize - offset);
          const auto& line = s.media->lines[number % kMediaCachePages];
          if (s.media_read_active && !s.media->needs_validation && line.offset == number * kPageSize) {
            std::memcpy(output + done, line.bytes.data() + offset, part);
          } else {
            if (!s.media->diagnostic_peek) return Status::MediaUnavailable;
            try {
              if (!s.media->diagnostic_peek(position, output + done, part)) return Status::MediaUnavailable;
            } catch (...) { return Status::MediaUnavailable; }
          }
          done += part;
        }
      } else {
        // These variants evaluate only pure coordinate rules and patches.
        copy_rule<false>(index, page, inside, output, chunk);
      }
      address += chunk;
      output += chunk;
      count -= chunk;
    }
    std::memcpy(destination, staged.data(), total);
    return Status::Ok;
  }

  ByteScan scan_until_byte(std::uint64_t first, std::size_t count, std::uint8_t value) const {
    check_range(first, count);
    std::size_t examined = 0, neon_bytes = 0;
    std::uint8_t last = 0;
    Bytes bytes;
    while (examined < count) {
      const auto address = first + examined;
      const auto inside = static_cast<std::size_t>(address % kPageSize);
      const auto chunk = std::min(count - examined, kPageSize - inside);
      // A scan observes bytes in order. Do not reject an unresolved cell after
      // a previous matching byte that the guest would never have accessed.
      if (quantum_intersects(address, chunk)) {
        for (std::size_t i = 0; i < chunk; ++i) {
          last = read_byte(address + i);
          ++examined;
          if (last == value) return {examined, last, neon_bytes};
        }
      } else {
        // Packed pages store XOR coefficients with field writes enabled.
        // Decode them in the comparison instead of copying the page first.
        const auto* packed = packed_span(address, chunk);
        const auto* basis = packed && field_writes() ? state().coefficient_mask->data() + inside : nullptr;
        if (!packed) read_block(address, bytes.data(), chunk);
        const auto* data = packed ? packed->data() + inside : bytes.data();
        const auto match = byte_range_scan::equal(data, static_cast<unsigned>(chunk), value, basis);
        neon_bytes += match.neon_bytes;
        if (match.bytes != chunk) return {examined + match.bytes + 1, value, neon_bytes};
        last = data[chunk - 1] ^ (basis ? basis[chunk - 1] : 0);
        examined += chunk;
      }
    }
    return {examined, last, neon_bytes};
  }

  void write_byte(std::uint64_t address, std::uint8_t value) {
    check_range(address, 1);
    if (is_quantum(address)) {
      state().quantum->write({{address, value}});
      return;
    }
    const auto index = address / kPageSize;
    auto* page = find_page(index);
    const auto inside = static_cast<std::size_t>(address % kPageSize);
    if (!page || !page->writable()) {
      if ((!page || !page->spilled) && (page && page->packed ?
            basis_byte(*page->packed, inside) : rule_byte(index, page, inside)) == value) return;
      if (try_write_rule(page, address, &value, 1, nullptr)) return;
      prepare_write(address, 1);
      page = find_page(index);
    }
    mark_write(index, *page);
    store_basis_byte(*page->packed, inside, value);
  }

  // Materialization is transactional with respect to values. Eviction may
  // change residency, but every target remains unchanged on any exception.
  void prepare_write(std::uint64_t address, std::size_t count) {
    prepare_dense_pages(address, count, false);
  }

 private:
  void prepare_dense_pages(std::uint64_t address, std::size_t count, bool replace_full_pages) {
    check_range(address, count);
    if (!count) return;
    const auto first = address / kPageSize;
    const auto last = (address + count - 1) / kPageSize;
    const auto end = address + count;
    const auto replaces_page = [&](std::uint64_t index) {
      return replace_full_pages && !(index == first && address % kPageSize) &&
          !(index == last && end % kPageSize);
    };
    ReplacementBudget replaced_payload;
    std::size_t missing = 0;
    for (auto index = first; index <= last; ++index) {
      const auto* page = find_page(index);
      if (!page || !page->writable()) {
        if (page) replaced_payload.replace(*page);
        ++missing;
      }
    }
    ensure_space(std::uint64_t(missing) * kPageSize - replaced_payload.released, first, last, missing);
    struct Prepared { std::uint64_t index; std::shared_ptr<Bytes> bytes; };
    std::vector<Prepared> prepared;
    prepared.reserve(missing);
    std::size_t promotions = 0;
    // Allocate nodes before publishing any new representation. Empty nodes
    // represent zero exactly and are safe even if a later allocation fails.
    for (auto index = first; index <= last; ++index) {
      auto* page = find_page(index);
      if (page && page->writable()) continue;
      auto bytes = state().dense_pages_pool.allocate();
      if (replaces_page(index)) fill_basis(*bytes, 0, kPageSize, 0);
      else if (page && page->packed) *bytes = *page->packed;
      else if (page && page->spilled) {
        ++promotions;
        ++state().pressure.write_promotion_attempts;
        const auto start = ReclaimClock::now();
        read_backing<true>(index, 0, bytes->data(), kPageSize);
        state().pressure.write_promotion_ns += elapsed(start);
      } else {
        copy_rule(index, page, 0, bytes->data(), kPageSize);
        transfer_basis(0, bytes->data(), bytes->data(), kPageSize);
      }
      prepared.push_back({index, std::move(bytes)});
    }
    reserve_clean_slots(promotions);
    for (const auto& item : prepared) {
      if (!find_page(item.index)) {
        auto result = state().pages.try_emplace(item.index);
        add_accounting(result.first->second);
      }
    }
    for (auto& item : prepared) {
      auto& entry = *state().pages.find(item.index);
      auto& page = entry.second;
      const bool replaced = replaces_page(item.index);
      const bool promoted = page.spilled && !replaced;
      if (page.spilled && replaced) {
        // Every allocation and partial-page recovery has succeeded. This path
        // is used only when no undo operand or quantum batch can still fail.
        state().backing->discard(item.index);
        invalidate_cache(item.index);
        ++state().backing_overwrites;
      }
      remove_accounting(page);
      page.packed = std::move(item.bytes);
      page.connector.reset();
      page.projection.reset();
      page.media_offset = kNoMediaOffset;
      page.spilled = false;
      page.redundant_rule_words = false;
      set_changes(page, {});
      // A promoted backing copy remains clean until the actual write.
      if (promoted) {
        mark_clean(entry);
        ++state().pressure.write_promotions;
      }
      add_accounting(page);
    }
    for (auto index = first; index <= last; ++index) mark_pin(*find_page(index));
  }

 public:
  void write_block(std::uint64_t address, const std::uint8_t* source, std::size_t count,
                   std::uint8_t* previous = nullptr) {
    check_range(address, count);
    if (count && !source) throw std::invalid_argument("EtherStateRam null write source");
    if (!count) return;
    const auto inside = static_cast<std::size_t>(address % kPageSize);
    const bool full_page_batch = seeded_field() && !previous && !has_pinned_writes() &&
        !inside && count % kPageSize == 0 && (field_writes() || count / kPageSize <= kG2BatchPages) &&
        !quantum_intersects(address, count);
    if (full_page_batch && write_g2_pages(address / kPageSize, source, count / kPageSize)) return;
    if (count <= kPageSize - inside) {
      const auto index = address / kPageSize;
      auto* page = find_page(index);
      if (page && page->writable() &&
          allocated_bytes() <= resident_payload_limit() && !quantum_intersects(address, count)) {
        // A dense ordinary page needs no materialization. Capture the undo
        // bytes before dirtying its backing and keep it pinned as usual.
        auto* data = page->packed->data() + inside;
        if (previous) transfer_basis(inside, data, previous, count);
        mark_write(index, *page);
        transfer_basis(inside, source, data, count);
        if (seeded_field() && !full_page_batch) remember_complete_pages(address, count);
        return;
      }
      if (try_write_rule(page, address, source, count, previous)) return;
    }
    const auto bindings = quantum_addresses(address, count);
    std::vector<std::pair<std::uint64_t, std::uint8_t>> updates;
    updates.reserve(bindings.size());
    for (auto cell : bindings) updates.emplace_back(cell, source[cell - address]);
    // Read the complete old operand before materialization or either commit.
    if (previous) read_block(address, previous, count);
    // Full ordinary pages need no old data when the caller requests no undo.
    // A coherent batch retains the old basis state until its provider commits.
    prepare_dense_pages(address, count, previous == nullptr && bindings.empty());
    if (!updates.empty()) state().quantum->write(updates);
    commit_bytes(address, source, count, bindings);
    if (seeded_field() && !full_page_batch && bindings.empty())
      remember_complete_pages(address, count);
  }

  void finish_bulk_writes() noexcept {
    if (!state().completed_page_count || has_pinned_writes()) return;
    auto& completed = state().completed_page_count;
    while (completed) {
      const auto index = state().completed_pages[--completed];
      const auto* page = find_page(index);
      if (!page || !page->writable() || quantum_intersects(index * kPageSize, kPageSize)) continue;
      compact_committed_page(index, *page);
    }
  }

  void fill(std::uint64_t address, std::uint8_t value, std::size_t count) {
    check_range(address, count);
    if (!count) return;
    const auto bindings = quantum_addresses(address, count);
    std::vector<std::pair<std::uint64_t, std::uint8_t>> updates;
    updates.reserve(bindings.size());
    for (auto cell : bindings) updates.emplace_back(cell, value);
    if (seeded_field() && !has_pinned_writes()) {
      fill_field(address, value, count, updates);
      return;
    }
    if (value == 0 && !seeded_field()) {
      fill_zero(address, count, updates);
      return;
    }
    // Zeroing large untouched regions is a rule operation, not a dense 64 GiB
    // allocation. Pins retain dense pages needed for an instruction rollback.
    if (!has_pinned_writes()) {
      const auto pins = pin_writes();
      const auto first_full = address / kPageSize + (address % kPageSize != 0);
      const auto end = address + count;
      const auto end_full = end / kPageSize;
      std::vector<std::uint64_t> coherent_pages;
      for (auto cell : bindings) {
        const auto page = cell / kPageSize;
        if (page >= first_full && page < end_full &&
            (coherent_pages.empty() || coherent_pages.back() != page))
          coherent_pages.push_back(page);
      }
      std::vector<std::uint64_t> full_pages;
      if (value == 0) {
        for (auto it = state().pages.lower_bound(first_full);
             it != state().pages.end() && it->first < end_full; ++it)
          full_pages.push_back(it->first);
      } else {
        full_pages.reserve(static_cast<std::size_t>(end_full - std::min(first_full, end_full)));
        for (auto page = first_full; page < end_full; ++page) full_pages.push_back(page);
      }
      if (address % kPageSize)
        prepare_write(address, std::min(count, kPageSize - static_cast<std::size_t>(address % kPageSize)));
      if (end % kPageSize && end / kPageSize != address / kPageSize)
        prepare_write(end - end % kPageSize, static_cast<std::size_t>(end % kPageSize));
      if (first_full == end_full && address % kPageSize == 0 && end % kPageSize)
        prepare_write(address, count);
      for (auto index : coherent_pages) prepare_write(index * kPageSize, kPageSize);
      std::uint64_t next_payload = 0;
      ReplacementBudget replaced_payload;
      for (auto index : full_pages) {
        if (std::binary_search(coherent_pages.begin(), coherent_pages.end(), index)) continue;
        const auto* page = find_page(index);
        if (page) replaced_payload.replace(*page);
        if (value) next_payload += kPatternSize;
      }
      const auto additional = next_payload > replaced_payload.released ?
          next_payload - replaced_payload.released : 0;
      const auto first = address / kPageSize, last = (end - 1) / kPageSize;
      ensure_space(additional, first, last, 0);
      if (value) for (auto index : full_pages) if (!find_page(index)) {
        const auto result = state().pages.try_emplace(index);
        add_accounting(result.first->second);
      }
      if (!updates.empty()) state().quantum->write(updates);
      const auto pattern = std::uint64_t{0x0101010101010101ULL} * value;
      for (auto index : full_pages)
        if (!std::binary_search(coherent_pages.begin(), coherent_pages.end(), index)) set_rule(index, pattern);
      for (auto index : coherent_pages) {
        auto& page = *find_page(index);
        mark_write(index, page);
        fill_basis(*page.packed, 0, kPageSize, value);
      }
      commit_fill_edges(address, value, count);
      for (auto cell : bindings) store_basis_byte(*find_page(cell / kPageSize)->packed, cell % kPageSize, 0);
      return;
    }
    prepare_write(address, count);
    if (!updates.empty()) state().quantum->write(updates);
    for_each_chunk(address, count, [&](std::uint64_t index, std::size_t inside, std::size_t chunk) {
      auto& page = *find_page(index);
      mark_write(index, page);
      fill_basis(*page.packed, inside, chunk, value);
    });
    // Bound cells deliberately have no independent value in the basis image.
    for (auto cell : bindings) store_basis_byte(*find_page(cell / kPageSize)->packed, cell % kPageSize, 0);
  }

  bool restore_byte(std::uint64_t address, std::uint8_t value) noexcept {
    if (address >= size()) return false;
    if (is_quantum(address)) {
      if (state().quantum->restore_write_scope()) return true;
      try { state().quantum->write({{address, value}}); return true; } catch (...) { return false; }
    }
    const auto index = address / kPageSize;
    auto* page = find_page(index);
    const auto inside = static_cast<std::size_t>(address % kPageSize);
    if (!page) return rule_byte(index, nullptr, inside) == value;
    if (!page->packed) {
      if (page->spilled) return false;
      if (page->connector) {
        try { return rule_byte(index, page, inside) == value; }
        catch (...) { return false; }
      }
      const auto word = static_cast<std::uint16_t>(inside / kPatternSize);
      const auto patch = find_rule_word(page->changes, word);
      if (!pinned(*page) || patch == page->changes.end() || patch->word() != word)
        return rule_byte(index, page, inside) == value;
      // A pinned compact store retained this word, even if it returned to
      // the background. Bytewise rollback never allocates or promotes it.
      const auto base = rule_at(index, page).word(word);
      const auto restored = replace_byte(base ^ patch->coefficient(), inside % kPatternSize, value);
      auto changes = std::move(page->changes);
      *patch = Patch(word, restored ^ base);
      set_changes(*page, std::move(changes));
      page->redundant_rule_words |= restored == base;
      return true;
    }
    // Journaled stores preflighted a writable page. A shared page cannot
    // need a change during rollback without a preceding private write.
    if (!page->writable()) return basis_byte(*page->packed, inside) == value;
    mark_write(index, *page);
    store_basis_byte(*page->packed, inside, value);
    return true;
  }

  bool try_fill_repeating_page(std::uint64_t target, std::uint64_t pattern) {
    check_range(target, kPageSize);
    if (target % kPageSize || has_pinned_writes() || quantum_intersects(target, kPageSize)) return false;
    const auto index = target / kPageSize;
    const auto* current = find_page(index);
    const bool needs_rule = !(CoordinateRule{pattern} == state().field.rule_at(index));
    if (seeded_field()) {
      if (needs_rule) install_uniform_field_rule(index, pattern);
      if (current) erase_page(index);
      return true;
    }
    const auto released = current ? current->released_payload() : 0;
    ensure_space(needs_rule && released < kPatternSize ? kPatternSize - released : 0, index, index, 0);
    if (needs_rule && !current) {
      const auto result = state().pages.try_emplace(index);
      add_accounting(result.first->second);
    }
    set_rule(index, pattern);
    return true;
  }
  bool try_copy_compact_page(std::uint64_t source, std::uint64_t target) {
    check_range(source, kPageSize); check_range(target, kPageSize);
    if (source % kPageSize || target % kPageSize || has_pinned_writes() ||
        quantum_intersects(source, kPageSize) ||
        quantum_intersects(target, kPageSize)) return false;
    const auto* page = find_page(source / kPageSize);
    if (page && page->packed) {
      // Let the implicit-destination path keep its own CPU diagnostics.
      if (state().backing || !find_page(target / kPageSize)) return false;
      share_packed(*page, target / kPageSize);
      return true;
    }
    if (page && page->spilled) return false;
    if (page && page->connector) return false;
    if (page && page->from_media()) {
      copy_media_page(target / kPageSize, page->media_offset);
      return true;
    }
    if (!seeded_field()) {
      if (page && !page->changes.empty()) return false;
      return try_fill_repeating_page(target, rule_at(source / kPageSize, page).value);
    }

    // A copied rule keeps its source coordinate. The target may therefore
    // reproduce a different part of the field without allocating its bytes.
    const auto index = target / kPageSize;
    const auto rule = rule_at(source / kPageSize, page);
    if (!rule.generated() && (!page || page->changes.empty()))
      return try_fill_repeating_page(target, rule.value);
    const bool projected = !(rule == state().field.rule_at(index));
    auto changes = page ? page->changes : std::vector<Patch>{};
    const bool needs_page = projected || !changes.empty();
    const auto payload = needs_page ?
        (projected && rule.generated() ? sizeof(CoordinateRule) : kPatternSize) +
        changes.capacity() * sizeof(Patch) : 0;
    const auto* old = find_page(index);
    const auto released = old ? old->released_payload() : 0;
    ensure_space(payload > released ? payload - released : 0, index, index, !old && needs_page);
    if (!old && needs_page) state().pages.try_emplace(index);
    install_rule(index, rule, std::move(changes));
    return true;
  }
  bool try_copy_resident_block(std::uint64_t source, std::uint64_t target, std::size_t count) {
    check_range(source, count); check_range(target, count);
    if (!count || count > kPageSize - source % kPageSize || count > kPageSize - target % kPageSize ||
        (source < target + count && target < source + count) ||
        quantum_intersects(source, count) || quantum_intersects(target, count)) return false;
    const auto* from = find_page(source / kPageSize);
    auto* to = find_page(target / kPageSize);
    if (from && from->from_media() && !has_pinned_writes()) {
      const auto offset = source % kPageSize;
      if (offset == target % kPageSize && count >= kPageSize - 64) {
        const auto first = target - offset;
        if (size() - first >= kPageSize && !quantum_intersects(first, kPageSize) &&
            media_matches_edge(from->media_offset, first, 0, offset) &&
            media_matches_edge(from->media_offset, first, offset + count, kPageSize)) {
          copy_media_page(target / kPageSize, from->media_offset);
          return true;
        }
      } else if (state().qram_packed && to && try_recover_media_copy(*from, *to, offset, target, count)) {
        return true;
      }
    }
    if (!from || !from->packed) return false;
    const auto offset = source % kPageSize;
    if (offset == target % kPageSize) {
      if (to && from->packed == to->packed) return true;
      // REP often performs its first element separately. Share the whole
      // vector only after proving the untouched bytes already agree.
      if (count >= kPageSize - 64 && !state().backing && !has_pinned_writes() &&
          size() - (source - offset) >= kPageSize && size() - (target - offset) >= kPageSize &&
          !quantum_intersects(source - offset, kPageSize) &&
          !quantum_intersects(target - offset, kPageSize) && (!to || !to->spilled)) {
        const auto finish = offset + count;
        const auto index = target / kPageSize;
        if (matches_copy_edge(index, to, *from->packed, 0, offset) &&
            matches_copy_edge(index, to, *from->packed, finish, kPageSize)) {
          share_packed(*from, target / kPageSize);
          return true;
        }
      }
    }
    if (!to || !to->writable()) return false;
    mark_write(target / kPageSize, *to);
    const auto into = target % kPageSize;
    if (field_writes() && offset != into) {
      Bytes operand;
      transfer_basis(offset, from->packed->data() + offset, operand.data(), count);
      transfer_basis(into, operand.data(), to->packed->data() + into, count);
    } else {
      ram_bus::transfer(to->packed->data() + into, from->packed->data() + offset, count);
    }
    return true;
  }
  bool try_copy_to_implicit_page(std::uint64_t source, std::uint64_t target) {
    check_range(source, kPageSize); check_range(target, kPageSize);
    if (source % kPageSize || target % kPageSize || has_pinned_writes() ||
        quantum_intersects(source, kPageSize) || quantum_intersects(target, kPageSize)) return false;
    const auto* from = find_page(source / kPageSize);
    const auto index = target / kPageSize;
    if (from && from->from_media() && !find_page(index)) {
      copy_media_page(index, from->media_offset);
      return true;
    }
    if (!from || !from->packed || find_page(index)) return false;
    if (!state().backing) {
      share_packed(*from, index);
      return true;
    }

    // Direct copies require space for both pages. The ordinary copy path
    // can stage source bytes and reclaim payload before writing its target.
    const auto limit = resident_payload_limit();
    if (limit < kPageSize || allocated_bytes() > limit - kPageSize) return false;
    auto payload = state().dense_pages_pool.allocate();
    *payload = *from->packed;
    auto& page = state().pages.try_emplace(index).first->second;
    page.packed = std::move(payload);
    set_changes(page, std::move(page.changes));
    add_accounting(page);
    return true;
  }

  bool compact_repeating_page(std::uint64_t address) noexcept {
    if (address >= size()) return false;
    return compact_page(address / kPageSize);
  }
  bool compact_exact_repeating_page(std::uint64_t address) noexcept {
    return address < size() && compact_page(address / kPageSize, 0);
  }

  // Rewrite the field only between execution windows, with readers joined.
  std::size_t compact_periodic_rules(std::uint64_t address, std::size_t count) {
    check_range(address, count);
    if (address % kPageSize || count % kPageSize || has_pinned_writes() || state().media_read_active)
      return 0;
    const auto saved = state().field.compact_periodic(address / kPageSize, (address + count) / kPageSize);
    if (saved) {
      ++state().range_rule_stats.periodic_compactions;
      state().range_rule_stats.periodic_saved_metadata_bytes += saved;
    }
    return saved;
  }
  bool has_pending_range_compaction() const noexcept { return state().pending_range.has_value(); }

  // Run between execution windows, after all reader workers have joined.
  // A deadline bounds the scan plus at most one in-flight page translation.
  ConnectorTranslation translate_connector_pages(EtherPageConnector::Codec codec,
      std::size_t max_visited, std::uint64_t recent_writes, ReclaimClock::time_point deadline,
      bool linked_seed = false,
      EtherPageConnector::ReadMode mode = EtherPageConnector::ReadMode::DecodeWindow) noexcept {
    static_assert(EtherPageConnector::kPageBytes == kPageSize);
    ConnectorTranslation result;
    auto& s = state();
    if (!seeded_field() || has_pinned_writes() || s.media_read_active) return result;
    if (field_writes() && mode != EtherPageConnector::ReadMode::FieldCache) return result;
    auto it = s.pages.lower_bound(s.connector_cursor);
    while (it != s.pages.end() && result.visited < max_visited && ReclaimClock::now() < deadline) {
      const auto index = it->first;
      auto& page = (it++)->second;
      ++result.visited;
      s.connector_cursor = index + 1;
      if (!page.writable() || (page.write_epoch && s.pin_epoch - page.write_epoch < recent_writes) ||
          quantum_intersects(index * kPageSize, kPageSize)) continue;
      try {
        constexpr auto kMinimumSaving = kPageSize / 4;
        const bool use_field = linked_seed || mode == EtherPageConnector::ReadMode::FieldCache;
        const auto origin = use_field ? std::optional{s.field.rule_at(index)} : std::nullopt;
        Bytes operand;
        const auto* input = page.packed->data();
        if (field_writes()) {
          transfer_basis(0, input, operand.data(), operand.size());
          input = operand.data();
        }
        auto connector = EtherPageConnector::translate(input, codec, kPageSize - kMinimumSaving, origin, mode);
        if (!connector) continue;
        result.released += kPageSize - connector->retained_bytes();
        result.seeded_fragments += connector->seeded_fragments();
        result.indexed_fragments += connector->indexed_fragments();
        result.field_fragments += connector->field_fragments();
        remove_accounting(page);
        page.packed.reset();
        page.connector = std::move(connector);
        set_changes(page, std::move(page.changes));
        add_accounting(page);
        ++result.translated;
      } catch (const std::bad_alloc&) {
        break;
      }
    }
    result.exhausted = it == s.pages.end();
    return result;
  }
  std::size_t compact_repeating_pages(std::size_t max_pages,
                                      std::size_t* visited_pages = nullptr) noexcept {
    if (visited_pages) *visited_pages = 0;
    if (!max_pages || has_pinned_writes()) return 0;
    if (max_pages >= kPeriodicRangeWindowPages && has_pending_range_compaction() && !state().media_read_active) {
      const auto first = *std::exchange(state().pending_range, std::nullopt);
      try {
        compact_periodic_rules(first * kPageSize, kPeriodicRangeWindowPages * kPageSize);
      } catch (const std::bad_alloc&) {
        // Range compaction prepares all nodes before replacing any rules.
      }
      max_pages -= kPeriodicRangeWindowPages;
    }
    if (!max_pages || !allocated_pages()) return 0;
    std::size_t compacted = 0, scanned = 0;
    auto it = state().pages.lower_bound(state().compact_cursor);
    if (it == state().pages.end()) it = state().pages.begin();
    const auto visit_limit = std::min(max_pages, state().pages.size());
    while (scanned < visit_limit && allocated_pages()) {
      const auto index = (it++)->first;
      ++scanned;
      state().compact_cursor = index + 1;
      // Periodic work packs repeating pages. Pressure reclaim also considers deltas.
      if (compact_page(index, 0)) ++compacted;
      if (it == state().pages.end()) it = state().pages.begin();
    }
    if (visited_pages) *visited_pages = scanned;
    return compacted;
  }
  std::size_t trim_zero_pages() noexcept {
    std::size_t removed = 0;
    for (auto it = state().pages.begin(); it != state().pages.end();) {
      const auto index = it++->first;
      const auto* page = find_page(index);
      if (!page || pinned(*page) || page->spilled || !is_zero(index, *page)) continue;
      if (!(state().field.rule_at(index) == CoordinateRule{}) && !page->writable()) continue;
      set_rule(index, 0);
      ++removed;
    }
    return removed;
  }

  ReclaimPreparation prepare_reclaim(std::size_t ready_limit, ReclaimClock::time_point deadline) {
    ReclaimPreparation result;
    ready_limit = std::min(ready_limit, state().clean_history_pages);
    if (!state().backing || has_pinned_writes() || state().dense_pages == clean_backing_pages() ||
        clean_backing_pages() >= ready_limit || ReclaimClock::now() >= deadline) return result;
    std::array<PageBacking::PageWrite, PageBacking::kMaxWritePages> writes{};
    const auto selection_limit = std::min(writes.size(), ready_limit - clean_backing_pages());
    const auto visit_limit = std::min(state().pages.size(), 4 * kPagesPerTable);
    std::size_t count = 0, candidates = 0;
    auto it = state().pages.lower_bound(state().preparation_cursor);
    for (std::size_t visited = 0; visited < visit_limit && candidates < selection_limit &&
         state().dense_pages > clean_backing_pages() && ReclaimClock::now() < deadline; ++visited) {
      if (it == state().pages.end()) it = state().pages.begin();
      const auto current = it++;
      const auto index = current->first;
      auto& page = current->second;
      state().preparation_cursor = index + 1;
      if (!page.packed || page.clean()) continue;
      ++candidates;
      const auto before = allocated_bytes();
      if (compact_page(index, (3 * kPageSize / 4 - kPatternSize) / sizeof(Patch))) {
        const auto released = before - allocated_bytes();
        result.released_bytes += released;
        if (kPageSize - released <= kPageSize / 2) ++result.compact_up_to_2k;
        else ++result.compact_up_to_3k;
      } else {
        ++result.dense_pages;
        writes[count++] = {index, page.packed->data()};
      }
    }
    if (!count) return result;
    if (ReclaimClock::now() >= deadline) {
      state().preparation_cursor = writes[0].page;
      return result;
    }
    try {
      reserve_clean_slots(count);
      const auto committed = state().backing->prepare_pages(writes.data(), count, deadline);
      if (committed > count) throw std::logic_error("Backing returned an invalid committed prefix");
      for (std::size_t i = 0; i < committed; ++i) {
        mark_clean(*state().pages.find(writes[i].page));
        invalidate_cache(writes[i].page);
      }
      result.backed_pages = committed;
      state().backing_writes += committed;
      if (committed < count) state().preparation_cursor = writes[committed].page;
    } catch (...) {
      state().preparation_cursor = writes[0].page;
      result.backing_failed = true;
    }
    return result;
  }

  BudgetAdjustment adjust_payload_budget(std::uint64_t target, std::size_t reclaim_pages,
      ReclaimClock::time_point deadline = ReclaimClock::time_point::max(),
      std::size_t clean_reclaim_pages = 0) {
    if (has_pinned_writes()) return BudgetAdjustment::Blocked;
    const auto desired_cache = state().backing ? cache_capacity(target, state().cache_policy) : 0;
    const auto guest_target = target -
        (state().cache_policy == BackingCachePolicy::Adaptive ? desired_cache * kPageSize : 0);
    const auto before = allocated_bytes();
    if (before > guest_target) {
      reclaim_clean_pages(guest_target, clean_reclaim_pages, deadline);
      const SparseRam::PacedReclaimScope scope(
          deadline != ReclaimClock::time_point::max() && reclaim_pages &&
          allocated_bytes() > guest_target ? state().backing.get() : nullptr);
      bool yielded = false;
      for (std::size_t reclaimed = 0; reclaimed < reclaim_pages &&
           allocated_bytes() > guest_target && !yielded && ReclaimClock::now() < deadline;) {
        const auto released = reclaim_budget_group(guest_target, reclaim_pages - reclaimed, deadline, yielded);
        if (!released) break;
        reclaimed += released;
      }
    }
    if (allocated_bytes() > guest_target) {
      const auto used = allocated_bytes();
      if (state().backing && used < before) {
        // Keep a small write reserve while Android schedules the next slice.
        // The old cap would let the guest refill the entire reclaimed region.
        const auto limit = resident_payload_limit();
        const auto old_headroom = limit - std::min(limit, used);
        const auto reserve = std::min<std::uint64_t>(std::max<std::size_t>(1, reclaim_pages / 2),
                                                     old_headroom / kPageSize) * kPageSize;
        state().payload_cap -= old_headroom - reserve;
      }
      return state().backing || allocated_pages() ? BudgetAdjustment::Reclaiming : BudgetAdjustment::Blocked;
    }
    // Preserve retained cache entries across resizing, including growth.
    if (desired_cache < state().cache.size()) {
      std::vector<CacheLine> resized;
      resized.reserve(desired_cache);
      // Favor recently read pages when the cache must shrink.
      std::sort(state().cache.begin(), state().cache.end(),
          [](const CacheLine& a, const CacheLine& b) {
            if ((a.page == UINT64_MAX) != (b.page == UINT64_MAX)) return a.page != UINT64_MAX;
            return a.age > b.age;
          });
      for (std::size_t i = 0; i < desired_cache; ++i) resized.push_back(std::move(state().cache[i]));
      state().cache.swap(resized);
      state().cache_hints.fill(0);
      for (const auto& line : state().cache)
        if (line.page != UINT64_MAX) remember_cache_line(state(), line);
    } else state().cache.resize(desired_cache);
    state().payload_cap = target;
    return BudgetAdjustment::Applied;
  }

  void reset_zero() noexcept {
    std::vector<PageMap::value_type*>{}.swap(state().clean_pages);
    for (auto& slot : state().page_lookup) slot.entry.store(nullptr, std::memory_order_relaxed);
    state().pages.clear();
    state().pattern_delta_pages.store(0, std::memory_order_relaxed);
    state().pattern_delta_bytes.store(0, std::memory_order_relaxed);
    state().field.reset(false);
    state().completed_page_count = 0;
    state().payload = 0;
    state().dense_pages = state().rule_pages = state().spilled_pages = 0;
    state().media_pages = 0;
    state().media_copy_stats = {};
    if (state().media) state().media->invalidate();
    state().connector_pages = state().linked_connector_pages = state().materialized_connector_pages = 0;
    state().connector_payload = state().connector_cursor = 0;
    for (auto& count : state().connector_reads) count.store(0, std::memory_order_relaxed);
    state().connector_materialized_bytes.store(0, std::memory_order_relaxed);
    state().connector_read_ns.store(0, std::memory_order_relaxed);
    state().write_field_stats = {};
    state().range_rule_stats = {};
    state().range_first = state().range_end = 0;
    state().pending_range.reset();
    state().backing_reads = state().backing_writes = state().backing_read_failures = 0;
    state().backing_timed_attempts = state().backing_read_ns = state().backing_read_max_ns = 0;
    state().backing_lock_wait_ns = state().cache_hits = state().backing_overwrites = 0;
    state().cache_age = state().clean_reclaims = state().reclaim_cursor = state().compact_cursor = 0;
    state().preparation_cursor = 0;
    state().pressure = {};
    state().cache_hints.fill(0);
    for (auto& line : state().cache) { line.page = UINT64_MAX; line.age = 0; line.bytes.reset(); }
    if (state().backing) state().backing->reset();
    if (state().quantum) state().quantum->reset();
  }
  void reset_for_boot() noexcept {
    reset_zero();
    state().field.reset(true);
  }
  void clear() noexcept { reset_zero(); }

 private:
  std::unique_ptr<Storage> storage_;
  Storage& state() noexcept { return *storage_; }
  const Storage& state() const noexcept { return *storage_; }
  std::uint8_t basis_byte(const Bytes& stored, std::size_t offset) const noexcept {
    const auto* mask = state().coefficient_mask.get();
    return mask ? stored[offset] ^ (*mask)[offset] : stored[offset];
  }
  void store_basis_byte(Bytes& stored, std::size_t offset, std::uint8_t value) const noexcept {
    const auto* mask = state().coefficient_mask.get();
    stored[offset] = mask ? value ^ (*mask)[offset] : value;
  }
  void transfer_basis(std::size_t offset, const std::uint8_t* source, std::uint8_t* target,
                      std::size_t count) const noexcept {
    const auto* mask = state().coefficient_mask.get();
    if (mask) {
      ram_bus::transfer_with_basis(target, source, mask->data() + offset, count);
    } else {
      ram_bus::transfer(target, source, count);
    }
  }
  void fill_basis(Bytes& stored, std::size_t offset, std::size_t count, std::uint8_t value) const noexcept {
    auto* target = stored.data() + offset;
    if (!field_writes()) {
      std::memset(target, value, count);
      return;
    }
    const auto* basis = state().coefficient_mask->data() + offset;
    for (std::size_t i = 0; i < count; ++i) target[i] = value ^ basis[i];
  }
  void remember_complete_pages(std::uint64_t address, std::size_t count) noexcept {
    if (field_writes() && !has_pinned_writes()) {
      for_each_chunk(address, count, [&](std::uint64_t index, std::size_t, std::size_t chunk) {
        if (chunk < EtherPageConnector::kFragmentBytes) return;
        const auto* page = find_page(index);
        if (page && page->writable() && !quantum_intersects(index * kPageSize, kPageSize))
          compact_committed_page(index, *page);
      });
      return;
    }
    if (count < kPageSize) return;
    const auto first = address / kPageSize + (address % kPageSize != 0);
    const auto end = (address + count) / kPageSize;
    auto& completed = state().completed_page_count;
    for (auto index = first; index < end && completed < kG2BatchPages; ++index)
      state().completed_pages[completed++] = index;
    finish_bulk_writes();
  }

  // Whole-page writes may describe an existing coordinate, a repeating
  // value, or either with corrections. Each candidate is checked against
  // every word before G2Ram drops the original block.
  std::optional<PageRecipe> g2_recipe(std::uint64_t index, const std::uint8_t* bytes) const {
    constexpr auto words = kPageSize / kPatternSize;
    const auto implicit = state().field.rule_at(index);
    const auto current = rule_at(index, find_page(index));
    const bool test_current = !(current == implicit);
    std::size_t implicit_changes = 0, current_changes = 0;
    std::uint64_t majority = 0;
    std::size_t votes = 0;
    for (std::size_t i = 0; i < words; ++i) {
      const auto word = load_rule_word(bytes + i * kPatternSize);
      if (implicit_changes <= kG2MaxChangedWords) implicit_changes += word != implicit.word(i);
      if (test_current && current_changes <= kG2MaxChangedWords) current_changes += word != current.word(i);
      // Any constant pattern worth keeping occurs in more than half the
      // words. Find that candidate without building a frequency table.
      if (!votes) { majority = word; votes = 1; }
      else if (word == majority) ++votes;
      else --votes;
      // Each cancelled pair contains two different words. A repeating seed
      // must differ from at least one of them, regardless of the remaining input.
      if (implicit_changes > kG2MaxChangedWords &&
          (!test_current || current_changes > kG2MaxChangedWords) &&
          (i + 1 - votes) / 2 > kG2MaxChangedWords) return std::nullopt;
    }
    const auto cost = [&](CoordinateRule candidate, std::size_t changes) -> std::uint64_t {
      if (changes > kG2MaxChangedWords) return kPageSize;
      if (!changes && candidate == implicit) return 0;
      const auto rule_bytes = candidate.generated() && !(candidate == implicit) ?
          sizeof(CoordinateRule) : kPatternSize;
      return rule_bytes + changes * sizeof(Patch);
    };
    auto rule = implicit;
    auto differences = implicit_changes;
    auto payload = cost(rule, differences);
    if (test_current && cost(current, current_changes) < payload) {
      rule = current;
      differences = current_changes;
      payload = cost(rule, differences);
    }
    if (payload && votes && !(CoordinateRule{majority} == rule)) {
      std::size_t irregular = 0;
      for (std::size_t i = 0; i < words && irregular <= kG2MaxChangedWords; ++i)
        irregular += load_rule_word(bytes + i * kPatternSize) != majority;
      if (cost(CoordinateRule{majority}, irregular) < payload) {
        rule = CoordinateRule{majority};
        differences = irregular;
        payload = cost(rule, differences);
      }
    }
    if (payload >= kPageSize) return std::nullopt;

    PageRecipe recipe{rule, {}, payload};
    recipe.changes.reserve(differences);
    for (std::size_t i = 0; recipe.changes.size() < differences && i < words; ++i) {
      const auto coefficient = load_rule_word(bytes + i * kPatternSize) ^ rule.word(i);
      if (coefficient) recipe.changes.emplace_back(static_cast<std::uint16_t>(i), coefficient);
    }
    recipe.payload += (recipe.changes.capacity() - recipe.changes.size()) * sizeof(Patch);
    return recipe;
  }

  std::unique_ptr<const EtherPageConnector> field_recipe(std::uint64_t index, const std::uint8_t* bytes) const {
    return EtherPageConnector::translate(bytes, {}, kPageSize - kPageSize / 4,
        state().field.rule_at(index), EtherPageConnector::ReadMode::FieldCache);
  }
  void record_compaction(std::uint64_t bytes) noexcept {
    if (!field_writes()) return;
    ++state().write_field_stats.compacted_pages;
    state().write_field_stats.saved_bytes += kPageSize - bytes;
  }
  void install_field_connector(BasisPage& page, std::unique_ptr<const EtherPageConnector> connector) noexcept {
    remove_accounting(page);
    page.packed.reset();
    page.connector = std::move(connector);
    page.projection.reset();
    page.media_offset = kNoMediaOffset;
    set_changes(page, {});
    page.redundant_rule_words = false;
    add_accounting(page);
  }
  void compact_committed_page(std::uint64_t index, const BasisPage& page) noexcept {
    Bytes bytes;
    const auto* input = page.packed->data();
    if (field_writes()) {
      transfer_basis(0, input, bytes.data(), bytes.size());
      input = bytes.data();
    }
    try {
      if (auto recipe = g2_recipe(index, input)) {
        record_compaction(recipe->payload);
        install_rule(index, recipe->rule, std::move(recipe->changes));
      } else if (field_writes()) {
        if (auto connector = field_recipe(index, input)) {
          record_compaction(connector->retained_bytes());
          install_field_connector(*find_page(index), std::move(connector));
        }
      }
    } catch (const std::bad_alloc&) {
      // The original coefficients remain the committed state.
    }
  }

  bool write_g2_pages(std::uint64_t first, const std::uint8_t* source, std::size_t count) {
    struct PageUpdate {
      std::optional<PageRecipe> recipe;
      std::unique_ptr<const EtherPageConnector> connector;
      std::shared_ptr<Bytes> dense;
    };
    std::vector<PageUpdate> updates;
    updates.reserve(count);
    ReplacementBudget replaced;
    std::uint64_t next_payload = 0;
    bool has_recipe = false;
    for (std::size_t i = 0; i < count; ++i) {
      const auto index = first + i;
      auto recipe = g2_recipe(index, source + i * kPageSize);
      auto connector = !recipe && field_writes() ? field_recipe(index, source + i * kPageSize) : nullptr;
      next_payload += recipe ? recipe->payload : connector ? connector->retained_bytes() : kPageSize;
      if (const auto* old = find_page(index)) replaced.replace(*old);
      has_recipe |= recipe.has_value();
      updates.push_back({std::move(recipe), std::move(connector), {}});
    }
    if (!has_recipe && !field_writes()) return false;

    // Prepare the entire store before exposing a single byte. In particular,
    // the source may be a currently resident span being replaced by the store.
    PageMap new_nodes;
    for (std::size_t i = 0; i < count; ++i) {
      auto& update = updates[i];
      if (update.recipe && !update.recipe->payload) continue;
      if (!find_page(first + i)) new_nodes.try_emplace(first + i);
      if (!update.recipe && !update.connector) {
        update.dense = state().dense_pages_pool.allocate();
        transfer_basis(0, source + i * kPageSize, update.dense->data(), kPageSize);
      }
    }
    const auto additional = next_payload > replaced.released ? next_payload - replaced.released : 0;
    ensure_space(additional, first, first + count - 1, new_nodes.size());
    state().pages.merge(new_nodes);
    for (std::size_t i = 0; i < count; ++i) {
      auto& update = updates[i];
      const auto index = first + i;
      if (update.recipe) {
        record_compaction(update.recipe->payload);
        install_rule(index, update.recipe->rule, std::move(update.recipe->changes));
      } else {
        auto& page = *find_page(index);
        mark_write(index, page);
        if (update.connector) {
          record_compaction(update.connector->retained_bytes());
          install_field_connector(page, std::move(update.connector));
          continue;
        }
        if (field_writes()) ++state().write_field_stats.coefficient_pages;
        remove_accounting(page);
        page.packed = std::move(update.dense);
        page.connector.reset();
        page.projection.reset();
        page.media_offset = kNoMediaOffset;
        set_changes(page, {});
        page.redundant_rule_words = false;
        add_accounting(page);
      }
    }
    return true;
  }
  static constexpr std::size_t kMaxZeroFillPrefix = 256;
  bool has_zero_fill_prefix(std::uint64_t index, std::size_t count) const {
    const auto* page = find_page(index);
    if (!page || page->spilled || page->connector || page->from_media()) return false;
    if (page->packed)
      return std::memcmp(page->packed->data(), state().coefficient_mask->data(), count) == 0;
    // The first MOVNTDQ stores can leave compact corrections to the seed.
    // Decode only the prefix they wrote. Media/backing and coherent cells
    // never participate in this proof.
    std::array<std::uint8_t, kMaxZeroFillPrefix> prefix;
    copy_rule(index, page, 0, prefix.data(), count);
    return std::all_of(prefix.begin(), prefix.begin() + count, [](auto byte) { return byte == 0; });
  }
  void fill_field(std::uint64_t address, std::uint8_t value, std::size_t count,
                  const std::vector<std::pair<std::uint64_t, std::uint8_t>>& updates) {
    const auto offset = static_cast<std::size_t>(address % kPageSize);
    const auto prefix = offset ? std::min(count, kPageSize - offset) : 0;
    const auto pages = (count - prefix) / kPageSize;
    const auto first = (address + prefix) / kPageSize;
    const auto end = first + pages;
    const auto suffix = count - prefix - pages * kPageSize;
    const auto suffix_start = address + prefix + pages * kPageSize;
    const auto pattern = std::uint64_t{0x0101010101010101ull} * value;
    // The streaming zero loop can enter after one or two 128-byte rounds
    // have already executed. Validate every *untouched* byte before replacing
    // the whole page with a zero rule. With seeded writes, zero is the mask.
    if (value == 0 && offset && offset <= kMaxZeroFillPrefix && count == kPageSize - offset &&
        field_writes() && updates.empty() && !quantum_intersects(address - offset, kPageSize)) {
      const auto index = address / kPageSize;
      if (has_zero_fill_prefix(index, offset) && try_promote_uniform_rule(index, 0)) {
        auto& stats = state().range_rule_stats;
        stats.zero_suffix_rule_bytes += count;
        ++stats.zero_suffix_rule_pages;
        return;
      }
    }
    // A partial fill only needs a private page if it changes the implicit
    // field or has a page override. Bound cells still go through their owner.
    const auto needs_store = [&](std::uint64_t start, std::size_t bytes) {
      if (!bytes) return false;
      const auto index = start / kPageSize;
      return !updates.empty() || find_page(index) ||
             !(state().field.rule_at(index) == CoordinateRule{pattern});
    };
    const auto prefix_store = needs_store(address, prefix) ? prefix : 0;
    const auto suffix_store = needs_store(suffix_start, suffix) ? suffix : 0;
    const auto redundant = prefix - prefix_store + suffix - suffix_store;
    if (!pages && !prefix_store && !suffix_store) {
      state().range_rule_stats.partial_uniform_redundant_bytes += redundant;
      return;
    }
    std::optional<CoordinateField::Fill> range;
    if (pages) range.emplace(state().field.prepare_fill(first, end, pattern));

    const auto pins = pin_writes();
    prepare_write(address, prefix_store);
    prepare_write(suffix_start, suffix_store);
    if (!updates.empty()) state().quantum->write(updates);
    if (range) {
      state().field.commit_fill(std::move(*range));
      auto it = state().pages.lower_bound(first);
      while (it != state().pages.end() && it->first < end) erase_page((it++)->first);
    }
    commit_fill_edges(address, value, prefix_store);
    commit_fill_edges(suffix_start, value, suffix_store);
    state().range_rule_stats.partial_uniform_redundant_bytes += redundant;
  }
  void fill_zero(std::uint64_t address, std::size_t count,
                  const std::vector<std::pair<std::uint64_t, std::uint8_t>>& updates) {
    const bool retain_dense = has_pinned_writes();
    const auto pins = pin_writes();
    const auto first = address / kPageSize, last = (address + count - 1) / kPageSize;
    const auto end = address + count;
    std::vector<std::uint64_t> affected;
    for (auto it = state().pages.lower_bound(first); it != state().pages.end() && it->first <= last; ++it) {
      affected.push_back(it->first);
      // A previous journal may need the current dense representation. Keep
      // all resident targets stable while partial edge pages are prepared.
      if (it->second.packed) mark_pin(it->second);
    }
    for (auto index : affected) {
      auto* page = find_page(index);
      if (!page || page->writable()) continue;
      const auto begin = std::max(address, index * kPageSize);
      const auto finish = begin + std::min<std::uint64_t>(end - begin, kPageSize - begin % kPageSize);
      const bool full_page = finish - begin == kPageSize;
      // Untouched zeros remain implicit, even inside a CPU pin scope. A full
      // unpinned compact/backed page can be discarded after quantum commit;
      // only a partial nonzero state needs its previous bytes recovered.
      if (full_page && (!page->packed || !retain_dense)) continue;
      if (!page->packed && !page->spilled && is_zero(index, *page)) continue;
      prepare_write(begin, static_cast<std::size_t>(finish - begin));
    }
    if (!updates.empty()) state().quantum->write(updates);
    for (auto index : affected) {
      auto* page = find_page(index);
      if (!page) continue;
      const auto begin = std::max(address, index * kPageSize);
      const auto finish = begin + std::min<std::uint64_t>(end - begin, kPageSize - begin % kPageSize);
      const bool full_page = finish - begin == kPageSize;
      if (full_page && (!page->packed || !retain_dense)) erase_page(index);
      else if (page->packed) {
        mark_write(index, *page);
        fill_basis(*page->packed, begin % kPageSize, static_cast<std::size_t>(finish - begin), 0);
      }
    }
  }
  static std::uint64_t elapsed(ReclaimClock::time_point start) noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        ReclaimClock::now() - start).count());
  }
  static std::size_t cache_capacity(std::uint64_t budget, BackingCachePolicy policy) noexcept {
    // Fixed cache is the legacy host-side auxiliary allowance. Adaptive cache
    // is charged inside the resident limit and reserves at most 1/128 of it.
    if (policy == BackingCachePolicy::Fixed) return 16;
    return static_cast<std::size_t>(std::min<std::uint64_t>(kMaxCacheLines, budget / (128 * kPageSize)));
  }
  void check_range(std::uint64_t address, std::size_t count) const {
    if (address > size() || static_cast<std::uint64_t>(count) > size() - address)
      throw std::out_of_range("EtherStateRam address outside logical RAM");
  }
  static std::size_t page_lookup_slot(std::uint64_t index) noexcept {
    return (index ^ (index >> 10) ^ (index >> 20)) & (kPageLookupSlots - 1);
  }
  BasisPage* find_page(std::uint64_t index) noexcept {
    return const_cast<BasisPage*>(std::as_const(*this).find_page(index));
  }
  const BasisPage* find_page(std::uint64_t index) const noexcept {
    const auto& data = state();
    auto& slot = data.page_lookup[page_lookup_slot(index)].entry;
    if (const auto* entry = slot.load(std::memory_order_relaxed))
      if (entry->first == index) return &entry->second;
    const auto it = data.pages.find(index);
    if (it == data.pages.end()) return nullptr;
    slot.store(&*it, std::memory_order_relaxed);
    return &it->second;
  }
  bool is_quantum(std::uint64_t address) const noexcept {
    return state().quantum && state().quantum->contains(address);
  }
  bool quantum_intersects(std::uint64_t address, std::size_t count) const noexcept {
    return count && state().quantum && state().quantum->intersects(address, count);
  }
  std::vector<std::uint64_t> quantum_addresses(std::uint64_t address, std::size_t count) const {
    if (!quantum_intersects(address, count)) return {};
    auto result = state().quantum->bound_addresses(address, count);
    auto previous = address;
    bool first = true;
    for (auto cell : result) {
      if (cell < address || cell - address >= count || (!first && cell <= previous))
        throw std::logic_error("Quantum authority returned invalid cell addresses");
      previous = cell; first = false;
    }
    return result;
  }
  std::vector<std::pair<std::uint64_t, std::uint8_t>> quantum_values(
      std::uint64_t address, std::size_t count) const {
    std::vector<std::pair<std::uint64_t, std::uint8_t>> result;
    const auto bindings = quantum_addresses(address, count);
    result.reserve(bindings.size());
    for (auto cell : bindings) result.emplace_back(cell, state().quantum->read(cell));
    return result;
  }
  template <class Patches>
  static auto find_rule_word(Patches& patches, std::uint16_t word) noexcept -> decltype(patches.begin()) {
    return std::lower_bound(patches.begin(), patches.end(), word,
        [](const Patch& patch, std::uint16_t key) { return patch.word() < key; });
  }
  CoordinateRule rule_at(std::uint64_t index, const BasisPage* page) const noexcept {
    if (!page || !page->projection) return state().field.rule_at(index);
    auto rule = *page->projection;
    rule.value ^= Patch::kBasis;
    return rule;
  }
  template <bool Synchronized = true>
  std::uint8_t rule_byte(std::uint64_t index, const BasisPage* page, std::size_t inside) const {
    if (page && page->connector) {
      std::uint8_t byte;
      read_connector<Synchronized>(index, *page->connector, inside, &byte, 1);
      return byte;
    }
    if (page && page->from_media()) {
      std::uint8_t byte;
      read_media<Synchronized>(page->media_offset + inside, &byte, 1);
      return byte;
    }
    const auto word = static_cast<std::uint16_t>(inside / kPatternSize);
    if (page) {
      const auto it = find_rule_word(page->changes, word);
      if (it != page->changes.end() && it->word() == word)
        return static_cast<std::uint8_t>((rule_at(index, page).word(word) ^ it->coefficient()) >>
                                         ((inside % kPatternSize) * 8));
    }
    return rule_at(index, page).byte(inside);
  }
  bool matches_copy_edge(std::uint64_t index, const BasisPage* target, const Bytes& source,
                         std::size_t first, std::size_t end) const {
    if (target && target->packed)
      return std::memcmp(target->packed->data() + first, source.data() + first, end - first) == 0;
    for (auto i = first; i < end; ++i)
      if (basis_byte(source, i) != rule_byte(index, target, i)) return false;
    return true;
  }
  bool try_recover_media_copy(const BasisPage& source, const BasisPage& target,
                             std::size_t source_inside, std::uint64_t address, std::size_t count) {
    // A segmented guest copy can complete a page even when its current
    // fragment starts at a different offset in the source page. The fragment
    // already belongs to the ISO. Verify the bytes outside it before replacing
    // the destination with a reference to the complete ISO page window.
    if (!target.packed) return false;
    const auto inside = static_cast<std::size_t>(address % kPageSize);
    const auto end = inside + count;
    if (inside && end != kPageSize) return false;
    const auto first = address - inside;
    if (size() - first < kPageSize || quantum_intersects(first, kPageSize)) return false;

    const auto source_start = source.media_offset + source_inside;
    if (source_start < inside) return false;
    const auto offset = source_start - inside;
    if (offset > state().media->bytes || state().media->bytes - offset < kPageSize) return false;
    const auto edge = inside ? std::size_t{0} : end;
    const auto edge_bytes = inside ? inside : kPageSize - end;
    Bytes expected;
    try {
      read_media(offset + edge, expected.data(), edge_bytes);
    } catch (const std::exception&) {
      return false;
    }
    if (std::memcmp(expected.data(), target.packed->data() + edge, edge_bytes) != 0) return false;

    const auto released = target.released_payload();
    copy_media_page(first / kPageSize, offset);
    auto& stats = state().media_copy_stats;
    ++stats.pages_recovered;
    stats.payload_released += released > sizeof(offset) ? released - sizeof(offset) : 0;
    return true;
  }
  bool media_matches_edge(std::uint64_t offset, std::uint64_t target,
                          std::size_t first, std::size_t end) const {
    const auto count = end - first;
    if (!count) return true;
    // The caller only projects nearly complete pages. Any uncovered bytes
    // must already match the source before a reference can replace the page.
    std::array<std::uint8_t, 64> expected, actual;
    read_media(offset + first, expected.data(), count);
    read_block(target + first, actual.data(), count);
    return std::memcmp(expected.data(), actual.data(), count) == 0;
  }
#if MUNDO_X_EXPERIMENTAL_RAM_READ_SPANS
  // Keep the variable-span specialization out of the bulk reader's inline
  // body. Otherwise its extra branches can inhibit the compiler's inlining
  // of the pre-existing full-page reader, even when this path is not taken.
#if defined(_MSC_VER)
  __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
  __attribute__((noinline))
#endif
  static void copy_rule_spans(const CoordinateRule& rule,
                             std::vector<Patch>::const_iterator first_change,
                             std::vector<Patch>::const_iterator last_change,
                             std::size_t inside, std::uint8_t* destination,
                             std::size_t count) {
    // Emit the base only between changed words, and each changed word directly
    // from its final coefficient. The caller has split at page boundaries;
    // partial first/last words need no rounded access or allocation.
    const auto end = inside + count;
    auto cursor = inside;
    const auto base_span = [&](std::size_t first, std::size_t last) {
      // A gap ends at a correction's word boundary. Handle partial edges
      // once, then use fixed eight-byte stores for the interior, rather than
      // rechecking alignment and issuing a variable-size memcpy per word.
      if (const auto skip = first % kPatternSize) {
        const auto part = std::min(last - first, kPatternSize - skip);
        rule.read(first, destination + first - inside, part);
        first += part;
      }
      while (last - first >= kPatternSize) {
        const auto bits = rule.word(first / kPatternSize);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        std::memcpy(destination + first - inside, &bits, kPatternSize);
#else
        for (std::size_t byte = 0; byte < kPatternSize; ++byte)
          destination[first - inside + byte] = static_cast<std::uint8_t>(bits >> (byte * 8));
#endif
        first += kPatternSize;
      }
      if (first != last) rule.read(first, destination + first - inside, last - first);
    };
    for (auto it = first_change; it != last_change; ++it) {
      const auto begin = std::size_t(it->word()) * kPatternSize;
      if (begin >= end) break;
      if (cursor < begin) {
        base_span(cursor, begin);
        cursor = begin;
      }
      const auto next = std::min(begin + kPatternSize, end);
      CoordinateRule{rule.word(it->word()) ^ it->coefficient()}.read(
          cursor - begin, destination + cursor - inside, next - cursor);
      cursor = next;
      if (cursor == end) return;
    }
    if (cursor < end) base_span(cursor, end);
  }
#endif

  template <bool Synchronized = true>
  void copy_rule(std::uint64_t index, const BasisPage* page, std::size_t inside,
                 std::uint8_t* destination, std::size_t count) const {
    if (page && page->connector) {
      read_connector<Synchronized>(index, *page->connector, inside, destination, count);
      return;
    }
    if (page && page->from_media()) {
      read_media<Synchronized>(page->media_offset + inside, destination, count);
      return;
    }
    const auto rule = rule_at(index, page);
    if (!page || page->changes.empty()) {
      rule.read(inside, destination, count);
      return;
    }
    const auto word = static_cast<std::uint16_t>(inside / kPatternSize);
    const auto offset = inside % kPatternSize;
    const auto first_change = find_rule_word(page->changes, word);
    // Keep the measured fixed-size path for the common aligned 32-byte
    // operand. It reconstructs four words in one pass and transports them
    // together, keeping the rule authoritative with a 32-byte stack value.
    if (count == 32 && offset == 0) {
      std::array<std::uint8_t, 32> operand;
      auto change = first_change;
      for (std::size_t lane = 0; lane < 32 / kPatternSize; ++lane) {
        const auto current = static_cast<std::uint16_t>(word + lane);
        auto bits = rule.word(current);
        if (change != page->changes.end() && change->word() == current) {
          bits ^= change->coefficient();
          ++change;
        }
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        std::memcpy(operand.data() + lane * kPatternSize, &bits, kPatternSize);
#else
        CoordinateRule{bits}.read(0, operand.data() + lane * kPatternSize, kPatternSize);
#endif
      }
      ram_bus::transfer(destination, operand.data(), operand.size());
      return;
    }
    if (count <= kPatternSize - offset && first_change != page->changes.end() && first_change->word() == word) {
      CoordinateRule{rule.word(word) ^ first_change->coefficient()}.read(offset, destination, count);
      return;
    }
#if MUNDO_X_EXPERIMENTAL_RAM_READ_SPANS
    // Page-bounded generated reads visit each correction once and emit each
    // requested word once, rather than generating a page and then regenerating
    // its changed words. The caller already splits at page boundaries. This
    // byte bound is independent of the selectable transport width. Keep the
    // existing uniform-rule and fixed aligned 32-byte paths unchanged.
    if (rule.generated() && count <= kReadSpanMaxBytes) {
      copy_rule_spans(rule, first_change, page->changes.end(), inside, destination, count);
      return;
    }
#endif
    rule.read(inside, destination, count);
    for (auto it = first_change; it != page->changes.end(); ++it) {
      const auto& change = *it;
      const auto begin = std::size_t(change.word()) * kPatternSize;
      if (begin + kPatternSize <= inside) continue;
      if (begin >= inside + count) break;
      const auto first = std::max(begin, inside), end = std::min(begin + kPatternSize, inside + count);
      CoordinateRule{rule.word(change.word()) ^ change.coefficient()}.read(
          first - begin, destination + first - inside, end - first);
    }
  }

  template <bool Synchronized>
  void read_connector(std::uint64_t index, const EtherPageConnector& connector, std::size_t inside,
                      std::uint8_t* destination, std::size_t count) const {
    constexpr auto bytes = EtherPageConnector::kFragmentBytes;
    const auto decode = [&](std::size_t fragment, std::uint8_t* into) {
      if (!connector.read_fragment(fragment, into))
        throw std::runtime_error("G2Ram no pudo reconstruir un fragmento Éter.");
    };
    auto* scratch = state().media_scratch;
    const auto observe = state().observe_connector_reads;
    const auto direct = connector.materialized_reads();
    while (count) {
      const auto started = observe ? ReclaimClock::now() : ReclaimClock::time_point{};
      const auto fragment = inside / bytes;
      const auto offset = inside % bytes;
      const auto part = std::min(count, bytes - offset);
      const auto kind = connector.fragment_kind(fragment);
      auto activity = kind == EtherPageConnector::FragmentKind::Literal ? ConnectorRead::Literal : ConnectorRead::Decode;
      if ((direct || connector.linked()) && kind != EtherPageConnector::FragmentKind::Compressed) {
        if (!connector.read_addressable(fragment, offset, destination, part))
          throw std::runtime_error("G2Ram no pudo materializar el rango Éter solicitado.");
        switch (kind) {
          case EtherPageConnector::FragmentKind::Seed: activity = ConnectorRead::Seed; break;
          case EtherPageConnector::FragmentKind::Indexed: activity = ConnectorRead::Indexed; break;
          case EtherPageConnector::FragmentKind::Field: activity = ConnectorRead::Field; break;
          case EtherPageConnector::FragmentKind::Literal:
          case EtherPageConnector::FragmentKind::Compressed: break;
        }
      } else if (part == bytes) {
        decode(fragment, destination);
      } else if (scratch) {
        std::unique_lock<std::mutex> lock(scratch->mutex, std::defer_lock);
        if constexpr (Synchronized) lock.lock();
        const auto number = index * EtherPageConnector::kFragments + fragment;
        if (connector.linked() && scratch->linked) {
          const auto cached = scratch->linked->read(connector.compressed_fragment(fragment), number,
                                                    offset, destination, part);
          switch (cached) {
            case EtherConnectorWindow::Read::Failed:
              throw std::runtime_error("G2Ram no pudo reconstruir un fragmento Éter compartido.");
            case EtherConnectorWindow::Read::Hit: activity = ConnectorRead::Hit; break;
            case EtherConnectorWindow::Read::SharedHit: activity = ConnectorRead::SharedHit; break;
            case EtherConnectorWindow::Read::Decoded: break;
          }
        } else {
          auto& line = scratch->lines[number % scratch->lines.size()];
          if (line.offset == number) {
            activity = ConnectorRead::Hit;
          } else {
            line.offset = kNoMediaOffset;
            decode(fragment, line.bytes.data());
            line.offset = number;
          }
          std::memcpy(destination, line.bytes.data() + offset, part);
        }
      } else {
        std::array<std::uint8_t, bytes> fragment_bytes;
        decode(fragment, fragment_bytes.data());
        std::memcpy(destination, fragment_bytes.data() + offset, part);
      }
      if (observe) {
        state().connector_reads[static_cast<std::size_t>(activity)].fetch_add(1, std::memory_order_relaxed);
        if (direct) state().connector_materialized_bytes.fetch_add(part, std::memory_order_relaxed);
        state().connector_read_ns.fetch_add(elapsed(started), std::memory_order_relaxed);
      }
      inside += part;
      destination += part;
      count -= part;
    }
  }
  template <bool Synchronized = true>
  void read_media(std::uint64_t offset, std::uint8_t* destination, std::size_t count) const {
    auto& media = *state().media;
    const auto read = [&](std::uint64_t at, std::uint8_t* into, std::size_t bytes) {
      media.source_reads.fetch_add(1, std::memory_order_relaxed);
      if (!media.read(at, into, bytes)) {
        if (state().media_read_active) {
          media.invalidate();
          media.needs_validation = true;
        }
        throw std::runtime_error("No se pudo leer la página de la ISO montada.");
      }
    };
    if (!state().media_read_active) {
      read(offset, destination, count);
      return;
    }
    std::unique_lock<std::mutex> lock(media.mutex, std::defer_lock);
    if constexpr (Synchronized) lock.lock();
    if (media.needs_validation) {
      if (media.validate && !media.validate()) {
        media.invalidate();
        throw std::runtime_error("La identidad de la ISO montada ha cambiado.");
      }
      media.needs_validation = false;
    }
    while (count) {
      const auto number = offset / kPageSize;
      const auto first = number * kPageSize;
      const auto inside = static_cast<std::size_t>(offset - first);
      const auto chunk = std::min(count, kPageSize - inside);
      auto& line = media.lines[number % kMediaCachePages];
      if (line.offset == first) {
        media.hits.fetch_add(1, std::memory_order_relaxed);
      } else {
        media.misses.fetch_add(1, std::memory_order_relaxed);
        line.offset = kNoMediaOffset;
        const auto bytes = std::min<std::uint64_t>(kPageSize, media.bytes - first);
        read(first, line.bytes.data(), bytes);
        line.offset = first;
      }
      std::memcpy(destination, line.bytes.data() + inside, chunk);
      offset += chunk;
      destination += chunk;
      count -= chunk;
    }
  }
  static std::uint64_t replace_byte(std::uint64_t word, std::size_t offset, std::uint8_t value) noexcept {
    const auto shift = offset * 8;
    return (word & ~(std::uint64_t{0xff} << shift)) | (std::uint64_t{value} << shift);
  }
  static std::uint64_t load_rule_word(const std::uint8_t* bytes) noexcept {
    std::uint64_t value = 0;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    std::memcpy(&value, bytes, kPatternSize);
#else
    for (std::size_t i = 0; i < kPatternSize; ++i) value |= std::uint64_t{bytes[i]} << (i * 8);
#endif
    return value;
  }
  void add_accounting(const BasisPage& page) noexcept {
    state().payload += page.released_payload();
    if (page.from_media()) ++state().media_pages;
    if (page.connector) {
      ++state().connector_pages;
      if (page.connector->materialized_reads()) ++state().materialized_connector_pages;
      else if (page.connector->linked()) ++state().linked_connector_pages;
      state().connector_payload += page.connector->retained_bytes();
    }
    if (page.packed) ++state().dense_pages;
    else if (page.spilled) ++state().spilled_pages;
    else if (page.payload()) ++state().rule_pages;
  }
  void remove_accounting(const BasisPage& page) noexcept {
    state().payload -= page.released_payload();
    if (page.from_media()) --state().media_pages;
    if (page.connector) {
      --state().connector_pages;
      if (page.connector->materialized_reads()) --state().materialized_connector_pages;
      else if (page.connector->linked()) --state().linked_connector_pages;
      state().connector_payload -= page.connector->retained_bytes();
    }
    if (page.packed) --state().dense_pages;
    else if (page.spilled) --state().spilled_pages;
    else if (page.payload()) --state().rule_pages;
  }
  // The existing owner/bus synchronization serializes mutations and joins
  // readers before representation changes. These two atomic totals make the
  // metric reads independent of page count; they do not replace that contract.
  // Call after changing any representation fields used by payload(). Passing
  // std::move(page.changes) refreshes a retained vector without allocating.
  void set_changes(BasisPage& page, std::vector<Patch> new_changes) noexcept {
    page.changes.swap(new_changes);
    const bool has_changes = !page.changes.empty();
    const auto payload_bytes = has_changes ? page.payload() : 0;
    if (has_changes != page.has_changes) {
      if (has_changes) state().pattern_delta_pages.fetch_add(1, std::memory_order_relaxed);
      else state().pattern_delta_pages.fetch_sub(1, std::memory_order_relaxed);
    }
    if (payload_bytes > page.payload_bytes)
      state().pattern_delta_bytes.fetch_add(payload_bytes - page.payload_bytes, std::memory_order_relaxed);
    else if (payload_bytes < page.payload_bytes)
      state().pattern_delta_bytes.fetch_sub(page.payload_bytes - payload_bytes, std::memory_order_relaxed);
    page.has_changes = has_changes;
    page.payload_bytes = payload_bytes;
  }
  void prune_rule_words(BasisPage& page) noexcept {
    remove_accounting(page);
    auto changes = std::move(page.changes);
    changes.erase(std::remove_if(changes.begin(), changes.end(), [](const Patch& patch) {
      return !patch.coefficient();
    }), changes.end());
    if (changes.empty()) std::vector<Patch>{}.swap(changes);
    set_changes(page, std::move(changes));
    page.redundant_rule_words = false;
    add_accounting(page);
  }
  // Small ordinary stores modify the rule itself. Dense operands and
  // operations that explicitly reserve dense pages keep their existing path.
  bool try_write_rule(BasisPage* page, std::uint64_t address, const std::uint8_t* source,
                      std::size_t count, std::uint8_t* previous) {
    const auto max_changed_words = seeded_field() ? kG2MaxChangedWords : std::size_t{32};
    if (!compact_writes_enabled() || count > kCompactStoreBytes ||
        (page && (page->packed || page->spilled || page->from_media() || page->connector)) ||
        quantum_intersects(address, count)) return false;
    const auto index = address / kPageSize;
    if (page && page->redundant_rule_words && !pinned(*page)) prune_rule_words(*page);

    std::array<std::uint8_t, kCompactStoreBytes> old;
    struct WordEdit { std::uint16_t index; std::uint64_t coefficient; };
    std::array<WordEdit, kCompactStoreBytes / kPatternSize + 1> edits;
    const auto rule = rule_at(index, page);
    auto required = page ? page->changes.size() : 0;
    std::size_t edit_count = 0;
    for (std::size_t offset = 0; offset < count;) {
      const auto inside = address % kPageSize + offset;
      const auto word = static_cast<std::uint16_t>(inside / kPatternSize);
      const auto within_word = static_cast<std::size_t>(inside % kPatternSize);
      const auto bytes = std::min(count - offset, kPatternSize - within_word);
      const auto base = rule.word(word);
      auto bits = base;
      bool has_patch = false;
      if (page) {
        const auto patch = find_rule_word(page->changes, word);
        has_patch = patch != page->changes.end() && patch->word() == word;
        if (has_patch) bits ^= patch->coefficient();
      }
      if (previous)
        for (std::size_t i = 0; i < bytes; ++i)
          old[offset + i] = static_cast<std::uint8_t>(bits >> ((within_word + i) * 8));
      auto updated = bits;
      if (bytes == kPatternSize) updated = load_rule_word(source + offset);
      else
        for (std::size_t i = 0; i < bytes; ++i)
          updated = replace_byte(updated, within_word + i, source[offset + i]);
      if (updated != bits) {
        edits[edit_count++] = {word, updated ^ base};
        required += !has_patch;
      }
      offset += bytes;
    }
    if (!edit_count) {
      if (page && !page->payload() && !pinned(*page)) erase_page(index);
      if (previous) std::memcpy(previous, old.data(), count);
      return true;
    }
    if (required > max_changed_words) return false;

    const auto capacity = page ? page->changes.capacity() : 0;
    std::vector<Patch> grown;
    if (required > capacity) {
      grown.reserve(std::min(max_changed_words, std::max(required, 2 * capacity)));
      if (page) grown.assign(page->changes.begin(), page->changes.end());
    }
    const auto payload = (page ? page->rule_bytes() : kPatternSize) +
        std::max(capacity, grown.capacity()) * sizeof(Patch);
    ensure_space(payload - (page ? page->payload() : 0), index, index, !page);
    if (!page) page = &state().pages.try_emplace(index).first->second;
    remove_accounting(*page);
    auto changes = grown.capacity() ? std::move(grown) : std::move(page->changes);
    mark_write(index, *page);
    for (std::size_t i = 0; i < edit_count; ++i) {
      const auto edit = edits[i];
      const auto patch = find_rule_word(changes, edit.index);
      if (patch != changes.end() && patch->word() == edit.index)
        *patch = Patch(edit.index, edit.coefficient);
      else
        changes.emplace(patch, edit.index, edit.coefficient);
      page->redundant_rule_words |= !edit.coefficient;
    }
    set_changes(*page, std::move(changes));
    add_accounting(*page);
    if (page->redundant_rule_words && !pinned(*page)) {
      prune_rule_words(*page);
      if (!page->payload()) erase_page(index);
    }
    if (previous) std::memcpy(previous, old.data(), count);
    if (count > 16) {
      auto& stats = state().write_field_stats;
      stats.extended_compact_store_bytes += count;
      stats.compact_store_64b += count == kCompactStoreBytes;
    }
    return true;
  }
  void share_packed(const BasisPage& source, std::uint64_t index) {
    auto& target = state().pages.try_emplace(index).first->second;
    if (target.packed == source.packed) return;
    remove_accounting(target);
    target.packed = source.packed;
    target.connector.reset();
    target.projection.reset();
    target.media_offset = kNoMediaOffset;
    set_changes(target, {});
    target.redundant_rule_words = false;
    add_accounting(target);
  }
  void reserve_clean_slots(std::size_t count) {
    if (!count) return;
    auto& clean = state().clean_pages;
    const auto limit = std::min<std::size_t>(kNoCleanSlot, clean.max_size());
    if (count > limit - clean.size()) throw std::length_error("EtherStateRam clean page index is full");
    const auto required = clean.size() + count;
    if (required > clean.capacity()) {
      const auto growth = std::min(clean.capacity(), limit - clean.capacity());
      clean.reserve(std::max(required, clean.capacity() + growth));
    }
  }
  // Preparation and promotion reserve capacity before publishing page state.
  void mark_clean(PageMap::value_type& entry) noexcept {
    auto& clean = state().clean_pages;
    entry.second.clean_slot = static_cast<std::uint32_t>(clean.size());
    clean.push_back(&entry);
  }
  void forget_clean(BasisPage& page) noexcept {
    if (!page.clean()) return;
    auto& clean = state().clean_pages;
    auto* last = clean.back();
    clean[page.clean_slot] = last;
    last->second.clean_slot = page.clean_slot;
    clean.pop_back();
    page.clean_slot = kNoCleanSlot;
  }
  bool pinned(const BasisPage& page) const noexcept {
    return state().pin_depth && page.write_epoch == state().pin_epoch;
  }
  void mark_pin(BasisPage& page) noexcept { if (state().pin_depth) page.write_epoch = state().pin_epoch; }
  static std::size_t cache_hint_index(std::uint64_t page) noexcept {
    return (page ^ (page >> 8) ^ (page >> 16)) & (kCacheHintSlots - 1);
  }
  static void remember_cache_line(const Storage& s, const CacheLine& line) noexcept {
    s.cache_hints[cache_hint_index(line.page)] = static_cast<std::uint16_t>(&line - s.cache.data() + 1);
  }
  static CacheLine* find_cache_line(const Storage& s, std::uint64_t index) noexcept {
    const auto slot = s.cache_hints[cache_hint_index(index)];
    if (slot && slot <= s.cache.size()) {
      auto& line = s.cache[slot - 1];
      if (line.page == index) return &line;
    }
    for (auto& line : s.cache) if (line.page == index) {
      remember_cache_line(s, line);
      return &line;
    }
    return nullptr;
  }
  static bool copy_cached_line(const Storage& s, std::uint64_t index, std::size_t inside,
                               std::uint8_t* destination, std::size_t count) noexcept {
    auto* line = find_cache_line(s, index);
    if (!line) return false;
    ++s.cache_hits;
    line->age = ++s.cache_age;
    std::memcpy(destination, line->bytes->data() + inside, count);
    return true;
  }
  void invalidate_cache(std::uint64_t index) noexcept {
    if (auto* line = find_cache_line(state(), index)) {
      line->page = UINT64_MAX;
      state().cache_hints[cache_hint_index(index)] = 0;
    }
  }
  void mark_write(std::uint64_t index, BasisPage& page) noexcept {
    page.write_epoch = state().pin_epoch;
    if (page.clean()) {
      forget_clean(page);
      state().backing->discard(index);
    } else if (!page.spilled) return;
    // Decoded bytes originate from a spilled page. A promotion carrying
    // those bytes remains clean until its first mutation.
    invalidate_cache(index);
  }
  void erase_page(std::uint64_t index) noexcept {
    const auto it = state().pages.find(index);
    if (it == state().pages.end()) return;
    if (state().backing && (it->second.clean() || it->second.spilled)) state().backing->discard(index);
    forget_clean(it->second);
    invalidate_cache(index);
    remove_accounting(it->second);
    set_changes(it->second, {});
    auto& slot = state().page_lookup[page_lookup_slot(index)].entry;
    if (slot.load(std::memory_order_relaxed) == &*it)
      slot.store(nullptr, std::memory_order_relaxed);
    state().pages.erase(it);
  }
  void set_rule(std::uint64_t index, std::uint64_t pattern) noexcept {
    install_rule(index, CoordinateRule{pattern}, {});
  }
  void install_media(std::uint64_t index, BasisPage& page, std::uint64_t offset) noexcept {
    mark_write(index, page);
    remove_accounting(page);
    page.packed.reset();
    page.connector.reset();
    page.projection.reset();
    page.media_offset = offset;
    set_changes(page, {});
    page.redundant_rule_words = false;
    add_accounting(page);
  }
  void copy_media_page(std::uint64_t index, std::uint64_t offset) {
    const auto* old = find_page(index);
    if (old && old->media_offset == offset) return;
    const auto released = old ? old->released_payload() : 0;
    constexpr auto bytes = sizeof(offset);
    ensure_space(bytes > released ? bytes - released : 0, index, index, !old);
    auto& page = state().pages.try_emplace(index).first->second;
    install_media(index, page, offset);
  }
  void install_rule(std::uint64_t index, CoordinateRule rule, std::vector<Patch> changes) noexcept {
    const bool implicit = rule == state().field.rule_at(index);
    if (implicit && changes.empty()) { erase_page(index); return; }
    auto& page = *find_page(index);
    mark_write(index, page);
    if (page.spilled && state().backing) state().backing->discard(index);
    remove_accounting(page);
    page.packed.reset();
    page.connector.reset();
    rule.value ^= Patch::kBasis;
    page.projection = implicit ? std::nullopt : std::optional{rule};
    page.media_offset = kNoMediaOffset;
    page.spilled = false;
    page.redundant_rule_words = false;
    set_changes(page, std::move(changes));
    add_accounting(page);
  }
  void install_uniform_field_rule(std::uint64_t index, std::uint64_t pattern) {
    auto& s = state();
    s.field.set_repeating_page(index, pattern);
    ++s.range_rule_stats.uniform_pages_promoted;
    // Keep one bounded candidate from actual adjacent page stores. The
    // ordinary compaction window checks it after all readers have joined.
    if (s.range_first != s.range_end && index + 1 == s.range_first) s.range_first = index;
    else if (index == s.range_end) s.range_end = index + 1;
    else {
      s.range_first = index;
      s.range_end = index + 1;
    }
    if (s.range_end - s.range_first == kPeriodicRangeWindowPages) {
      s.pending_range = s.range_first;
      s.range_first = s.range_end = 0;
    }
  }
  bool try_promote_uniform_rule(std::uint64_t index, std::uint64_t pattern) noexcept {
    try {
      if (!(CoordinateRule{pattern} == state().field.rule_at(index))) install_uniform_field_rule(index, pattern);
      erase_page(index);
      return true;
    } catch (const std::bad_alloc&) {
      return false;
    }
  }
  template <class Function>
  static void for_each_chunk(std::uint64_t address, std::size_t count, Function&& fn) {
    while (count) {
      const auto inside = static_cast<std::size_t>(address % kPageSize);
      const auto chunk = std::min(count, kPageSize - inside);
      fn(address / kPageSize, inside, chunk);
      address += chunk; count -= chunk;
    }
  }
  void commit_bytes(std::uint64_t address, const std::uint8_t* source, std::size_t count,
                     const std::vector<std::uint64_t>& bindings) noexcept {
    for_each_chunk(address, count, [&](std::uint64_t index, std::size_t inside, std::size_t chunk) {
      auto& page = *find_page(index);
      mark_write(index, page);
      transfer_basis(inside, source, page.packed->data() + inside, chunk);
      source += chunk;
    });
    for (auto cell : bindings) store_basis_byte(*find_page(cell / kPageSize)->packed, cell % kPageSize, 0);
  }
  void commit_fill_edges(std::uint64_t address, std::uint8_t value, std::size_t count) noexcept {
    for_each_chunk(address, count, [&](std::uint64_t index, std::size_t inside, std::size_t chunk) {
      if (!inside && chunk == kPageSize) return;
      auto& page = *find_page(index);
      mark_write(index, page);
      fill_basis(*page.packed, inside, chunk, value);
      if (state().quantum) for (std::size_t i = inside; i < inside + chunk; ++i)
        if (is_quantum(index * kPageSize + i)) store_basis_byte(*page.packed, i, 0);
    });
  }

  template <bool Synchronized>
  void read_backing(std::uint64_t index, std::size_t inside,
                     std::uint8_t* destination, std::size_t count) const {
    auto& s = state();
    std::unique_lock<std::mutex> lock(s.read_mutex, std::defer_lock);
    const auto lock_start = s.backing_timing ? ReclaimClock::now() : ReclaimClock::time_point{};
    if constexpr (Synchronized) lock.lock();
    if (s.backing_timing) s.backing_lock_wait_ns += elapsed(lock_start);
    if (copy_cached_line(s, index, inside, destination, count)) return;
    Bytes scratch;
    CacheLine* selected = nullptr;
    if (!s.cache.empty()) selected = &*std::min_element(s.cache.begin(), s.cache.end(),
        [](const CacheLine& a, const CacheLine& b) {
          if ((a.page == UINT64_MAX) != (b.page == UINT64_MAX)) return a.page == UINT64_MAX;
          return a.age < b.age;
        });
    auto allocation = selected && !selected->bytes ? std::make_unique<Bytes>() : nullptr;
    // Read into a temporary: a failing backend must not corrupt a valid cache
    // line or publish a partial page under a different address.
    const auto start = s.backing_timing ? ReclaimClock::now() : ReclaimClock::time_point{};
    try { s.backing->read(index, scratch.data()); ++s.backing_reads; }
    catch (...) {
      ++s.backing_read_failures;
      if (s.backing_timing) record_backing_time(start);
      throw;
    }
    if (s.backing_timing) record_backing_time(start);
    if (selected) {
      if (allocation) selected->bytes = std::move(allocation);
      *selected->bytes = scratch; selected->page = index; selected->age = ++s.cache_age;
      remember_cache_line(s, *selected);
    }
    std::memcpy(destination, scratch.data() + inside, count);
  }
  void record_backing_time(ReclaimClock::time_point start) const noexcept {
    const auto duration = elapsed(start);
    ++state().backing_timed_attempts;
    state().backing_read_ns += duration;
    state().backing_read_max_ns = std::max(state().backing_read_max_ns, duration);
  }
  bool is_zero(std::uint64_t index, const BasisPage& page) const noexcept {
    if (!page.packed) return !page.from_media() && !page.connector &&
        rule_at(index, &page) == CoordinateRule{} && page.changes.empty();
    if (field_writes()) return *page.packed == *state().coefficient_mask;
    for (auto byte : *page.packed) if (byte) return false;
    return true;
  }
  bool compact_page(std::uint64_t index, std::size_t max_changes = 32) noexcept {
    auto* page = find_page(index);
    if (!page || pinned(*page)) return false;
    if (!page->packed) {
      if (!max_changes && seeded_field() && !has_pinned_writes() && page->projection &&
          !page->projection->generated() && page->changes.empty() && !page->connector &&
          !page->from_media() && !page->spilled &&
          try_promote_uniform_rule(index, rule_at(index, page).value)) return true;
      if (!page->redundant_rule_words) return false;
      const auto before = page->payload();
      prune_rule_words(*page);
      const auto after = page->payload();
      if (!after) erase_page(index);
      return after < before;
    }
    if (max_changes && !page->writable()) return false;
    // A complete logical zero page is exactly the resident coefficient mask.
    // Avoid decoding 4 KiB into a temporary just to recognize that rule.
    if (!max_changes && field_writes() && !has_pinned_writes() && is_zero(index, *page) &&
        try_promote_uniform_rule(index, 0)) return true;
    Bytes operand;
    const auto* bytes = page->packed->data();
    if (field_writes()) {
      transfer_basis(0, bytes, operand.data(), operand.size());
      bytes = operand.data();
    }
    const auto origin = state().field.rule_at(index);
    CoordinateRule background{load_rule_word(bytes)};
    if (!max_changes) {
      if (std::memcmp(bytes, bytes + kPatternSize, kPageSize - kPatternSize) != 0) {
        if (!origin.generated()) return false;
        for (std::size_t word = 0; word < kPageSize / kPatternSize; ++word)
          if (load_rule_word(bytes + word * kPatternSize) != origin.word(word)) return false;
        erase_page(index);
        return true;
      }
      if (seeded_field() && !has_pinned_writes() && try_promote_uniform_rule(index, background.value))
        return true;
      // Replacing a shared reference can add a rule without releasing the
      // vector. Keep that projection when its rule would exceed the budget.
      const auto limit = resident_payload_limit();
      if (!(background == origin) && !page->writable() &&
          (limit < kPatternSize || allocated_bytes() > limit - kPatternSize)) return false;
      install_rule(index, background, {});
      return true;
    }
    std::size_t changes = 0, nonzero = 0, from_origin = 0;
    for (std::size_t word = 0; word < kPageSize / kPatternSize; ++word) {
      const auto bits = load_rule_word(bytes + word * kPatternSize);
      changes += bits != background.value;
      nonzero += bits != 0;
      if (seeded_field()) from_origin += bits != origin.word(word);
    }
    if (nonzero < changes) { background = {}; changes = nonzero; }
    if (seeded_field() && from_origin <= changes) { background = origin; changes = from_origin; }
    if (!changes && background == origin) { erase_page(index); return true; }
    if (changes > max_changes || kPatternSize + changes * sizeof(Patch) >= kPageSize) return false;
    try {
      std::vector<Patch> patches;
      patches.reserve(changes);
      for (std::size_t word = 0; word < kPageSize / kPatternSize; ++word) {
        const auto bits = load_rule_word(bytes + word * kPatternSize);
        const auto coefficient = bits ^ background.word(word);
        if (coefficient) patches.emplace_back(static_cast<std::uint16_t>(word), coefficient);
      }
      if (kPatternSize + patches.capacity() * sizeof(Patch) >= kPageSize) return false;
      install_rule(index, background, std::move(patches));
      return true;
    } catch (...) { return false; }
  }
  void reclaim_clean_pages(std::uint64_t target, std::size_t limit,
                           ReclaimClock::time_point deadline) noexcept {
    auto& clean = state().clean_pages;
    for (; limit && !clean.empty() && allocated_bytes() > target && ReclaimClock::now() < deadline; --limit) {
      auto& entry = *clean.back();
      state().reclaim_cursor = entry.first + 1;
      mark_spilled(entry.first, entry.second);
    }
  }
  std::uint64_t reclaim_candidate(std::uint64_t excluded_first, std::uint64_t excluded_last,
                                   bool prefer_clean = false,
                                   ReclaimClock::time_point deadline = ReclaimClock::time_point::max(),
                                   std::uint64_t first_pending = UINT64_MAX) noexcept {
    auto eligible = [&](const auto& item) {
      return !item.second.spilled && (item.second.packed || item.second.redundant_rule_words || state().backing) &&
          !pinned(item.second) &&
          !(item.first >= excluded_first && item.first <= excluded_last);
    };
    if (prefer_clean) {
      for (const auto* entry : state().clean_pages)
        if (eligible(*entry)) return entry->first;
    }
    const auto count = state().pages.size();
    // Retain compact basis rules while a dense state can free a full page.
    // In particular, shrinking sparse writes must compact the remaining dense
    // pages before falling back to QSSD for the already compacted rules.
    for (unsigned pass = 0; pass < 2; ++pass) {
      auto it = state().pages.lower_bound(state().reclaim_cursor);
      for (std::size_t scanned = 0; scanned < count; ++scanned) {
        if (it == state().pages.end()) it = state().pages.begin();
        if (it == state().pages.end()) break;
        if ((scanned % 64) == 0 && deadline != ReclaimClock::time_point::max() &&
            ReclaimClock::now() >= deadline) {
          state().reclaim_cursor = it->first;
          return UINT64_MAX;
        }
        const auto current = it++;
        if (current->first == first_pending) return UINT64_MAX;
        if (eligible(*current) && (pass != 0 || current->second.packed)) {
          state().reclaim_cursor = current->first + 1; return current->first;
        }
      }
    }
    return UINT64_MAX;
  }
  std::size_t reclaim_budget_group(std::uint64_t target, std::size_t limit,
                                   ReclaimClock::time_point deadline, bool& yielded) {
    const bool grouped = state().backing && state().backing->supports_grouped_writes();
    std::array<PageBacking::PageWrite, PageBacking::kMaxWritePages> writes{};
    std::size_t count = 0, released = 0;
    while (count < writes.size() && released + count < limit &&
           allocated_bytes() - count * kPageSize > target && ReclaimClock::now() < deadline) {
      const auto candidate = reclaim_candidate(UINT64_MAX, 0, false, deadline,
                                                 count ? writes.front().page : UINT64_MAX);
      if (candidate == UINT64_MAX) break;
      auto& page = *find_page(candidate);
      if (page.clean()) mark_spilled(candidate, page);
      else if (!compact_page(candidate)) {
        if (!state().backing) break;
        if (grouped && page.packed) {
          writes[count++] = {candidate, page.packed->data()};
          continue;
        }
        if (!spill_page(candidate, deadline)) {
          state().reclaim_cursor = candidate;
          yielded = true;
          break;
        }
      }
      ++released;
    }
    if (!count) return released;
    if (ReclaimClock::now() >= deadline) {
      state().reclaim_cursor = writes.front().page;
      yielded = true;
      return released;
    }
    const auto start = ReclaimClock::now();
    std::size_t committed;
    try {
      committed = state().backing->write_pages(writes.data(), count, deadline);
    } catch (const std::exception&) {
      state().pressure.spill_ns += elapsed(start);
      // A group may exceed the remaining file capacity with a viable prefix.
      // Keep each successful prefix page before reporting a single-page error.
      for (committed = 0; committed < count && ReclaimClock::now() < deadline; ++committed) {
        state().reclaim_cursor = writes[committed].page;
        if (!spill_page(writes[committed].page, deadline)) break;
        state().reclaim_cursor = writes[committed].page + 1;
      }
      yielded = committed < count;
      if (yielded) state().reclaim_cursor = writes[committed].page;
      if (!committed) throw;
      return released + committed;
    }
    if (committed > count) throw std::logic_error("Backing returned an invalid committed prefix");
    state().pressure.spill_ns += elapsed(start);
    state().backing_writes += committed;
    for (std::size_t i = 0; i < committed; ++i)
      mark_spilled(writes[i].page, *find_page(writes[i].page));
    if (committed < count) {
      state().reclaim_cursor = writes[committed].page;
      yielded = true;
    }
    return released + committed;
  }
  bool spill_page(std::uint64_t index, ReclaimClock::time_point deadline) {
    auto& page = *find_page(index);
    if (!state().backing || page.spilled || pinned(page)) return false;
    const bool clean = page.clean();
    if (!clean) {
      Bytes expanded;
      const auto* bytes = page.packed ? page.packed->data() : expanded.data();
      if (!page.packed) copy_rule(index, &page, 0, expanded.data(), expanded.size());
      const auto start = ReclaimClock::now();
      if (state().backing->supports_grouped_writes()) {
        const PageBacking::PageWrite write{index, bytes};
        const auto committed = state().backing->write_pages(&write, 1, deadline);
        if (!committed) return false;
        if (committed != 1) throw std::logic_error("Backing returned an invalid committed prefix");
      } else state().backing->write(index, bytes);
      state().pressure.spill_ns += elapsed(start);
      ++state().backing_writes;
    }
    mark_spilled(index, page);
    return true;
  }
  void mark_spilled(std::uint64_t index, BasisPage& page) noexcept {
    const bool clean = page.clean();
    const auto released = page.released_payload();
    remove_accounting(page);
    page.packed.reset(); page.projection.reset();
    page.connector.reset();
    page.spilled = true;
    page.redundant_rule_words = false;
    set_changes(page, {});
    forget_clean(page);
    add_accounting(page);
    invalidate_cache(index);
    ++state().pressure.spilled_pages;
    state().pressure.reclaimed_bytes += released;
    if (clean) { ++state().clean_reclaims; ++state().pressure.clean_reclaims; }
  }
  std::uint64_t resident_payload_limit() const noexcept {
    const auto cache = state().cache_policy == BackingCachePolicy::Adaptive ?
        state().cache.size() * kPageSize : 0;
    return state().payload_cap >= cache ? state().payload_cap - cache : 0;
  }
  void ensure_space(std::uint64_t additional, std::uint64_t excluded_first,
                      std::uint64_t excluded_last, std::size_t requested) {
    const auto available = resident_payload_limit();
    if (additional <= available && allocated_bytes() <= available - additional) return;
    const auto start = ReclaimClock::now();
    ++state().pressure.forced_reclaims;
    state().pressure.requested_pages += requested;
    try {
      if (additional > available)
        throw BudgetExceeded("EtherStateRam payload budget exceeded: write set exceeds the resident limit");
      std::size_t declined = 0;
      while (allocated_bytes() > available - additional) {
        const auto selection = ReclaimClock::now();
        const auto index = reclaim_candidate(excluded_first, excluded_last, true);
        if (index == UINT64_MAX)
          throw BudgetExceeded("EtherStateRam payload budget exceeded: no reclaimable unpinned states");
        ++state().pressure.compact_attempts;
        const auto compact_start = ReclaimClock::now();
        const auto before = allocated_bytes();
        // At a hard unbacked limit, only release exact repeating/zero pages
        // during the guest write. Maintenance can compact sparse deltas
        // separately, without changing admission at an instruction boundary.
        const bool compacted = state().backing ? compact_page(index) : compact_page(index, 0);
        state().pressure.compact_ns += elapsed(compact_start);
        state().pressure.selection_ns += elapsed(selection);
        if (compacted) {
          declined = 0;
          ++state().pressure.compacted_pages;
          state().pressure.reclaimed_bytes += before - allocated_bytes();
        } else if (!state().backing) {
          if (++declined >= state().pages.size())
            throw BudgetExceeded("EtherStateRam payload budget exceeded: additional backing capacity is required");
        } else if (!spill_page(index, ReclaimClock::time_point::max()))
          throw BudgetExceeded("EtherStateRam payload budget exceeded: backing declined the page write");
      }
    } catch (...) {
      ++state().pressure.forced_failures;
      const auto duration = elapsed(start);
      state().pressure.forced_reclaim_ns += duration;
      state().pressure.forced_reclaim_max_ns = std::max(state().pressure.forced_reclaim_max_ns, duration);
      throw;
    }
    const auto duration = elapsed(start);
    state().pressure.forced_reclaim_ns += duration;
    state().pressure.forced_reclaim_max_ns = std::max(state().pressure.forced_reclaim_max_ns, duration);
  }
};

}  // namespace cosmic_pc
