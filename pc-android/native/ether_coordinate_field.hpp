#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <utility>

namespace mundo_x {

// EterVirtual's direct SplitMix64 projection. A coordinate is a word index
// in the original field, independent of the physical address mapping it.
struct EtherCoordinateRule {
  static constexpr auto kRepeating = std::numeric_limits<std::uint64_t>::max();
  std::uint64_t value = 0;
  std::uint64_t coordinate = kRepeating;

  bool generated() const noexcept { return coordinate != kRepeating; }
  bool operator==(const EtherCoordinateRule& other) const noexcept {
    return value == other.value && coordinate == other.coordinate;
  }
  std::uint64_t word(std::size_t index) const noexcept {
    if (!generated()) return value;
    auto bits = value + (coordinate + index + 1) * 0x9e3779b97f4a7c15ull;
    bits = (bits ^ (bits >> 30)) * 0xbf58476d1ce4e5b9ull;
    bits = (bits ^ (bits >> 27)) * 0x94d049bb133111ebull;
    return bits ^ (bits >> 31);
  }
  std::uint8_t byte(std::size_t offset) const noexcept {
    return static_cast<std::uint8_t>(word(offset / 8) >> ((offset % 8) * 8));
  }
  void read(std::size_t offset, std::uint8_t* output, std::size_t count) const noexcept {
    const auto low = static_cast<std::uint8_t>(value);
    if (!generated() && value == 0x0101010101010101ull * low) {
      std::memset(output, low, count);
      return;
    }
    while (count) {
      const auto skip = offset % 8;
      const auto chunk = std::min(count, 8 - skip);
      auto bits = word(offset / 8) >> (skip * 8);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
      std::memcpy(output, &bits, chunk);
#else
      for (std::size_t i = 0; i < chunk; ++i) output[i] = static_cast<std::uint8_t>(bits >> (i * 8));
#endif
      offset += chunk;
      output += chunk;
      count -= chunk;
    }
  }
};

// Explicit fills replace the initial coordinate rule over an aligned range.
// The owner joins readers before changing this map or the memory above it.
template <std::size_t PageBytes>
class EtherCoordinateField {
  using Boundaries = std::map<std::uint64_t, std::optional<std::uint64_t>>;
  static constexpr std::uint64_t kFillBasis = 0xdacbe722956f41e7ULL;
  static constexpr std::size_t kMaxPeriod = 8;
  struct Repetition {
    std::array<std::optional<std::uint64_t>, kMaxPeriod> values{};
    std::uint64_t end = 0;
    std::size_t period = 0;
  };
  using Repetitions = std::map<std::uint64_t, Repetition>;
  static constexpr auto kBoundaryBytes = sizeof(typename Boundaries::value_type) + 4 * sizeof(void*);
  static constexpr auto kRepetitionBytes = sizeof(typename Repetitions::value_type) + 4 * sizeof(void*);

 public:
  struct Fill {
    std::uint64_t first;
    std::uint64_t end;
    Boundaries nodes;
  };

  void configure(std::uint64_t seed, std::uint64_t zero_prefix_pages) noexcept {
    seed_ = seed;
    zero_prefix_pages_ = zero_prefix_pages;
    reset(true);
  }
  void reset(bool start_from_seed) noexcept {
    overrides_.clear();
    repetitions_.clear();
    active_ = seed_.has_value() && start_from_seed;
  }
  bool active() const noexcept { return active_; }
  std::uint64_t seed() const noexcept { return seed_.value_or(0); }
  std::uint64_t zero_prefix_bytes() const noexcept { return zero_prefix_pages_ * PageBytes; }
  std::size_t range_bytes() const noexcept {
    return overrides_.size() * kBoundaryBytes + repetitions_.size() * kRepetitionBytes;
  }
  EtherCoordinateRule rule_at(std::uint64_t page) const noexcept {
    if (!active_) return {};
    if (const auto pattern = override_at(page)) return {*pattern ^ kFillBasis};
    return background_rule_at(page);
  }
  Fill prepare_fill(std::uint64_t first, std::uint64_t end, std::uint64_t pattern) const {
    return prepare_override(first, end, pattern ^ kFillBasis);
  }
  void commit_fill(Fill fill) noexcept {
    overrides_.erase(overrides_.lower_bound(fill.first), overrides_.upper_bound(fill.end));
    overrides_.merge(fill.nodes);
    const auto start = overrides_.find(fill.first);
    const auto end = std::next(start);
    if (start->second == end->second) overrides_.erase(end);
    const auto before = start == overrides_.begin() ? std::nullopt : std::prev(start)->second;
    if (before == start->second) overrides_.erase(start);
  }

  void set_repeating_page(std::uint64_t page, std::uint64_t pattern) {
    if (background_rule_at(page) == EtherCoordinateRule{pattern}) {
      commit_fill(prepare_override(page, page + 1, std::nullopt));
      return;
    }
    const auto encoded = pattern ^ kFillBasis;
    const auto boundary = overrides_.lower_bound(page);
    if (boundary != overrides_.end() && boundary->first == page &&
        boundary != overrides_.begin() && std::prev(boundary)->second == encoded) {
      // Sequential stores extend an existing range by moving its end node.
      // If the next page already has a boundary, it supplies the new end.
      const auto next = std::next(boundary);
      if (next != overrides_.end() && next->first == page + 1) {
        overrides_.erase(boundary);
        if (next->second == encoded) overrides_.erase(next);
      } else {
        auto end = overrides_.extract(boundary);
        end.key() = page + 1;
        overrides_.insert(std::move(end));
      }
      return;
    }
    commit_fill(prepare_fill(page, page + 1, pattern));
  }

  // Replace explicit rules over this span with one exact periodic rule.
  // Existing compacted spans are left intact. Later fills override this rule.
  std::size_t compact_periodic(std::uint64_t first, std::uint64_t end) {
    if (!active_ || end <= first || end - first < 16) return 0;
    const auto following = repetitions_.lower_bound(first);
    if ((following != repetitions_.end() && following->first < end) ||
        (following != repetitions_.begin() && std::prev(following)->second.end > first)) return 0;
    const auto begin = overrides_.lower_bound(first);
    const auto finish = overrides_.lower_bound(end);
    const auto boundaries = static_cast<std::size_t>(std::distance(begin, finish));
    if (boundaries * kBoundaryBytes <= kRepetitionBytes + 2 * kBoundaryBytes) return 0;

    Repetition repetition;
    repetition.end = end;
    for (std::size_t i = 0; i < kMaxPeriod; ++i) repetition.values[i] = override_at(first + i);
    for (std::size_t period = 2; period <= kMaxPeriod; ++period) {
      if (end - first < 4 * period || !matches_repetition(first, repetition, period)) continue;
      repetition.period = period;
      auto cleared = prepare_override(first, end, std::nullopt);
      const auto before = range_bytes();
      repetitions_.emplace_hint(following, first, repetition);
      commit_fill(std::move(cleared));
      return before - range_bytes();
    }
    return 0;
  }

 private:
  Fill prepare_override(std::uint64_t first, std::uint64_t end,
                        std::optional<std::uint64_t> encoded) const {
    Fill fill{first, end, {}};
    fill.nodes.emplace(first, encoded);
    fill.nodes.emplace(end, override_at(end));
    return fill;
  }

  EtherCoordinateRule background_rule_at(std::uint64_t page) const noexcept {
    if (!repetitions_.empty()) {
      const auto next = repetitions_.upper_bound(page);
      if (next != repetitions_.begin()) {
        const auto& [first, repeat] = *std::prev(next);
        if (page < repeat.end) {
          if (const auto value = repeat.values[(page - first) % repeat.period])
            return {*value ^ kFillBasis};
        }
      }
    }
    return page < zero_prefix_pages_ ? EtherCoordinateRule{} :
        EtherCoordinateRule{*seed_, page * (PageBytes / 8)};
  }

  bool matches_repetition(std::uint64_t first, const Repetition& repeat, std::size_t period) const noexcept {
    auto boundary = overrides_.upper_bound(first);
    auto current = repeat.values[0];
    for (auto page = first + 1; page < repeat.end; ++page) {
      if (boundary != overrides_.end() && boundary->first == page) current = (boundary++)->second;
      if (current != repeat.values[(page - first) % period]) return false;
    }
    return true;
  }

  std::optional<std::uint64_t> override_at(std::uint64_t page) const noexcept {
    const auto next = overrides_.upper_bound(page);
    return next == overrides_.begin() ? std::nullopt : std::prev(next)->second;
  }

  Boundaries overrides_;
  Repetitions repetitions_;
  std::optional<std::uint64_t> seed_;
  std::uint64_t zero_prefix_pages_ = 0;
  bool active_ = false;
};

}  // namespace mundo_x
