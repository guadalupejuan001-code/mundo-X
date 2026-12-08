#pragma once

#include "mundo_x/infinite_program.hpp"

#include <algorithm>
#include <array>
#include <mutex>
#include <type_traits>

namespace mundo_x {

// A single persistent owner shared by hosts, emulated guest devices and
// renderers. Observations return values and version metadata under one lock.
// No query or snapshot measures or materializes the rule-defined background.
class InfiniteSession {
 public:
  using Background = InfiniteCore::Background;
  using Limits = InfiniteCore::Limits;
  using Gate = InfiniteCore::Gate;
  using Term = InfiniteCore::Term;
  using Stats = InfiniteCore::Stats;
  using Observable = InfiniteObservable;
  // Dedicated session representation for joint arithmetic. Same ownership
  // discipline as InfiniteSession, without allocating the generic core.
  class Joint {
   public:
    explicit Joint(const Limits& limits):register_(InfiniteCore::make_joint_register(limits)) {}
    Joint(const Joint&)=delete;
    Joint& operator=(const Joint&)=delete;
    template<class Reduce>
    std::uint64_t apply_basis_stream(const std::uint8_t* data, std::size_t bytes,
                                    std::uint64_t initial, Reduce&& reduce) {
      std::lock_guard<std::mutex> lock(mutex_);
      return register_.apply_basis_stream(data, bytes, initial, std::forward<Reduce>(reduce));
    }
    template<class Execute>
    std::uint64_t apply_basis_stream(const std::uint8_t* data,std::size_t bytes,
                                    std::uint64_t initial,unsigned lanes,Execute&& execute) {
      std::lock_guard<std::mutex> lock(mutex_);
      return register_.apply_basis_stream(data,bytes,initial,lanes,std::forward<Execute>(execute));
    }
    InfiniteCore::JointRegister::Ket basis_snapshot() const {
      std::lock_guard<std::mutex> lock(mutex_);return register_.basis();
    }
    std::size_t state_bytes() const {
      std::lock_guard<std::mutex> lock(mutex_);return register_.state_bytes();
    }
   private:
    mutable std::mutex mutex_;
    InfiniteCore::JointRegister register_;
  };

  struct Observation {
    std::vector<double> values;
    Stats stats;
    std::uint64_t revision = 0, epoch = 0;
    // Temporary observer payload for this batch, excluding allocator overhead.
    std::size_t observer_builds = 0, observer_payload_bytes = 0;
  };
  struct Metadata { Stats stats; Background background; std::uint64_t epoch; };

  explicit InfiniteSession(Background background = Background::Zero)
      : InfiniteSession(background, Limits{}) {}
  InfiniteSession(Background background, const Limits& limits)
      : limits_(limits), core_(background, limits) {}
  InfiniteSession(const InfiniteSession&) = delete;
  InfiniteSession& operator=(const InfiniteSession&) = delete;

  const Limits& limits() const { return limits_; }
  Background background() const {
    std::lock_guard<std::mutex> lock(mutex_); return core_.background();
  }
  Stats stats() const {
    std::lock_guard<std::mutex> lock(mutex_); return core_.stats();
  }
  std::uint64_t epoch() const {
    std::lock_guard<std::mutex> lock(mutex_); return epoch_;
  }
  Metadata metadata() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return {core_.stats(), core_.background(), epoch_};
  }

  // Ether rules and finite modifications belong to this same state. A global
  // layer is a writer operation; reading a viewport never prepares a layer.
  void h_all() {
    std::lock_guard<std::mutex> lock(mutex_);
    auto candidate = core_;
    candidate.h_all();
    commit_if_changed(std::move(candidate), false);
  }
  void cz_neighbors() {
    std::lock_guard<std::mutex> lock(mutex_);
    auto candidate = core_;
    candidate.cz_neighbors();
    commit_if_changed(std::move(candidate), false);
  }
  EtherCore::Stats ether_stats() const {
    std::lock_guard<std::mutex> lock(mutex_); return core_.ether_stats();
  }
  InfiniteCore::GateWorkStats gate_work_stats() const {
    std::lock_guard<std::mutex> lock(mutex_); return core_.gate_work_stats();
  }

  void apply(const std::vector<Gate>& gates) {
    validate_gate_transport(gates);
    std::lock_guard<std::mutex> lock(mutex_);
    if (gates.empty()) return;
    require_epoch();
    core_.apply(gates);
    ++epoch_;
  }

  Observation query_batch(const std::vector<Observable>& observables) const {
    validate_query_transport(observables);
    std::lock_guard<std::mutex> lock(mutex_);
    Observation result;
    result.values.reserve(observables.size());
    InfiniteCore::ObserverCache observers;
    for (const auto& observable : observables)
      result.values.push_back(core_.expectation_cached(observable.terms, observable.sign, &observers));
    result.observer_builds = observers.builds;
    result.observer_payload_bytes = observers.payload_bytes;
    result.stats = core_.stats();
    result.revision = result.stats.revision;
    result.epoch = epoch_;
    return result;
  }

  double probability_one(const std::string& address) const {
    std::lock_guard<std::mutex> lock(mutex_); return core_.probability_one(address);
  }

  // Direct deterministic byte view used by the PC MemoryFabric. These calls
  // share the same lock/state as the Infinite language qload8/qstore8 commands.
  // qload8 never measures; qstore8 commits the complete byte as one candidate.
  std::uint8_t qload8(const std::string& byte_address) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return infinite_program_detail::qload8(core_, byte_address);
  }

  void qstore8(const std::string& byte_address, std::uint8_t value) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto candidate = core_;
    infinite_program_detail::qstore8(candidate, byte_address, value);
    commit_if_changed(std::move(candidate), false);
  }

  // The PC exposes only a finite window of the same byte-addressed state.
  // Keep a whole operand under one lock and stage its result before publishing.
  static constexpr std::size_t pc_window_bytes = 256;

  void qload_pc_bytes(std::uint64_t first, std::uint8_t* out, std::size_t bytes) const {
    check_pc_byte_range(first, out, bytes);
    std::array<std::uint8_t, pc_window_bytes> values;
    std::lock_guard<std::mutex> lock(mutex_);
    for (std::size_t i = 0; i < bytes; ++i) values[i] = qload_pc_byte((first + i) * 8);
    std::copy_n(values.data(), bytes, out);
  }

  void qstore_pc_bytes(std::uint64_t first, const std::uint8_t* in, std::size_t bytes) {
    check_pc_byte_range(first, in, bytes);
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Gate> flips;
    for (std::size_t i = 0; i < bytes; ++i) {
      const auto first_bit = (first + i) * 8;
      const auto change = qload_pc_byte(first_bit) ^ in[i];
      for (unsigned bit = 0; bit < 8; ++bit) {
        if (change & (1U << bit)) flips.push_back({'X', std::to_string(first_bit + bit), {}});
      }
    }
    if (flips.empty()) return;
    require_epoch();
    core_.apply(flips);
    ++epoch_;
  }

  CompactCore::ZMeasurement measure_z(const std::string& address) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto candidate = core_;
    const auto result = candidate.measure_z(address);
    commit_if_changed(std::move(candidate), false);
    return result;
  }

  double force_measure_z(const std::string& address, bool outcome_one) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto candidate = core_;
    const auto result = candidate.force_measure_z(address, outcome_one);
    commit_if_changed(std::move(candidate), false);
    return result;
  }

  void seed(std::uint64_t value) {
    std::lock_guard<std::mutex> lock(mutex_);
    require_epoch();
    core_.seed(value);
    ++epoch_; // Quantum revision is unchanged; persisted RNG did change.
  }

  std::size_t compact_background() {
    std::lock_guard<std::mutex> lock(mutex_);
    auto candidate = core_;
    const auto count = candidate.compact_background();
    commit_if_changed(std::move(candidate), false);
    return count;
  }

  void reset(Background background) {
    InfiniteCore candidate(background, limits_);
    std::lock_guard<std::mutex> lock(mutex_);
    require_epoch();
    core_ = std::move(candidate);
    ++epoch_;
  }

  std::string snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_); return core_.snapshot();
  }

  void restore(const std::string& saved) {
    auto candidate = InfiniteCore::from_snapshot(saved, limits_);
    std::lock_guard<std::mutex> lock(mutex_);
    require_epoch();
    core_ = std::move(candidate);
    ++epoch_; // Always invalidates observers, even for an equal revision.
  }

  std::string execute(const std::string& program) {
    return execute_prepared(program, [](const std::string& output) { return output; });
  }

  // The C transport allocates its owned response inside this transaction.
  // If response allocation fails, state/RNG/epoch stay unchanged as well.
  // prepare must not reenter this session, and its returned type must move
  // without throwing. It should only prepare an owned response, not publish it.
  template<class Prepare>
  auto execute_prepared(const std::string& program, Prepare prepare,
                        bool require_matching_background = false)
      -> typename std::invoke_result<Prepare, const std::string&>::type {
    using Output = typename std::invoke_result<Prepare, const std::string&>::type;
    static_assert(std::is_nothrow_move_constructible<Output>::value,
                  "Prepared output must have a nonthrowing move constructor");
    std::lock_guard<std::mutex> lock(mutex_);
    auto candidate = core_;
    auto result = infinite_program_detail::run(candidate, program, require_matching_background);
    const bool changed = result.explicit_mutation ||
                         candidate.stats().revision != core_.stats().revision;
    if (changed) require_epoch();
    auto output = prepare(result.output); // Last potentially failing step.
    if (changed) { core_ = std::move(candidate); ++epoch_; }
    return output;
  }

 private:
  static void check_pc_byte_range(std::uint64_t first, const void* data, std::size_t bytes) {
    constexpr auto last = std::numeric_limits<std::uint64_t>::max() / 8;
    if (!data || !bytes || bytes > pc_window_bytes || first > last - (bytes - 1))
      throw std::out_of_range("InfiniteCore PC byte range");
  }

  std::uint8_t qload_pc_byte(std::uint64_t first_bit) const {
    std::uint8_t value = 0;
    for (unsigned bit = 0; bit < 8; ++bit) {
      const auto one = core_.probability_one(std::to_string(first_bit + bit));
      if (one != 0.0 && one != 1.0)
        throw std::runtime_error("InfiniteCore PC operand contains a quantum bit");
      if (one == 1.0) value |= std::uint8_t(1U << bit);
    }
    return value;
  }

  static void add_transport_bytes(std::size_t& total, std::size_t extra) {
    if (extra > infinite_program_detail::max_batch_address_bytes - total)
      throw std::length_error("request address text exceeds 16 MiB");
    total += extra;
  }

  static void validate_gate_transport(const std::vector<Gate>& gates) {
    if (gates.size() > infinite_program_detail::max_batch_gates)
      throw std::length_error("batch exceeds 65536 gates");
    std::size_t bytes = 0;
    for (const auto& gate : gates) {
      add_transport_bytes(bytes, gate.first.size());
      add_transport_bytes(bytes, gate.second.size());
    }
  }

  static void validate_query_transport(const std::vector<Observable>& observables) {
    if (observables.size() > infinite_program_detail::max_observables)
      throw std::length_error("batch exceeds 4096 observables");
    std::size_t terms = 0, bytes = 0;
    for (const auto& observable : observables) {
      if (observable.terms.size() > infinite_program_detail::max_batch_query_terms - terms)
        throw std::length_error("batch exceeds 65536 Pauli terms");
      terms += observable.terms.size();
      for (const auto& term : observable.terms) add_transport_bytes(bytes, term.address.size());
    }
  }

  void require_epoch() const {
    if (epoch_ == std::numeric_limits<std::uint64_t>::max())
      throw std::overflow_error("infinite-session observation epoch overflow");
  }
  void commit_if_changed(InfiniteCore candidate, bool explicit_mutation) {
    if (!explicit_mutation && candidate.stats().revision == core_.stats().revision) return;
    require_epoch();
    core_ = std::move(candidate);
    ++epoch_;
  }

  const Limits limits_;
  mutable std::mutex mutex_;
  InfiniteCore core_;
  std::uint64_t epoch_ = 0;
};

}  // namespace mundo_x
