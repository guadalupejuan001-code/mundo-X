#pragma once

#include <array>
#include <cstdint>

namespace cosmic_pc::ether_arm64 {

// Pending arithmetic flags belong to a bounded native execution scope. Each
// producer owns only the bits it changes: logical operations retain AF and
// INC/DEC retain CF, including when their preceding producer is still lazy.
// No pointer into generated code, registers, or a temporary frame is retained.
class LazyFlags {
 public:
  static constexpr std::uint32_t CF = 0x001, PF = 0x004, AF = 0x010;
  static constexpr std::uint32_t ZF = 0x040, SF = 0x080, OF = 0x800;
  static constexpr std::uint32_t kArithmetic = CF | PF | AF | ZF | SF | OF;
  enum class Operation : unsigned char { Add, Subtract, And, Or, Xor };

  struct Producer {
    std::uint64_t left = 0, right = 0, result = 0;
    std::uint32_t flags = 0;
    unsigned char width = 0;
    Operation operation = Operation::Add;
  };

  static constexpr std::uint64_t value_mask(unsigned width) noexcept {
    return width == 8 ? UINT64_MAX : (std::uint64_t{1} << (width * 8)) - 1;
  }
  static unsigned bit_count(std::uint32_t bits) noexcept {
    unsigned count = 0;
    for (; bits; bits &= bits - 1) ++count;
    return count;
  }
  static constexpr std::uint32_t written_flags(Operation operation) noexcept {
    return operation == Operation::Add || operation == Operation::Subtract
        ? kArithmetic : kArithmetic & ~AF;
  }

  std::uint32_t pending() const noexcept { return pending_; }
  void clear() noexcept { pending_ = 0; used_ = 0; }

  // The caller supplies a decoded arithmetic operation and width 1/2/4/8.
  // Return the number of superseded bits whose values never had to be computed.
  unsigned record(Operation operation, std::uint64_t left, std::uint64_t right,
                  unsigned width, std::uint32_t writes = kArithmetic) noexcept {
    writes &= written_flags(operation);
    if (!writes) return 0;
    const auto overwritten = bit_count(pending_ & writes);
    const auto mask = value_mask(width);
    left &= mask;
    right &= mask;
    const auto result = operation == Operation::Add ? left + right
        : operation == Operation::Subtract ? left - right
        : operation == Operation::And ? left & right
        : operation == Operation::Or ? left | right : left ^ right;
    if (!(pending_ & ~writes)) {
      // The common full overwrite discards the old descriptor without touching
      // any flags. Keep stale array cells outside used_ rather than clearing them.
      used_ = 0;
    } else {
      unsigned kept = 0;
      for (unsigned i = 0; i < used_; ++i) {
        producers_[i].flags &= ~writes;
        if (producers_[i].flags) producers_[kept++] = producers_[i];
      }
      used_ = kept;
    }
    // At least one of the six disjoint bits belongs to this new producer, so
    // after dropping overwritten bits fewer than six producers can remain.
    producers_[used_++] = {left, right, result & mask, writes,
                           static_cast<unsigned char>(width), operation};
    pending_ |= writes;
    return overwritten;
  }

  unsigned discard(std::uint32_t bits) noexcept {
    bits &= pending_;
    if (!bits) return 0;
    pending_ &= ~bits;
    if (!pending_) used_ = 0;
    else for (unsigned i = 0; i < used_; ++i) producers_[i].flags &= ~bits;
    return bit_count(bits);
  }

  // Resolve only requested bits. Unrelated architectural flags (IF/TF/DF,
  // IOPL, reserved bits, etc.) are never modified by this arithmetic state.
  unsigned materialize(std::uint32_t& architectural,
                       std::uint32_t requested = kArithmetic) noexcept {
    requested &= pending_;
    if (!requested) return 0;
    const auto count = bit_count(requested);
    for (unsigned i = 0; i < used_; ++i) {
      auto& producer = producers_[i];
      const auto bits = producer.flags & requested;
      if (!bits) continue;
      architectural = (architectural & ~bits) | evaluate(producer, bits);
      producer.flags &= ~bits;
    }
    pending_ &= ~requested;
    if (!pending_) used_ = 0;
    return count;
  }

 private:
  static std::uint32_t evaluate(const Producer& producer, std::uint32_t bits) noexcept {
    std::uint32_t result = 0;
    const auto value = producer.result;
    const auto sign = std::uint64_t{1} << (producer.width * 8 - 1);
    const bool add = producer.operation == Operation::Add;
    const bool subtract = producer.operation == Operation::Subtract;
    if ((bits & CF) && (add ? value < producer.left
                            : subtract && producer.left < producer.right)) result |= CF;
    if ((bits & AF) && ((producer.left ^ producer.right ^ value) & 0x10)) result |= AF;
    if ((bits & ZF) && !value) result |= ZF;
    if ((bits & SF) && (value & sign)) result |= SF;
    if (bits & PF) {
      auto parity = static_cast<unsigned>(value & 0xff);
      parity ^= parity >> 4;
      parity ^= parity >> 2;
      parity ^= parity >> 1;
      if (!(parity & 1)) result |= PF;
    }
    if (bits & OF) {
      const auto different = producer.left ^ producer.right;
      if ((add ? ~different : subtract ? different : std::uint64_t{0}) &
          (producer.left ^ value) & sign) result |= OF;
    }
    return result;
  }

  std::array<Producer, 6> producers_{};
  std::uint32_t pending_ = 0;
  unsigned used_ = 0;
};

}  // namespace cosmic_pc::ether_arm64
