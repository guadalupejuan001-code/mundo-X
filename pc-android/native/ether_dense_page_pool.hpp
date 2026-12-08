#pragma once

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <type_traits>
#include <utility>

#if defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace cosmic_pc {

// Dense guest pages have individual ownership for copy-on-write, but their
// payloads share a host mapping. Allocate only the small ownership record on
// the C++ heap, where Android's allocator can pack it into its primary region.
template <class Page>
class EtherDensePagePool {
 public:
  EtherDensePagePool() = default;
  EtherDensePagePool(const EtherDensePagePool&) = delete;
  EtherDensePagePool& operator=(const EtherDensePagePool&) = delete;

  std::shared_ptr<Page> allocate() {
    auto owner = state_;
    const auto [slab, index] = owner->acquire();
    auto* page = ::new (slab->address(index)) Page{};
    // shared_ptr invokes the deleter even if its control block cannot be
    // allocated. The slot is returned on both failure and normal release.
    return std::shared_ptr<Page>(page, [owner = std::move(owner), slab, index](Page* value) noexcept {
      std::destroy_at(value);
      owner->release(slab, index);
    });
  }

 private:
  using Slot = std::uint8_t;
  static constexpr std::size_t kSlots = 256;
  static constexpr std::size_t kSlabBytes = kSlots * sizeof(Page);
  static_assert(std::is_nothrow_default_constructible_v<Page>);
  static_assert(std::is_trivially_destructible_v<Page>);
  static_assert(alignof(Page) <= alignof(std::max_align_t));

  struct Slab {
    Slab() : memory(map()) {
      for (std::size_t i = 0; i < kSlots; ++i) free_slots[i] = static_cast<Slot>(kSlots - i - 1);
    }

    ~Slab() {
#if defined(__unix__) || defined(__APPLE__)
      ::munmap(memory, kSlabBytes);
#else
      ::operator delete(memory);
#endif
    }

    void* address(std::size_t index) noexcept { return memory + index * sizeof(Page); }

    void discard_free_host_page(std::size_t index) noexcept {
#if (defined(__unix__) || defined(__APPLE__)) && defined(MADV_DONTNEED)
      static const auto host_page_bytes = ::sysconf(_SC_PAGESIZE);
      if (host_page_bytes <= 0) return;
      const auto host_bytes = static_cast<std::size_t>(host_page_bytes);
      if (host_bytes % sizeof(Page) || kSlabBytes % host_bytes) return;
      const auto slots_per_host_page = host_bytes / sizeof(Page);
      const auto first = index / slots_per_host_page * slots_per_host_page;
      for (auto slot = first; slot < first + slots_per_host_page; ++slot)
        if (used.test(slot)) return;
      // Android can have 16 KiB host pages even with 4 KiB guest pages.
      // Discard only when none of the guest slots on the host page are live.
      ::madvise(address(first), host_bytes, MADV_DONTNEED);
#else
      (void)index;
#endif
    }

    Slab* previous = nullptr;
    Slab* next = nullptr;
    std::size_t free_count = kSlots;
    std::array<Slot, kSlots> free_slots{};
    std::bitset<kSlots> used;
    std::byte* const memory;

   private:
    static std::byte* map() {
#if defined(__unix__) || defined(__APPLE__)
      auto* address = ::mmap(nullptr, kSlabBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      if (address == MAP_FAILED) throw std::bad_alloc();
      return static_cast<std::byte*>(address);
#else
      return static_cast<std::byte*>(::operator new(kSlabBytes));
#endif
    }
  };

  struct State {
    std::pair<Slab*, Slot> acquire() {
      const std::lock_guard<std::mutex> lock(mutex);
      if (!available) add_available(new Slab);
      auto* slab = available;
      const auto index = slab->free_slots[--slab->free_count];
      slab->used.set(index);
      if (!slab->free_count) remove_available(slab);
      return {slab, index};
    }

    void release(Slab* slab, Slot index) noexcept {
      const std::lock_guard<std::mutex> lock(mutex);
      if (!slab->free_count) add_available(slab);
      slab->used.reset(index);
      slab->free_slots[slab->free_count++] = index;
      if (slab->free_count == kSlots) {
        remove_available(slab);
        delete slab;
      } else {
        slab->discard_free_host_page(index);
      }
    }

   private:
    // Only partially used slabs are linked between calls. A full slab has
    // outstanding page owners, and the last owner releases an empty slab.
    void add_available(Slab* slab) noexcept {
      slab->next = available;
      if (available) available->previous = slab;
      available = slab;
    }

    void remove_available(Slab* slab) noexcept {
      if (slab->previous) slab->previous->next = slab->next;
      else available = slab->next;
      if (slab->next) slab->next->previous = slab->previous;
      slab->previous = slab->next = nullptr;
    }

    std::mutex mutex;
    Slab* available = nullptr;
  };

  std::shared_ptr<State> state_ = std::make_shared<State>();
};

}  // namespace cosmic_pc
