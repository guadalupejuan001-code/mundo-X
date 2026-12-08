#pragma once
// Joint multiply-subtract operator for InfiniteCore's 1024-qubit
// computational-basis register. Companion of joint_detail::JointRegister.
// It reproduces, limb by limb, the two independent chains of the guest loop
// ci!SymCryptFdefRawDivMod+0x19e (product carry and subtraction borrow):
//
//   P_i = q*M_i + c_i            c_{i+1} = P_i >> 32
//   D_i = A_i - b_i - lo32(P_i)  A_i <- lo32(D_i),  b_{i+1} = bit 32 of D_i
//
//   U(k): |accC, accB, q, c, b, A[k], M[k]>
//       -> |accC + c_k, accB + b_k, q, c, b, A', M>
//
// For fixed controls (q, c, b, M) the map on A is A -> A - Q (mod 2^(32k)),
// so U is a permutation of basis kets; its inverse is the multiply-add.
// Coherent states are transformed branch by branch, amplitudes verbatim.
// This is host computation of a reversible operator: not a QPU and not a
// claim of quantum speedup.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <vector>

#include "mundo_x/infinite_core.hpp"

namespace mundo_x::crypto_detail {

struct MulSubStep {
  std::uint32_t result, carry, borrow, low;
  std::uint64_t difference;  // the guest's 64-bit RCX after both subtractions
};

// One guest iteration. q, m and carry are below 2^32, so q*m + carry < 2^64.
constexpr MulSubStep mulsub32_step(std::uint32_t a, std::uint32_t q, std::uint32_t m,
                                   std::uint32_t carry, std::uint32_t borrow) noexcept {
  const std::uint64_t product = std::uint64_t(q) * m + carry;
  const auto low = std::uint32_t(product);
  const std::uint64_t difference = std::uint64_t(a) - (borrow & 1U) - low;
  return {std::uint32_t(difference), std::uint32_t(product >> 32),
          std::uint32_t((difference >> 32) & 1U), low, difference};
}

struct MulSubChains {
  std::uint32_t carry, borrow;
};

inline MulSubChains mulsub32_row(std::uint32_t* a, const std::uint32_t* m, std::size_t n,
                                 std::uint32_t q, MulSubChains in) noexcept {
  for (std::size_t i = 0; i < n; ++i) {
    const auto step = mulsub32_step(a[i], q, m[i], in.carry, in.borrow);
    a[i] = step.result;
    in = {step.carry, step.borrow};
  }
  return in;
}

// Inverse row: R -> A, returning the same final chains as the forward row.
inline MulSubChains muladd32_row(std::uint32_t* r, const std::uint32_t* m, std::size_t n,
                                 std::uint32_t q, MulSubChains in) noexcept {
  in.borrow &= 1U;
  for (std::size_t i = 0; i < n; ++i) {
    const std::uint64_t product = std::uint64_t(q) * m[i] + in.carry;
    const std::uint64_t sum = std::uint64_t(r[i]) + in.borrow + std::uint32_t(product);
    r[i] = std::uint32_t(sum);
    in = {std::uint32_t(product >> 32), std::uint32_t(sum >> 32)};
  }
  return in;
}

// One 1024-qubit basis ket. Qubit i is bit (i % 32) of word i / 32.
//   word 0  carry accumulator      word 1  borrow accumulator
//   word 2  multiplier q           word 3  carry in
//   word 4  borrow in (bit 0)      words [5,18)  A limbs
//   words [18,31) M limbs          word 31 spare
struct alignas(32) MulSubKet {
  static constexpr unsigned qubits = 1024, words = 32;
  static constexpr unsigned carry_acc = 0, borrow_acc = 1, q_word = 2, carry_word = 3;
  static constexpr unsigned borrow_word = 4, a_word = 5, max_limbs = 13;
  static constexpr unsigned m_word = a_word + max_limbs;
  static_assert(m_word + max_limbs <= words, "1024-qubit layout");

  std::array<std::uint32_t, words> w{};

  bool operator==(const MulSubKet& other) const noexcept { return w == other.w; }
  bool operator<(const MulSubKet& other) const noexcept { return w < other.w; }
  std::uint32_t* a() noexcept { return w.data() + a_word; }
  const std::uint32_t* a() const noexcept { return w.data() + a_word; }
  std::uint32_t* m() noexcept { return w.data() + m_word; }
  const std::uint32_t* m() const noexcept { return w.data() + m_word; }
  MulSubChains chains_in() const noexcept { return {w[carry_word], w[borrow_word] & 1U}; }

  // Logical qubits a k-limb operator reads or writes.
  static constexpr unsigned used_qubits(unsigned limbs) noexcept { return 161 + 64 * limbs; }

  static MulSubKet load(std::uint32_t q, MulSubChains in, const std::uint32_t* a,
                        const std::uint32_t* m, unsigned limbs) {
    if (!limbs || limbs > max_limbs || !a || !m) throw std::invalid_argument("mulsub tile limbs");
    MulSubKet ket;
    ket.w[q_word] = q;
    ket.w[carry_word] = in.carry;
    ket.w[borrow_word] = in.borrow & 1U;
    std::copy_n(a, limbs, ket.a());
    std::copy_n(m, limbs, ket.m());
    return ket;
  }
};
static_assert(sizeof(MulSubKet) == 128 && alignof(MulSubKet) == 32,
              "packed register: 1024 bits, 32-byte alignment");
static_assert(MulSubKet::used_qubits(MulSubKet::max_limbs) <= MulSubKet::qubits, "tile fits");

class MulSubRegister {
 public:
  using Ket = MulSubKet;
  struct Branch {
    Ket ket;
    std::complex<double> amplitude;
  };
  static constexpr std::size_t max_branches = 4096;

  // Same admission rule as JointRegister: the whole 1024-qubit register must
  // fit the owning InfiniteCore's limits.
  MulSubRegister(std::size_t active_limit, std::size_t component_limit, std::size_t state_limit)
      : state_limit_(state_limit) {
    if (active_limit < Ket::qubits || component_limit < Ket::qubits || state_limit < sizeof(Ket))
      throw std::length_error("mulsub register exceeds InfiniteCore limits");
  }

  bool is_basis() const noexcept { return coherent_.empty(); }
  const Ket& basis() const {
    if (!coherent_.empty()) throw std::logic_error("coherent state is not a basis ket");
    return basis_;
  }
  const std::vector<Branch>& branches() const noexcept { return coherent_; }
  std::size_t state_bytes() const noexcept {
    return coherent_.empty() ? sizeof(Ket) : coherent_.size() * sizeof(Branch);
  }
  void set_basis(const Ket& ket) noexcept {
    basis_ = ket;
    coherent_.clear();
  }
  void set_coherent(std::vector<Branch> branches) {
    if (branches.empty() || branches.size() > max_branches ||
        branches.size() > state_limit_ / sizeof(Branch))
      throw std::length_error("mulsub coherent-state budget");
    std::sort(branches.begin(), branches.end(),
              [](const Branch& x, const Branch& y) { return x.ket < y.ket; });
    long double norm = 0;
    for (std::size_t i = 0; i < branches.size(); ++i) {
      const auto& b = branches[i];
      if (!std::isfinite(b.amplitude.real()) || !std::isfinite(b.amplitude.imag()) ||
          b.amplitude == std::complex<double>{})
        throw std::invalid_argument("invalid mulsub amplitude");
      if (i && branches[i - 1].ket == b.ket) throw std::invalid_argument("duplicate basis ket");
      norm += std::norm(b.amplitude);
    }
    if (!std::isfinite(norm) || std::abs(norm - 1.L) > 1e-10L)
      throw std::invalid_argument("mulsub state not normalized");
    coherent_.swap(branches);
  }

  // The basis permutation itself. No allocation, no per-qubit gates.
  static void transform(Ket& ket, unsigned limbs, bool inverse) noexcept {
    const auto q = ket.w[Ket::q_word];
    if (!inverse) {
      const auto out = mulsub32_row(ket.a(), ket.m(), limbs, q, ket.chains_in());
      ket.w[Ket::carry_acc] += out.carry;
      ket.w[Ket::borrow_acc] += out.borrow;
    } else {
      const auto out = muladd32_row(ket.a(), ket.m(), limbs, q, ket.chains_in());
      ket.w[Ket::carry_acc] -= out.carry;
      ket.w[Ket::borrow_acc] -= out.borrow;
    }
  }

  void apply(unsigned limbs, bool inverse = false) {
    if (!limbs || limbs > Ket::max_limbs) throw std::invalid_argument("mulsub limbs");
    if (coherent_.empty()) transform(basis_, limbs, inverse);
    else for (auto& branch : coherent_) transform(branch.ket, limbs, inverse);
  }

 private:
  std::size_t state_limit_;
  Ket basis_{};
  std::vector<Branch> coherent_;
};

struct CryptoStats {
  std::uint64_t ops = 0;      // committed rows, not RSA verifications
  std::uint64_t limbs = 0;    // 32-bit words transformed
  std::uint64_t tiles = 0;    // 1024-qubit register loads
  std::uint64_t host_ns = 0;  // operator time only
  unsigned active_qubits = 0; // peak used logical bits per tile
  std::uint64_t rejects = 0;
};

struct MulSubRowResult {
  MulSubChains chains;         // carry and borrow after the last limb
  std::uint32_t low;           // lo32(q*M + carry) of the last limb (guest EAX)
  std::uint64_t difference;    // 64-bit difference of the last limb (guest RCX)
};

// Classical-input row through 13-limb tiles chained by their two accumulators.
// `a` must be the caller's scratch copy: on failure it may be partly updated
// and must be discarded. Chaining reads accumulators, so this is basis-only.
inline std::optional<MulSubRowResult> mulsub32_row_joint(MulSubRegister& reg, std::uint32_t* a,
                                                         const std::uint32_t* m, std::size_t n,
                                                         std::uint32_t q, MulSubChains in,
                                                         CryptoStats& stats) {
  using Clock = std::chrono::steady_clock;
  const auto begin = Clock::now();
  try {
    if (!n || !a || !m) throw std::invalid_argument("mulsub row span");
    if (!reg.is_basis()) throw std::logic_error("classical loading would destroy coherence");
    in.borrow &= 1U;
    std::uint64_t tiles = 0;
    unsigned peak = 0;
    const auto run = [&](std::size_t at, unsigned k) {
      reg.set_basis(MulSubKet::load(q, in, a + at, m + at, k));
      reg.apply(k);
      const auto& ket = reg.basis();
      std::copy_n(ket.a(), k, a + at);
      in = {ket.w[MulSubKet::carry_acc], ket.w[MulSubKet::borrow_acc]};  // both started at 0
      ++tiles;
      peak = std::max(peak, MulSubKet::used_qubits(k));
    };
    std::size_t at = 0;
    for (; n - at > 1; ) {
      const auto k = unsigned(std::min<std::size_t>(MulSubKet::max_limbs, n - 1 - at));
      run(at, k);
      at += k;
    }
    // The last limb is its own tile: the guest leaves its partial values in
    // EAX and RCX, which are functions of that tile's input alone.
    const auto last = mulsub32_step(a[at], q, m[at], in.carry, in.borrow);
    run(at, 1);
    if (a[at] != last.result || in.carry != last.carry || in.borrow != last.borrow)
      throw std::logic_error("mulsub tail tile disagrees with its definition");
    ++stats.ops;
    stats.limbs += n;
    stats.tiles += tiles;
    stats.active_qubits = std::max(stats.active_qubits, peak);
    stats.host_ns += std::uint64_t(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - begin).count());
    return MulSubRowResult{in, last.low, last.difference};
  } catch (const std::exception&) {
    ++stats.rejects;
    return std::nullopt;
  }
}

}  // namespace mundo_x::crypto_detail

namespace mundo_x {
// InfiniteCore admits this register under the same limits as its
// JointRegister. The factory lives here because infinite_core.hpp is pinned
// byte for byte by reviewed consumers.
using InfiniteCryptoRegister = crypto_detail::MulSubRegister;
inline InfiniteCryptoRegister make_crypto_register(const InfiniteCore::Limits& limits) {
  return InfiniteCryptoRegister(limits.max_active_qubits, limits.max_component_qubits,
                                limits.max_state_bytes);
}
}  // namespace mundo_x
