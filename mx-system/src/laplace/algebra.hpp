#pragma once
// Laplace: the mathematics that resolve a law applied many times.
//
// Two domains with exact closed composition, each with its fast power:
//   Affine   x -> M x + b over the integers modulo 2^64 (and so modulo any
//            smaller power of two): counters, sums, sums of sums, scalings.
//   BitMap   x -> L x ^ c over GF(2): XOR, shifts, rotations, masks. This is
//            the domain of the original Laplace demon.
// And the solvers of exit conditions over a value that moves by a fixed step.
#include <array>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace mundo_x::laplace {

// An affine map on up to 16 variables, as one homogeneous matrix.
struct Affine {
  static constexpr unsigned kMax = 16, kSide = kMax + 1;
  unsigned n = 0;
  std::array<std::uint64_t, kSide * kSide> m{};

  static Affine identity(unsigned variables) noexcept {
    Affine out;
    out.n = variables;
    for (unsigned i = 0; i <= variables; ++i) out.at(i, i) = 1;
    return out;
  }
  std::uint64_t& at(unsigned row, unsigned column) noexcept { return m[row * kSide + column]; }
  std::uint64_t at(unsigned row, unsigned column) const noexcept { return m[row * kSide + column]; }

  // This map applied after `first`.
  Affine after(const Affine& first) const noexcept {
    Affine out;
    out.n = n;
    for (unsigned r = 0; r < n; ++r) {
      for (unsigned k = 0; k < n; ++k) {
        const auto factor = at(r, k);
        if (!factor) continue;
        for (unsigned c = 0; c <= n; ++c) out.at(r, c) += factor * first.at(k, c);
      }
      out.at(r, n) += at(r, n);
    }
    out.at(n, n) = 1;
    return out;
  }
  // The map applied `times` times: squarings, one per bit of the count.
  Affine power(std::uint64_t times) const noexcept {
    auto result = identity(n);
    auto square = *this;
    while (times) {
      if (times & 1) result = square.after(result);
      times >>= 1;
      if (times) square = square.after(square);
    }
    return result;
  }
  void apply(const std::uint64_t* x, std::uint64_t* out) const noexcept {
    for (unsigned r = 0; r < n; ++r) {
      auto sum = at(r, n);
      for (unsigned c = 0; c < n; ++c) sum += at(r, c) * x[c];
      out[r] = sum;
    }
  }
};

// An affine map over GF(2) on `bits` bits: the image of each basis bit, and a constant.
class BitMap {
 public:
  static constexpr unsigned kMaxBits = 1024;
  BitMap() = default;
  explicit BitMap(unsigned bits) : bits_(bits), words_((bits + 63) / 64), data_((std::size_t(bits) + 1) * words_) {}
  static BitMap identity(unsigned bits) {
    BitMap out(bits);
    for (unsigned i = 0; i < bits; ++i) out.image(i)[i / 64] = std::uint64_t{1} << (i % 64);
    return out;
  }
  unsigned bits() const noexcept { return bits_; }
  unsigned words() const noexcept { return words_; }
  std::uint64_t* image(unsigned bit) noexcept { return data_.data() + std::size_t(bit) * words_; }
  const std::uint64_t* image(unsigned bit) const noexcept { return data_.data() + std::size_t(bit) * words_; }
  std::uint64_t* constant() noexcept { return image(bits_); }
  const std::uint64_t* constant() const noexcept { return image(bits_); }

  void apply(const std::uint64_t* x, std::uint64_t* out, bool with_constant = true) const noexcept {
    for (unsigned w = 0; w < words_; ++w) out[w] = with_constant ? constant()[w] : 0;
    for (unsigned w = 0; w < words_; ++w) {
      for (auto word = x[w]; word; word &= word - 1) {
        const auto* column = image(w * 64 + unsigned(__builtin_ctzll(word)));
        for (unsigned k = 0; k < words_; ++k) out[k] ^= column[k];
      }
    }
  }
  BitMap after(const BitMap& first) const {
    BitMap out(bits_);
    for (unsigned i = 0; i < bits_; ++i) apply(first.image(i), out.image(i), false);
    apply(first.constant(), out.constant(), true);
    return out;
  }
  BitMap power(std::uint64_t times) const {
    auto result = identity(bits_);
    auto square = *this;
    while (times) {
      if (times & 1) result = square.after(result);
      times >>= 1;
      if (times) square = square.after(square);
    }
    return result;
  }
  bool operator==(const BitMap& other) const noexcept { return bits_ == other.bits_ && data_ == other.data_; }

  // The linear part as controlled-NOT gates and swaps, when it is reversible:
  // applying them in order to the bits of x leaves L x. Returns nothing for a
  // map that loses information, which no reversible circuit can perform.
  struct Gate {
    bool swap;
    std::uint16_t first, second;  // CNOT: control, target
  };
  std::optional<std::vector<Gate>> reversible_circuit() const {
    // rows[r] holds, as a bit set over inputs, which inputs feed output bit r.
    std::vector<std::uint64_t> rows(std::size_t(bits_) * words_);
    for (unsigned c = 0; c < bits_; ++c)
      for (unsigned r = 0; r < bits_; ++r)
        if (image(c)[r / 64] >> (r % 64) & 1) rows[std::size_t(r) * words_ + c / 64] |= std::uint64_t{1} << (c % 64);
    const auto row = [&](unsigned r) { return rows.data() + std::size_t(r) * words_; };
    // Reduce the matrix to the identity by row operations; each one is a gate
    // on the outputs. The circuit is those gates undone in reverse order.
    std::vector<Gate> reduction;
    for (unsigned c = 0; c < bits_; ++c) {
      unsigned pivot = c;
      while (pivot < bits_ && !(row(pivot)[c / 64] >> (c % 64) & 1)) ++pivot;
      if (pivot == bits_) return std::nullopt;
      if (pivot != c) {
        for (unsigned k = 0; k < words_; ++k) std::swap(row(pivot)[k], row(c)[k]);
        reduction.push_back({true, std::uint16_t(pivot), std::uint16_t(c)});
      }
      for (unsigned r = 0; r < bits_; ++r) {
        if (r == c || !(row(r)[c / 64] >> (c % 64) & 1)) continue;
        for (unsigned k = 0; k < words_; ++k) row(r)[k] ^= row(c)[k];
        reduction.push_back({false, std::uint16_t(c), std::uint16_t(r)});
      }
    }
    return std::vector<Gate>(reduction.rbegin(), reduction.rend());
  }

 private:
  unsigned bits_ = 0, words_ = 0;
  std::vector<std::uint64_t> data_;
};

// The inverse of an odd number modulo 2^64.
inline std::uint64_t inverse_odd(std::uint64_t value) noexcept {
  auto x = value;
  for (unsigned i = 0; i < 5; ++i) x *= 2 - value * x;
  return x;
}

// The smallest m >= 0 with m * step == target modulo 2^bits, if there is one.
inline std::optional<std::uint64_t> first_multiple(std::uint64_t step, std::uint64_t target, unsigned bits) noexcept {
  const auto mask = bits >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << bits) - 1;
  step &= mask;
  target &= mask;
  if (!target) return 0;
  if (!step) return std::nullopt;
  const unsigned twos = unsigned(__builtin_ctzll(step));
  if (unsigned(__builtin_ctzll(target)) < twos) return std::nullopt;
  const unsigned rest = bits - twos;
  const auto rest_mask = rest >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << rest) - 1;
  return ((target >> twos) * inverse_odd(step >> twos)) & rest_mask;
}

// How a value is compared against a bound that stays.
enum class Order : std::uint8_t { Below, BelowOrEqual, Above, AboveOrEqual };

// How many consecutive rounds satisfy the order, when the value is `value` in
// the first of them and moves by `step` each round. Arithmetic modulo 2^bits;
// signed orders compare with the sign bit flipped. Only values on the near
// side of the bound are counted, so none of them wraps: the answer can fall
// short of the truth and never passes it.
inline std::uint64_t rounds_in_order(Order order, bool is_signed, std::uint64_t value, std::uint64_t step,
                                     std::uint64_t bound, unsigned bits) noexcept {
  const auto mask = bits >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << bits) - 1;
  const auto sign = std::uint64_t{1} << (bits - 1);
  value &= mask;
  step &= mask;
  bound &= mask;
  if (is_signed) {
    value ^= sign;
    bound ^= sign;
  }
  const bool holds = order == Order::Below ? value < bound : order == Order::BelowOrEqual ? value <= bound
      : order == Order::Above ? value > bound : value >= bound;
  if (!holds) return 0;
  if (!step) return ~std::uint64_t{0};
  const bool up = !(step & sign);
  const auto stride = up ? step : (0 - step) & mask;
  const auto and_one = [](std::uint64_t count) { return count == ~std::uint64_t{0} ? count : count + 1; };
  switch (order) {
    case Order::Below: return up ? (bound - value - 1) / stride + 1 : 1;
    case Order::BelowOrEqual: return up ? and_one((bound - value) / stride) : 1;
    case Order::Above: return up ? 1 : (value - bound - 1) / stride + 1;
    default: return up ? 1 : and_one((value - bound) / stride);
  }
}

}  // namespace mundo_x::laplace
