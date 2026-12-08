#pragma once
// Alternative finite state representation for InfiniteCore's joint arithmetic.
// No gate replay, no tableau allocation, no external quantum hardware.
#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace mundo_x::joint_detail {
// One 1024-qubit computational-basis register:
// [0,64) accumulator, [64,1024) 60 LE words. No unused bits.
// The register occupies four consecutive 32-byte logical blocks.
// Bits are packed; zero bits are represented too. This is a basis ket,
// not a 1024-qubit dense amplitude vector or a stabilizer tableau.
struct alignas(32) BasisKet {
  static constexpr unsigned qubits=1024, accumulator_bytes=8;
  static constexpr unsigned payload_bytes=qubits/8, input_bytes=payload_bytes-accumulator_bytes;
  static constexpr unsigned words=input_bytes/2, block_bytes=32, blocks=payload_bytes/block_bytes;
  static_assert(input_bytes%2==0 && payload_bytes%block_bytes==0,"whole words and blocks");
  std::array<std::uint8_t,payload_bytes> bits{};
  bool operator==(const BasisKet& other) const noexcept{return bits==other.bits;}
  std::uint64_t accumulator() const noexcept {
    std::uint64_t value=0;
    for(unsigned i=0;i<8;++i)value|=std::uint64_t(bits[i])<<(8*i);
    return value;
  }
  void accumulator(std::uint64_t value) noexcept {
    for(unsigned i=0;i<8;++i)bits[i]=std::uint8_t(value>>(8*i));
  }
  void load_words(const std::uint8_t* data,std::size_t bytes) {
    if(bytes>input_bytes || (bytes&&!data))throw std::invalid_argument("joint input span");
    std::fill_n(bits.data()+accumulator_bytes,input_bytes,std::uint8_t{0});
    if(bytes)std::memcpy(bits.data()+accumulator_bytes,data,bytes);
  }
};
static_assert(sizeof(BasisKet)==128 && alignof(BasisKet)==32,"packed register: 1024 bits, 32-byte alignment");
static_assert(BasisKet::words==60 && BasisKet::blocks==4,"complete 1024-bit layout");

// Exact sum, modulo 2^64. The portable representation is always little-endian.
// Split the odd final byte out of the vectorizable loop. Independent lanes
// may reduce disjoint even-aligned spans and then combine their results.
inline std::uint64_t reduce_words(const std::uint8_t* data,std::size_t bytes) noexcept {
  std::uint64_t result=0;
  const std::size_t even=bytes&~std::size_t{1};
  for(std::size_t i=0;i<even;i+=2)
    result+=std::uint32_t(data[i])|(std::uint32_t(data[i+1])<<8);
  if(bytes!=even)result+=data[even];
  return result;
}

// U: |x>|a> -> |x>|a+sum16(x) mod 2^64>.
// U is a permutation of basis kets. The linear extension to sparse coherent
// states retains all complex amplitudes verbatim. Its inverse is subtraction.
// This is a joint symbolic operator, not a claim of quantum speedup.
class JointRegister {
 public:
  using Ket=BasisKet;
  // Compose one basis transformation from independently guarded spans of
  // complete words. Keep just the current logical block until final commit.
  class BasisStream {
   public:
    explicit BasisStream(std::uint64_t initial) noexcept : sum_(initial) {}

    template<class Reduce>
    void append_words(const std::uint8_t* input, unsigned words, Reduce&& reduce) {
      if (!words) return;
      const std::size_t bytes = std::size_t(words) * 2;
      const auto delta = std::forward<Reduce>(reduce)(input, words);
      const auto tail_size = (tail_size_ + bytes - 1) % Ket::input_bytes + 1;
      const auto keep = std::min(tail_size, bytes);
      std::memcpy(tail_.data() + tail_size - keep, input + bytes - keep, keep);
      tail_size_ = tail_size;
      sum_ += delta;
    }

    std::uint64_t sum() const noexcept { return sum_; }
    std::uint32_t last_word() const noexcept {
      if (!tail_size_) return 0;
      return std::uint32_t(tail_[tail_size_ - 2]) | (std::uint32_t(tail_[tail_size_ - 1]) << 8);
    }

    // This operation is used by an exclusive owner, with no readers during
    // commit. All read/reduction work has completed before writing the ket.
    std::uint64_t commit(JointRegister& target) const {
      if (!target.is_basis()) throw std::logic_error("classical loading would destroy coherence");
      auto& ket = target.basis_;
      auto* words = ket.bits.data() + Ket::accumulator_bytes;
      std::memcpy(words, tail_.data(), tail_size_);
      std::fill_n(words + tail_size_, Ket::input_bytes - tail_size_, std::uint8_t{0});
      ket.accumulator(sum_);
      return ket.accumulator();
    }

   private:
    std::array<std::uint8_t, Ket::input_bytes> tail_;
    std::size_t tail_size_ = 0;
    std::uint64_t sum_;
  };
  struct Branch {Ket ket;std::complex<double> amplitude;};
  static constexpr std::size_t max_branches=4096;
  explicit JointRegister(std::size_t active_limit,std::size_t component_limit,
                         std::size_t state_limit):state_limit_(state_limit) {
    if(active_limit<Ket::qubits||component_limit<Ket::qubits||state_limit<Ket::payload_bytes)
      throw std::length_error("joint register exceeds InfiniteCore limits");
  }
  const Ket& basis() const {
    if(!coherent_.empty())throw std::logic_error("coherent state is not a basis ket");
    return basis_;
  }
  bool is_basis() const noexcept{return coherent_.empty();}
  std::size_t state_bytes() const noexcept {
    // Committed payload, not allocator capacity or process RSS.
    return coherent_.empty()?sizeof(Ket):coherent_.size()*sizeof(Branch);
  }
  const std::vector<Branch>& branches() const noexcept{return coherent_;}
  void set_basis(const Ket& ket) noexcept {basis_=ket;coherent_.clear();}
  void set_coherent(std::vector<Branch> branches) {
    if(branches.empty()||branches.size()>max_branches||branches.size()>state_limit_/sizeof(Branch))
      throw std::length_error("joint coherent-state budget");
    // Sort a private candidate for duplicate checks, not a measurement.
    std::sort(branches.begin(),branches.end(),[](const Branch& a,const Branch& b){return a.ket.bits<b.ket.bits;});
    long double norm=0;
    for(std::size_t i=0;i<branches.size();++i){
      const auto& b=branches[i];
      if(!std::isfinite(b.amplitude.real())||!std::isfinite(b.amplitude.imag())||b.amplitude==std::complex<double>{})
        throw std::invalid_argument("invalid joint amplitude");
      if(i&&branches[i-1].ket==b.ket)throw std::invalid_argument("duplicate basis ket");
      norm+=std::norm(b.amplitude);
    }
    if(!std::isfinite(norm)||std::abs(norm-1.L)>1e-10L)throw std::invalid_argument("joint state not normalized");
    coherent_.swap(branches);
  }
  // Pure state transformation, with no allocation and no per-qubit gates.
  void apply(bool inverse=false) noexcept {
    auto update=[inverse](Ket& ket){
      const auto delta=reduce_words(ket.bits.data()+Ket::accumulator_bytes,Ket::input_bytes);
      const auto a=ket.accumulator();ket.accumulator(inverse?a-delta:a+delta);
    };
    if(coherent_.empty())update(basis_);
    else for(auto& branch:coherent_)update(branch.ket);
  }

  // The reversible XOR basis permutation can use the register's packed
  // representation in place. A stream applies it to consecutive registers
  // and to the occupied bytes of its final register.
  static void xor_basis_stream(std::uint8_t* state, const std::uint8_t* mask,
                               std::size_t bytes) noexcept {
    std::size_t at = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
    for (; bytes - at >= 16; at += 16) {
      vst1q_u8(state + at, veorq_u8(vld1q_u8(state + at), vld1q_u8(mask + at)));
    }
#endif
    for (; at < bytes; ++at) state[at] ^= mask[at];
  }

  void apply_xor(Ket mask) noexcept {
    const auto update = [&](Ket& ket) {
      xor_basis_stream(ket.bits.data(), mask.bits.data(), ket.bits.size());
    };
    if (is_basis()) update(basis_);
    else for (auto& branch : coherent_) update(branch.ket);
  }
  // For classical immutable input only: compose all block-load + U operations
  // algebraically. No intermediate kets need to be materialized. Final state
  // is the last block plus the exact accumulator, as in sequential execution.
  // The serial reducer must sum the input's little-endian words modulo 2^64,
  // preserving a trailing low byte. It can use the platform's SIMD kernel.
  template<class Reduce>
  std::uint64_t apply_basis_stream(const std::uint8_t* data,std::size_t bytes,
                                   std::uint64_t initial,Reduce&& reduce) {
    if (!is_basis()) throw std::logic_error("classical loading would destroy coherence");
    if (bytes && !data) throw std::invalid_argument("null joint stream");
    Ket candidate{};
    if (bytes) {
      const auto last = ((bytes - 1) / Ket::input_bytes) * Ket::input_bytes;
      candidate.load_words(data + last, bytes - last);
    }
    const auto delta = std::forward<Reduce>(reduce)(data, bytes);
    candidate.accumulator(initial + delta);
    set_basis(candidate); // Commit once. An exception leaves the prior ket intact.
    return basis_.accumulator();
  }

  // The executor must join every lane, including workers that fail.
  template<class Execute>
  std::uint64_t apply_basis_stream(const std::uint8_t* data,std::size_t bytes,
                                   std::uint64_t initial,unsigned lanes,Execute&& execute) {
    if (!lanes || lanes > 7) throw std::invalid_argument("joint reduction lanes");
    return apply_basis_stream(data, bytes, initial, [&](const std::uint8_t* input, std::size_t size) {
      if (lanes == 1) return reduce_words(input, size);
      const auto words = size / 2;
      std::array<std::uint64_t,7> partial{};
      std::array<std::uint8_t,7> completed{};
      execute(lanes,[&](std::size_t i){
        if(i>=lanes)throw std::out_of_range("joint worker index");
        // Multiplication of bounded remainders cannot overflow, even on 32-bit.
        const auto first=words/lanes*i+std::min<std::size_t>(words%lanes,i);
        const auto count=words/lanes+(i<words%lanes);
        partial[i]=count?reduce_words(input+2*first,2*count):0;
        completed[i]=1;
      });
      std::uint64_t delta = 0;
      for(unsigned i=0;i<lanes;++i){
        if(!completed[i])throw std::runtime_error("joint worker did not finish");
        delta+=partial[i];
      }
      if (size & 1) delta += input[size - 1];
      return delta;
    });
  }
 private:
  std::size_t state_limit_;
  Ket basis_{};
  std::vector<Branch> coherent_;
};
} // namespace mundo_x::joint_detail
