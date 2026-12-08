// InfiniteCore's joint multiply-subtract register: the operator against an
// independent big-integer identity, its inverse, coherent branches and rows.
#include <array>
#include <cmath>
#include <complex>
#include <cstdint>
#include <iostream>
#include <random>
#include <stdexcept>
#include <vector>

#include "mundo_x/infinite_crypto_register.hpp"

namespace {
using namespace mundo_x;
using namespace mundo_x::crypto_detail;
std::size_t checks = 0, oracle_comparisons = 0;
std::mt19937_64 rng(0x190f6);

void check(bool condition, const char* what) {
  ++checks;
  if (!condition) throw std::runtime_error(what);
}
std::uint32_t edge_word() {
  static constexpr std::array<std::uint32_t, 6> edges{0, 1, 2, 0x7fffffffU, 0x80000000U, 0xffffffffU};
  return (rng() & 3) ? std::uint32_t(rng()) : edges[rng() % edges.size()];
}
MulSubKet random_ket() {
  MulSubKet ket;
  for (auto& x : ket.w) x = edge_word();
  return ket;
}

// Independent of the limb recurrence: with a separate schoolbook sum,
//   A + (carry_out + borrow_out) * 2^(32n) == R + q*M + carry_in + borrow_in.
bool identity_holds(const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& r,
                    const std::vector<std::uint32_t>& m, std::uint32_t q, MulSubChains in,
                    MulSubChains out) {
  const auto n = a.size();
  std::vector<std::uint64_t> rhs(n + 1, 0);
  for (std::size_t i = 0; i < n; ++i) {
    const std::uint64_t p = std::uint64_t(q) * m[i];
    rhs[i] += p & 0xffffffffULL;
    rhs[i + 1] += p >> 32;
  }
  rhs[0] += std::uint64_t(in.carry) + (in.borrow & 1U);
  for (std::size_t i = 0; i < n; ++i) rhs[i] += r[i];
  for (std::size_t i = 0; i < n; ++i) {
    rhs[i + 1] += rhs[i] >> 32;
    rhs[i] &= 0xffffffffULL;
  }
  for (std::size_t i = 0; i < n; ++i)
    if (rhs[i] != a[i]) return false;
  return rhs[n] == std::uint64_t(out.carry) + out.borrow && out.borrow <= 1;
}

void rows_against_identity() {
  for (int trial = 0; trial < 20000; ++trial) {
    const std::size_t n = 1 + rng() % 64;
    std::vector<std::uint32_t> a(n), m(n);
    for (auto& x : a) x = edge_word();
    for (auto& x : m) x = edge_word();
    const auto q = edge_word();
    const MulSubChains in{edge_word(), std::uint32_t(rng() & 1)};
    auto r = a;
    const auto out = mulsub32_row(r.data(), m.data(), n, q, in);
    check(identity_holds(a, r, m, q, in, out), "row identity");
    auto back = r;
    const auto again = muladd32_row(back.data(), m.data(), n, q, in);
    check(back == a && again.carry == out.carry && again.borrow == out.borrow, "row inverse");
    ++oracle_comparisons;
  }
}

void operator_is_a_permutation() {
  auto reg = make_crypto_register(InfiniteCore::Limits{});
  for (int trial = 0; trial < 50000; ++trial) {
    const unsigned k = 1 + unsigned(rng() % MulSubKet::max_limbs);
    const auto original = random_ket();
    reg.set_basis(original);
    reg.apply(k);
    const auto& out = reg.basis();
    std::vector<std::uint32_t> a(original.a(), original.a() + k), m(original.m(), original.m() + k);
    auto r = a;
    const auto chains = mulsub32_row(r.data(), m.data(), k, original.w[MulSubKet::q_word], original.chains_in());
    check(std::equal(r.begin(), r.end(), out.a()), "operator A");
    check(out.w[0] == original.w[0] + chains.carry && out.w[1] == original.w[1] + chains.borrow,
          "operator accumulators");
    for (unsigned w = 2; w < MulSubKet::words; ++w)
      if (w < MulSubKet::a_word || w >= MulSubKet::a_word + k)
        check(out.w[w] == original.w[w], "controls, spare limbs and M are unchanged");
    reg.apply(k, true);
    check(reg.basis() == original, "inverse after forward");
    reg.apply(k, true);
    reg.apply(k);
    check(reg.basis() == original, "forward after inverse");
    ++oracle_comparisons;
  }
}

void joint_rows() {
  auto reg = make_crypto_register(InfiniteCore::Limits{});
  CryptoStats stats;
  std::uint64_t limbs = 0;
  for (int trial = 0; trial < 5000; ++trial) {
    const std::size_t n = 1 + rng() % 60;
    std::vector<std::uint32_t> a(n), m(n);
    for (auto& x : a) x = edge_word();
    for (auto& x : m) x = edge_word();
    const auto q = edge_word();
    const MulSubChains in{edge_word(), std::uint32_t(rng() & 1)};
    auto expect = a;
    MulSubChains before_last = in;
    if (n > 1) before_last = mulsub32_row(expect.data(), m.data(), n - 1, q, in);
    const auto last = mulsub32_step(expect[n - 1], q, m[n - 1], before_last.carry, before_last.borrow);
    expect[n - 1] = last.result;
    const auto got = mulsub32_row_joint(reg, a.data(), m.data(), n, q, in, stats);
    check(got && a == expect && got->chains.carry == last.carry && got->chains.borrow == last.borrow &&
          got->low == last.low && got->difference == last.difference, "joint row equals the scalar row");
    limbs += n;
    ++oracle_comparisons;
  }
  check(stats.ops == 5000 && stats.limbs == limbs && stats.rejects == 0, "joint counters");
  check(stats.active_qubits == MulSubKet::used_qubits(MulSubKet::max_limbs) && stats.active_qubits <= 1024,
        "peak tile qubits");

  reg.set_coherent({{random_ket(), {1.0, 0.0}}});
  std::vector<std::uint32_t> a{1, 2, 3}, m{4, 5, 6};
  check(!mulsub32_row_joint(reg, a.data(), m.data(), 3, 7, {0, 0}, stats) && stats.rejects == 1,
        "a coherent register refuses classical loading");
  bool threw = false;
  try { reg.apply(0); } catch (const std::invalid_argument&) { threw = true; }
  check(threw, "zero limbs rejected");
  threw = false;
  try { reg.apply(MulSubKet::max_limbs + 1); } catch (const std::invalid_argument&) { threw = true; }
  check(threw, "oversized tile rejected");
  threw = false;
  try { InfiniteCryptoRegister small(512, 1024, 1 << 20); } catch (const std::length_error&) { threw = true; }
  check(threw, "register must fit InfiniteCore limits");
}

void coherent_branches() {
  auto reg = make_crypto_register(InfiniteCore::Limits{});
  std::uniform_real_distribution<double> phase(0, 6.283185307179586);
  for (int trial = 0; trial < 500; ++trial) {
    const unsigned k = 1 + unsigned(rng() % MulSubKet::max_limbs);
    const std::size_t count = 2 + rng() % 6;
    std::vector<MulSubRegister::Branch> branches;
    for (std::size_t i = 0; i < count; ++i)
      branches.push_back({random_ket(), std::polar(1.0 / std::sqrt(double(count)), phase(rng))});
    reg.set_coherent(branches);
    const auto original = reg.branches();
    reg.apply(k);
    long double norm = 0;
    for (std::size_t i = 0; i < original.size(); ++i) {
      auto expect = original[i].ket;
      MulSubRegister::transform(expect, k, false);
      check(reg.branches()[i].ket == expect && reg.branches()[i].amplitude == original[i].amplitude,
            "each branch permuted with its own controls, amplitude kept");
      norm += std::norm(reg.branches()[i].amplitude);
    }
    check(std::abs(norm - 1.L) < 1e-12L, "norm preserved");
    reg.apply(k, true);
    for (std::size_t i = 0; i < original.size(); ++i)
      check(reg.branches()[i].ket == original[i].ket, "coherent inverse");
    ++oracle_comparisons;
  }
}
}  // namespace

int main() {
  bool ok = true;
  try {
    rows_against_identity();
    operator_is_a_permutation();
    joint_rows();
    coherent_branches();
  } catch (const std::exception& error) {
    std::cerr << "infinite_crypto_register: " << error.what() << '\n';
    ok = false;
  }
  std::cout << "{\"ok\":" << (ok ? "true" : "false") << ",\"checks\":" << checks
            << ",\"oracle_comparisons\":" << oracle_comparisons << "}\n";
  return ok ? 0 : 1;
}
