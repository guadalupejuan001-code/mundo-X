#pragma once

// COSMIC PC: an original, bounded x86 interpreter.
// Instruction encodings and architectural semantics follow the Intel SDM.
// Unsupported instructions and states stop with an explicit fault. The CPU
// models a subset of x86 real, protected and long modes, including CPL0/CPL3
// privilege transitions and guest x87, MMX and XMM state.
// Each step executes one instruction, or ONE element of a REP string operation,
// so an untrusted guest cannot monopolize a host thread inside a single step.
// instructions counts these bounded execution steps, not hardware retired ops.

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cmath>
#include <cfenv>
#include <algorithm>
#include <cstring>
#include <deque>
#include <functional>
#include <iomanip>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#if defined(__SSE__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 1)
#include <xmmintrin.h>
#endif
#include "memory_fabric.hpp"
#include "x86_ext80.hpp"
#include "x86_wide_integer.hpp"
#include "x86_ether_arm64.hpp"
#include "x86_ether_lazy_flags.hpp"
#include "x86_pe_checksum_reduce.hpp"
#include "x86_sha256_compress.hpp"
#include "x86_byte_range_scan.hpp"
#include "mundo_x/infinite_core.hpp"
#include "mundo_x/infinite_crypto_register.hpp"
#if defined(MUNDO_X_ETHER_ARM64_BLOCKS)
#include "../../native/include/mundo_x/ether_virtual/space.hpp"
#endif
#include "../../native/include/mundo_x/experimental/ether_memory_block.hpp"
#include "../../native/include/mundo_x/experimental/ether_shift_loop.hpp"
#if defined(MUNDO_X_PC_ETHER_NEXT)
#include "mundo_x/experimental/ether_transform.hpp"
#endif
// Dispatch of the CI.dll RawDivMod limb loop through InfiniteCore's joint
// register. On unless the build defines it as 0; a host can also switch it
// per CPU with enable_ci_mulsub32_hook() to compare both paths.
#ifndef MUNDO_X_CI_MULSUB32_HOOK
#define MUNDO_X_CI_MULSUB32_HOOK 1
#endif

namespace cosmic_pc {

enum class FaultCode {
  MemoryBounds, SegmentLimit, InvalidInstruction, UnsupportedOpcode,
  UnsupportedState, DivideError, UnsupportedPort, HostError, ProtectionFault,
  PageFault, MemoryBudget, DeviceNotAvailable, SimdFloatingPoint, X87FloatingPoint,
  StackFault, SegmentNotPresent, DebugException
};

enum class IdtSource { SoftwareInterrupt, CpuException, HardwareInterrupt };

struct IdtAttempt {
  IdtSource source = IdtSource::CpuException;
  std::uint8_t vector = 0;
  bool has_error = false;
  std::uint32_t stacked_error = 0;
  unsigned entry_bytes = 0, bytes_read = 0;
  std::optional<std::uint64_t> entry_address;
  std::uint64_t low = 0, high = 0;
  int failure_vector = -1;
  std::uint32_t failure_error = 0;
  std::uint64_t failure_address = 0;
  std::string failure;
};

struct IdtLoad {
  std::uint64_t ip, operand, base, cr3;
  std::uint16_t limit;
};

struct NearCall {
  std::uint64_t from, target, return_ip, rsp;
  std::array<std::uint64_t, 4> argument_registers;
};

struct InterruptFaultOrigin {
  static constexpr unsigned kRecentCalls = 8;
  std::uint64_t rip = 0, rsp = 0;
  std::optional<IdtLoad> last_idt_load;
  std::array<NearCall, kRecentCalls> recent_calls{};
  unsigned call_count = 0;
  std::array<std::uint8_t, 32> code{};
  std::array<std::uint8_t, 128> stack{};
  unsigned code_bytes = 0, stack_bytes = 0;
};

struct Fault {
  static constexpr unsigned kMaxIdtAttempts = 4;
  FaultCode code = FaultCode::HostError;
  std::uint16_t cs = 0;
  std::uint64_t eip = 0;
  std::uint16_t opcode = 0;
  std::vector<std::uint8_t> bytes;
  std::string reason;
  std::uint64_t linear_address = 0;
  std::uint32_t error_code = 0;
  std::array<IdtAttempt, kMaxIdtAttempts> idt_attempts{};
  unsigned idt_attempt_count = 0;
  std::optional<InterruptFaultOrigin> interrupt_origin = std::nullopt;
  std::string describe() const {
    std::ostringstream out;
    out << std::hex << std::setfill('0') << std::setw(4) << cs << ':'
        << std::setw(4) << eip << " opcode=" << std::setw(opcode > 255 ? 4 : 2)
        << opcode << " bytes=";
    for (const auto b : bytes) out << std::setw(2) << unsigned(b) << ' ';
    out << "(" << reason << ')';
    if (code == FaultCode::PageFault) out << " linear=" << linear_address << " error=" << error_code;
    return out.str();
  }
};

enum class StepResult { Executed, Halted, Faulted, WaitingForX87 };

// One x86 package, with contiguous xAPIC IDs and one or two threads per core.
struct CpuTopology {
  static constexpr unsigned kMaxLogical = 16;
  unsigned cores = 1;
  unsigned threads_per_core = 1;

  bool valid() const noexcept {
    return (threads_per_core == 1 || threads_per_core == 2) &&
           cores && cores <= kMaxLogical / threads_per_core;
  }
  unsigned logical_processors() const noexcept { return cores * threads_per_core; }
  static unsigned id_shift(unsigned count) noexcept {
    unsigned width = 0;
    for (unsigned encoded = count ? count - 1 : 0; encoded; encoded >>= 1) ++width;
    return width;
  }
};

class Cpu {
 private:
  std::unique_ptr<MemoryFabric> owned_memory_;

 public:
  static constexpr std::uint64_t kLocalApicAddress = 0xfee00000ULL;
  enum Register : unsigned { EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI, R8, R9, R10, R11, R12, R13, R14, R15 };
  enum Segment : unsigned { ES, CS, SS, DS, FS, GS };
  static constexpr std::uint32_t CF = 0x0001, PF = 0x0004, AF = 0x0010,
      ZF = 0x0040, SF = 0x0080, TF = 0x0100, IF = 0x0200, DF = 0x0400,
      OF = 0x0800;
  struct DescriptorTable { std::uint16_t limit; std::uint64_t base; };
  // LDTR/TR have visible selectors AND hidden descriptor caches. The
  // emulator does not claim hardware task switching or a full TSS engine.
  struct SystemRegister {
    std::uint16_t selector = 0;
    std::uint64_t base = 0;
    std::uint32_t limit = 0;
    bool valid = false;
    bool tss16 = false;
  };
  struct SegmentCache {
    std::uint64_t base = 0;
    std::uint32_t limit = 0xffff;
    std::uint16_t selector = 0;
    bool valid = true, code = false, writable = true, readable = true,
         big = false, long_code = false, conforming = false;
    std::uint8_t dpl = 0;
    bool inherited_from_real_mode = false;
    bool expand_down = false;
  };

  std::array<std::uint64_t, 16> regs{};
  std::array<std::uint16_t, 6> segments{};
  std::uint64_t eip = 0x7c00, cr2 = 0, cr3 = 0, efer = 0, fs_base = 0, gs_base = 0;
  // Lazy arithmetic state is a native-scope implementation detail. Public
  // observers see materialized EFLAGS whenever execution returns to the host.
  mutable std::uint32_t eflags = 2;
  std::uint32_t cr0 = 0x10, cr4 = 0;
  // Architectural XMM/MXCSR owned by the original guest CPU.
  std::array<std::array<std::uint8_t,16>,16> xmm{};
  std::uint32_t mxcsr=0x1f80;
  static constexpr std::uint32_t kMxcsrMask=0x0000ffffU; // DAZ bit6, FTZ bit15, all status/masks
#if defined(MUNDO_X_PC_ETHER_NEXT)
  struct EtherNextStats {
    std::uint64_t native_instructions = 0;
    mundo_x::ether_next::Cache::Stats cache;
  };
  // An explicit host policy for a subset already implemented by the
  // interpreter. Guest-visible CPUID is independent of this optimization.
  void enable_ether_next(bool enabled = true) noexcept {
    ether_next_enabled_ = enabled;
    if (!enabled) ether_next_cache_.invalidate();
  }
  bool ether_next_enabled() const noexcept { return ether_next_enabled_; }
  static constexpr bool ether_next_native_host() noexcept {
#if defined(__aarch64__) && defined(__linux__) && \
    defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return true;
#else
    return false;
#endif
  }
  EtherNextStats ether_next_stats() const noexcept {
    return {ether_next_native_instructions_, ether_next_cache_.stats()};
  }
#endif
  struct EtherArm64Stats {
    std::uint64_t translated = 0, hits = 0, blocks = 0, steps = 0;
    std::uint64_t protected32_steps = 0;
    std::uint64_t invalidated = 0, data_fallbacks = 0;
    std::uint64_t compiled_evictions = 0, native_compile_ns = 0;
    std::uint64_t code_version_hits = 0, code_byte_checks = 0, code_bytes_read = 0;
    std::uint64_t off_bus_register_steps = 0;
    std::uint64_t off_bus_ram_blocks = 0, off_bus_ram_steps = 0, ram_view_conflicts = 0;
    std::uint64_t staged_ram_blocks = 0, staged_ram_steps = 0, coalesced_ram_writes = 0;
    std::uint64_t ram_add_steps = 0;
    std::uint64_t repeated_loop_dispatches = 0, repeated_loop_steps = 0, rotate_steps = 0;
    std::uint64_t variable_rotate_steps = 0;
    std::uint64_t resident_read_hits = 0, resident_read_misses = 0, ram_read_callbacks = 0;
    std::uint64_t private_loop_steps = 0;
    std::uint64_t state_vector_dispatches = 0, state_vector_steps = 0;
    std::uint64_t protected32_state_vector_steps = 0;
    std::uint64_t lazy_flag_records = 0, lazy_flag_materializations = 0;
    std::uint64_t lazy_flags_evaluated = 0, lazy_flags_overwritten = 0;
    std::uint64_t chain_dispatches = 0, chain_links = 0, chain_steps = 0, chain_guard_exits = 0;
    std::uint64_t fused_test_branches = 0, fused_compare_branches = 0;
    std::uint64_t joint_compile_groups = 0, joint_compile_blocks = 0;
    std::uint64_t joint_live_groups = 0, joint_live_steps = 0;
    std::uint64_t unsupported_block_fallbacks = 0;
  };
  class EtherFlagScope {
   public:
    explicit EtherFlagScope(Cpu& cpu, bool enabled = true) noexcept : cpu_(cpu), enabled_(enabled) {
      if (enabled_) ++cpu_.ether_flag_scope_depth_;
    }
    EtherFlagScope(const EtherFlagScope&) = delete;
    EtherFlagScope& operator=(const EtherFlagScope&) = delete;
    ~EtherFlagScope() noexcept {
      if (enabled_ && cpu_.ether_flag_scope_depth_ && !--cpu_.ether_flag_scope_depth_)
        cpu_.materialize_ether_flags();
    }
   private:
    Cpu& cpu_;
    bool enabled_;
  };
  void materialize_ether_flags(std::uint32_t requested = ether_arm64::LazyFlags::kArithmetic) const noexcept {
    const auto evaluated = ether_lazy_flags_.materialize(eflags, requested);
    if (evaluated) {
      ++ether_arm64_stats_.lazy_flag_materializations;
      ether_arm64_stats_.lazy_flags_evaluated += evaluated;
    }
  }
  static constexpr bool ether_arm64_host() noexcept {
#if defined(MUNDO_X_ETHER_ARM64_BLOCKS)
    return true;
#else
    return false;
#endif
  }
  void enable_ether_arm64_blocks(bool enabled = true) {
#if defined(MUNDO_X_ETHER_ARM64_BLOCKS)
    if (enabled && !ether_arm64_cache_) {
      constexpr auto extent = ether_arm64::Cache::kLogicalBytes;
      auto space = std::make_unique<mundo_x::ether_virtual::Space>(extent);
      ether_arm64_cache_ = space->create<ether_arm64::Cache>(0, extent);
      ether_arm64_space_ = std::move(space);
    }
    ether_arm64_enabled_ = enabled;
    if (ether_arm64_enabled_ || topology_.logical_processors() == 1)
      memory.enable_code_page_versions(ether_arm64_enabled_);
#else
    (void)enabled;
#endif
  }
  bool ether_arm64_blocks_enabled() const noexcept {
#if defined(MUNDO_X_ETHER_ARM64_BLOCKS)
    return ether_arm64_enabled_;
#else
    return false;
#endif
  }
  // Switch at a vCPU boundary. A fresh translation makes the callback-only
  // control run use its own dispatch sequence with no failed inline probes.
  void enable_ether_arm64_resident_reads(bool enabled = true) noexcept {
#if defined(MUNDO_X_ETHER_ARM64_BLOCKS)
    if (ether_arm64_resident_reads_ != enabled && ether_arm64_cache_) ether_arm64_cache_->clear();
    ether_arm64_resident_reads_ = enabled;
#else
    (void)enabled;
#endif
  }
  const EtherArm64Stats& ether_arm64_stats() const noexcept { return ether_arm64_stats_; }
  // Drop every translated block of this processor and give the pages of its
  // cache metadata and code arena back to the host. Guest state is untouched;
  // blocks are translated again on demand. Call at a vCPU boundary, as for
  // enable_ether_arm64_resident_reads. Returns the metadata bytes released.
  std::uint64_t trim_ether_arm64_cache() noexcept {
#if defined(MUNDO_X_ETHER_ARM64_BLOCKS)
    if (ether_arm64_cache_ && ether_arm64_cache_->allocated_sets()) {
      const auto bytes = ether_arm64_cache_->metadata_bytes() - sizeof(ether_arm64::Cache);
      ether_arm64_cache_->clear();
      ++ether_arm64_cache_trims_;
      return bytes;
    }
#endif
    return 0;
  }
  std::uint64_t ether_arm64_cache_trims() const noexcept { return ether_arm64_cache_trims_; }
  struct EtherVirtualStats {
    std::uint64_t logical_bytes = 0, cache_metadata_bytes = 0;
    unsigned allocated_sets = 0, translated_block_capacity = 0;
    unsigned cache_metadata_mappings = 0;
    std::uint64_t jit_arena_bytes_used = 0, jit_arena_capacity_bytes = 0, jit_arena_flushes = 0;
    std::uint64_t cache_header_bytes = 0, decoded_block_payload_bytes = 0;
    std::uint64_t decoded_block_payloads = 0;
  };
  EtherVirtualStats ether_arm64_virtual_stats() const noexcept {
#if defined(MUNDO_X_ETHER_ARM64_BLOCKS)
    if (ether_arm64_cache_) {
      const auto sets = ether_arm64_cache_->allocated_sets();
      const auto& arena = ether_arm64_cache_->code_arena();
      return {ether_arm64_cache_->logical_bytes(),
              ether_arm64_cache_->metadata_bytes(),
              sets, ether_arm64::Cache::kSets * ether_arm64::Cache::kWays,
              ether_arm64_cache_->metadata_mappings(), arena.bytes_used(), arena.capacity(), arena.flushes(),
              ether_arm64_cache_->header_bytes(), ether_arm64_cache_->decoded_payload_bytes(),
              ether_arm64_cache_->decoded_payloads()};
    }
#endif
    return {};
  }
  bool ether_arm64_block_candidate() const noexcept;
  unsigned try_ether_arm64_block(unsigned budget, std::unique_lock<std::mutex>* bus = nullptr,
      std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max());
  enum class EtherLoopAccess { Registers, ReadOnlyRam, ResidentRam };
  unsigned ether_arm64_loop_length(EtherLoopAccess access) const noexcept;
  unsigned ether_arm64_resident_block_length(bool& reads_ram) const noexcept;
  unsigned ether_arm64_register_loop_length() const noexcept {
    return ether_arm64_loop_length(EtherLoopAccess::Registers);
  }
  // The owner reserves the vCPU and its native cache from prepare through
  // retirement and joins RAM readers before changing shared guest memory.
  class EtherLoopWork {
   public:
    using Clock = std::chrono::steady_clock;
    struct InstructionView {
      std::uint64_t ip = 0;
      const std::uint8_t* bytes = nullptr;
      unsigned size = 0;
    };
    void run(Clock::time_point deadline = Clock::time_point::max()) noexcept;
    InstructionView instruction_at(unsigned step) const noexcept;
    bool reads_ram() const noexcept {
#if defined(MUNDO_X_ETHER_ARM64_BLOCKS)
      return entry_ && !entry_->block().register_only;
#else
      return false;
#endif
    }
    unsigned ram_reads() const noexcept {
#if defined(MUNDO_X_ETHER_ARM64_BLOCKS)
      return frame_.resident_read_hits + frame_.ram_read_callbacks;
#else
      return 0;
#endif
    }
    bool resident_ram_unavailable() const noexcept {
#if defined(MUNDO_X_ETHER_ARM64_BLOCKS)
      return frame_.resident_ram_unavailable;
#else
      return false;
#endif
    }

   private:
    friend class Cpu;
#if defined(MUNDO_X_ETHER_ARM64_BLOCKS)
    const Cpu* owner_ = nullptr;
    const ether_arm64::Cache::Entry* entry_ = nullptr;
    ether_arm64::Frame frame_{};
    std::uint64_t page_epoch_ = 0, code_version_ = 0;
    unsigned round_limit_ = 0, rounds_ = 0, outcome_ = 0;
#endif
  };
  using EtherRegisterWork = EtherLoopWork;
  bool prepare_ether_arm64_loop(unsigned budget, EtherLoopWork& work, EtherLoopAccess access);
  bool prepare_parallel_ether_arm64_register_block(unsigned budget, EtherLoopWork& work);
  bool prepare_parallel_ether_arm64_resident_block(unsigned budget, EtherLoopWork& work);
  unsigned retire_ether_arm64_loop(EtherLoopWork& work);
  struct EtherSuperposedPaths {
    unsigned workers = 0, evaluated_steps = 0, retired_steps = 0;
    double selected_probability = 0;
    bool taken = false;
  };
  // The owner reserves this vCPU and its translation cache until both workers
  // join. Dispatch invokes each of the two indices once and returns its lane count.
  template<class Dispatch>
  EtherSuperposedPaths try_ether_superposed_paths(unsigned budget, EtherLoopWork::Clock::time_point deadline,
                                                 Dispatch&& dispatch);
  struct EtherJointCompile {
    unsigned workers = 0;
    std::array<unsigned, 2> blocks{}, original_words{}, compiled_words{};
    std::array<std::uint64_t, 2> prefixes{};
  };
  // Profile-guided preparation for warm register chains after the last Jcc.
  // The owner reserves the vCPU and its translations through publication.
  // Dispatch invokes each of the two paths once. Publication preserves the x86 blocks.
  template<class Dispatch>
  EtherJointCompile prepare_ether_joint_add_blocks(unsigned budget, Dispatch&& dispatch);
  enum class EtherBranchMode { Off, Prepare, Live };
  using EtherBranchTask = std::function<void(unsigned)>;
  using EtherBranchDispatch = std::function<unsigned(const EtherBranchTask&)>;
  void configure_ether_branches(EtherBranchMode mode, EtherBranchDispatch dispatch = {}) {
#if defined(MUNDO_X_ETHER_ARM64_BLOCKS)
    ether_branch_mode_ = dispatch ? mode : EtherBranchMode::Off;
    ether_branch_dispatch_ = std::move(dispatch);
#else
    (void)mode;
    (void)dispatch;
#endif
  }
  EtherBranchMode ether_branch_mode() const noexcept {
#if defined(MUNDO_X_ETHER_ARM64_BLOCKS)
    return ether_branch_mode_;
#else
    return EtherBranchMode::Off;
#endif
  }
  bool prepare_ether_arm64_register_loop(unsigned budget, EtherRegisterWork& work) {
    return prepare_ether_arm64_loop(budget, work, EtherLoopAccess::Registers);
  }
  unsigned retire_ether_arm64_register_loop(EtherRegisterWork& work) {
    return retire_ether_arm64_loop(work);
  }
  unsigned try_ether_arm64_register_loop(unsigned budget, std::unique_lock<std::mutex>& bus);
  // Eight physical 80-bit x87 registers. Full x87 tags are stored in
  // physical order (R0..R7); status[13:11] records TOP. No host stack.
  using Extended80 = std::array<std::uint8_t,10>;
  std::array<Extended80,8> x87{};
  std::uint16_t fpu_control=0x037f, fpu_status=0, fpu_tags=0xffff;
  std::uint16_t fpu_opcode=0, fpu_cs=0, fpu_ds=0;
  std::uint64_t fpu_ip=0, fpu_dp=0;
  DescriptorTable gdtr{0, 0}, idtr{0x3ff, 0};
  SystemRegister ldtr{}, tr{};
  MemoryFabric& memory;
  bool a20_enabled = false;
  bool halted = false;
  std::optional<Fault> fault;
  std::uint64_t instructions = 0;
  std::uint64_t wbinvd_retired = 0;
  // Diagnostic counter: one increment per actual IA-32e page-table walk.
  // Used to prove that multi-byte accesses do not repeat the same walk.
  std::uint64_t page_walks = 0;
  std::uint64_t instruction_page_hits = 0;
  std::uint64_t instruction_page_reuses = 0;
  std::uint64_t page_translation_hits = 0;
  std::uint64_t idt_bulk_reads = 0;

  // When CPUs share this fabric, the machine serializes RAM and device access.
  // A caller that changes its bus map must invalidate cached translations.
  void enable_page_translation_cache(bool enabled = true) noexcept {
    page_translation_cache_enabled_ = enabled;
    memory.invalidate_page_tables();
  }

  struct StepTrace {
    std::uint64_t sequence=0, rip_before=0, rip_after=0;
    std::uint16_t cs_before=0, cs_after=0, opcode=0;
    std::uint32_t flags_before=0, flags_after=0;
    std::uint64_t rsp_before=0, rsp_after=0, cr2=0, cr3=0;
    std::uint64_t page_walks_delta=0;
    std::string mode_before,mode_after,outcome;
    std::vector<std::uint8_t> decoded_bytes;
    int delivered_vector=-1;
    std::uint32_t delivered_error=0;
    std::uint64_t delivered_linear=0;
    std::optional<Fault> terminal_fault;
  };
  // Observation only: callback runs AFTER a bounded guest CPU step finishes.
  // When unset, it does not decode extra instructions or allocate trace data.
  std::function<void(const StepTrace&)> step_trace_hook;
  struct IrqTrace {
    std::uint8_t vector=0;
    std::uint16_t cs_before=0,cs_after=0;
    std::uint64_t rip_before=0,rip_after=0;
    std::uint64_t sequence=0;
    bool delivered=false;
  };
  std::function<void(const IrqTrace&)> irq_trace_hook;

  // Narrow observer for guest CPUID. Independent of per-instruction tracing.
  struct CpuidTrace {
    unsigned apic_id, cpl;
    std::uint16_t cs;
    std::uint64_t rip, sequence;
    std::uint32_t leaf, subleaf, eax, ebx, ecx, edx;
  };
  std::function<void(const CpuidTrace&)> cpuid_trace_hook;

  // true: the host BIOS handled INT, with EIP already past the instruction.
  // false: execute the guest IVT handler with a real interrupt stack frame.
  std::function<bool(Cpu&, std::uint8_t)> interrupt_hook;
  // Widths are BYTES (1, 2, or 4). A missing/declined hook is a fault.
  std::function<std::optional<std::uint32_t>(std::uint16_t, unsigned)> in_hook;
  std::function<bool(std::uint16_t, unsigned, std::uint32_t)> out_hook;
  // Scalar firmware calls need the issuing processor's registers and paging.
  std::function<bool(Cpu&, std::uint16_t, unsigned, std::uint32_t)> firmware_out_hook;
  // Ports may bulk-transfer only within an already prepared hardware phase.
  // The limit excludes the element that would cause IRQ, I/O or status changes.
  // A declined transfer must leave the port untouched.
  std::function<unsigned(std::uint16_t,unsigned,bool,unsigned)> pio_batch_limit_hook;
  std::function<bool(std::uint16_t,unsigned,bool,std::uint8_t*,unsigned)> pio_batch_transfer_hook;
  // A device claims individual physical bus bytes, including MMIO above RAM.
  // A claimed but unreadable/unwritable address faults rather than becoming RAM.
  std::function<bool(std::uint64_t)> mmio_claim_hook;
  // False certifies that no byte in this already A20-normalized span is MMIO.
  std::function<bool(std::uint64_t, std::size_t)> mmio_range_claim_hook;
  std::function<std::optional<std::uint8_t>(std::uint64_t)> mmio_read_hook;
  std::function<bool(std::uint64_t, std::uint8_t)> mmio_write_hook;
  // The device must own the full aligned, A20-normalized span.
  // An empty result falls back to byte access without any device side effects.
  // A false write result means the device rejected the transaction.
  std::function<std::optional<std::uint32_t>(std::uint64_t)> mmio_read32_hook;
  std::function<std::optional<bool>(std::uint64_t, std::uint32_t)> mmio_write32_hook;
  std::function<std::optional<std::uint64_t>(std::uint64_t)> mmio_read64_hook;
  std::function<std::optional<bool>(std::uint64_t, std::uint64_t)> mmio_write64_hook;

  explicit Cpu(std::size_t ram_bytes = 2 * 1024 * 1024)
      : Cpu(ram_bytes, MemoryFabric::default_budget(ram_bytes)) {}
  Cpu(std::size_t ram_bytes, std::size_t resident_budget_bytes)
      : owned_memory_(std::make_unique<MemoryFabric>(ram_bytes, resident_budget_bytes)),
        memory(*owned_memory_),
        physical_address_bits_(physical_address_width(ram_bytes)),
        physical_page_mask_((1ULL << physical_address_bits_) - 4096) {
    reserve_execution_state();
  }
  // The owning CPU and its motherboard outlive all CPUs on the same bus.
  explicit Cpu(MemoryFabric& shared_memory)
      : memory(shared_memory),
        physical_address_bits_(physical_address_width(memory.size())),
        physical_page_mask_((1ULL << physical_address_bits_) - 4096) {
    reserve_execution_state();
  }

  void configure_topology(CpuTopology topology, unsigned apic_id) {
    if (!topology.valid() || apic_id >= topology.logical_processors())
      throw std::invalid_argument("Invalid x86 CPU topology or APIC ID");
    topology_ = topology;
    apic_id_ = apic_id;
    apic_base_ = (apic_base_ & ~kApicBsp) | (apic_id_ == 0 ? kApicBsp : 0);
  }
  CpuTopology topology() const noexcept { return topology_; }
  unsigned apic_id() const noexcept { return apic_id_; }
  void use_windows_x64_profile(bool enabled = true) noexcept {
    if (windows_x64_profile_ != enabled) memory.invalidate_page_tables();
    windows_x64_profile_ = enabled;
  }
  bool windows_x64_profile() const noexcept { return windows_x64_profile_; }
  const char* cpuid_vendor() const noexcept {
    return windows_x64_profile_ ? "GenuineIntel" : "MUNDOX PC   ";
  }
  const std::uint64_t* set_shared_clock(const std::uint64_t* cycles) noexcept {
    return std::exchange(shared_clock_, cycles);
  }
  // The platform can refresh its latched time without delivering an IRQ
  // inside the timestamp instruction.
  std::function<void()> before_timestamp_read_hook;
  std::function<void()> after_timestamp_write_hook;
  // The local APIC owns the deadline and its delivery state.
  std::function<std::uint64_t()> tsc_deadline_read_hook;
  std::function<void(std::uint64_t)> tsc_deadline_write_hook;

  // Read the latched guest counter without asking the board to refresh it.
  std::uint64_t sampled_tsc() const noexcept {
    return tsc_offset_ + (shared_clock_ ? *shared_clock_ : clock_cycles()) * kTscTicksPerCycle;
  }

  // Reset architectural state; deliberately preserve loaded RAM and hooks.
  void reset(std::uint16_t cs = 0, std::uint64_t ip = 0x7c00) {
    ether_lazy_flags_.clear();
    ether_flag_scope_depth_ = 0;
    regs.fill(0); xmm={}; mxcsr=0x1f80;
    x87={};fpu_control=0x037f;fpu_status=0;fpu_tags=0xffff;
    fpu_opcode=fpu_cs=fpu_ds=0;fpu_ip=fpu_dp=0;
    segments.fill(0); segments[CS] = cs;
    reset_user_execution_probe();
    eip = ip; eflags = 2; cr0 = 0x10; cr2 = cr3 = cr4 = efer = fs_base = gs_base = 0;
    pae_pdpte_registers_ = {};
    system_call_msrs_ = {};
    platform_msrs_ = {};
    tsc_offset_ = 0;
    idle_clock_steps_ = 0;
    apic_task_priority_ = 0;
    apic_base_ = kLocalApicAddress | kApicEnable | (apic_id_ == 0 ? kApicBsp : 0);
    debug_address_.fill(0);
    dr6_ = 0xffff0ff0;
    dr7_ = 0x400;
    single_step_traps_ = 0;
    diagnostic_exception_deliveries_ = 0;
    diagnostic_last_exception_vector_ = -1;
    cache_.fill(SegmentCache{}); cache_[CS].code = true;
    cache_[CS].selector = cs; cache_[CS].base = std::uint64_t(cs) << 4;
    gdtr = {0, 0}; idtr = {0x3ff, 0};
    ldtr = {}; tr = {};
    x87_ignne_ = false;
    interrupt_shadow_ = false;
    stack_segment_shadow_ = false;
    nmi_blocked_ = false;
    last_rep_batch_bytes_ = 0;
    last_rep_direct_page_copy_bytes_ = 0;
    last_idt_load_.reset();
    near_calls_written_ = near_calls_count_ = 0;
    last_relative_call_return_ip_ = 0;
    last_xmm_copy_end_ip_ = 0;
    last_immediate_rotate_ip_ = UINT64_MAX;
    last_variable_rotate_ip_ = UINT64_MAX;
    last_movntdq_end_ip_ = UINT64_MAX;
    directory_entry_scan_steps_ = 0;
    directory_code_ = {};
    pe_checksum_stats_ = {};
    sha256_loop_stats_ = {};
    mulx_adx_chain_batches_ = mulx_adx_code_checks_ = mulx_adx_code_cache_hits_ = 0;
    mulx_adx_miss_ = {};
    mulx_adx_code_cache_ = {};
    mulx_adx_code_cache_next_ = 0;
    sha256_code_ = {};
    pe_checksum_code_ = {};
    pe_checksum_joint_.reset();
    ci_mulsub32_stats_ = {};
    ci_mulsub32_code_ = {};
    ci_mulsub32_joint_.reset();
    bitmap_zero_scan_steps_ = 0;
    byte_range_scan_steps_ = 0;
    byte_range_scan_neon_bytes_ = 0;
    scan_loop_iterations_ = scan_loop_neon_bytes_ = 0;
    streaming_zero_loop_steps_ = 0;
    streaming_pattern_fill_bytes_ = 0;
    overlapping_rep_copy_bytes_ = 0;
    aligned_fill_loop_steps_ = 0;
    counted_call_loop_.reset();
    affine_ram_rotate_block_.reset();
    idt_bulk_reads = 0;
    ether_arm64_stats_ = {};
    state_vector_interpreter_stats_ = {};
    rejected_register_loop_.reset();
#if defined(MUNDO_X_ETHER_ARM64_BLOCKS)
    if (ether_arm64_cache_) ether_arm64_cache_->clear();
#endif
    a20_enabled = false; halted = false; fault.reset(); instructions = 0; page_walks = 0; wbinvd_retired = 0;
    instruction_page_ = {};
    instruction_page_hits = 0;
    instruction_page_reuses = 0;
    page_translation_hits = 0;
    memory.invalidate_page_tables();
    transaction_ = false; clear_write_journal(); decoded_.clear();
  }
  // INIT/SIPI with a board-owned clock reinitialize execution state while
  // retaining the local timestamp offset and IA32_TSC_AUX. Preserve the
  // offset directly: sampling/rebasing would advance the shared board clock.
  // APIC state, including its timer mode/deadline, remains the board's job.
  void reset_preserving_timestamp_state(std::uint16_t cs, std::uint64_t ip) {
    const auto offset = tsc_offset_;
    const auto aux = platform_msrs_.tsc_aux;
    reset(cs, ip);
    tsc_offset_ = offset;
    platform_msrs_.tsc_aux = aux;
  }
  // This CPU asserts FERR# as soon as the unmasked condition is pending.
  // An asserted IGNNE# allows a waiting instruction to execute while the
  // existing error remains visible to the external circuit.
  bool x87_ferr_asserted() const noexcept {
    return !(cr0 & 0x20U) && (fpu_status & 0x0080U);
  }
  void set_x87_ignne(bool active) noexcept { x87_ignne_ = active; }
  // CR8 and local APIC MMIO share this architectural task-priority byte.
  std::uint8_t apic_task_priority() const noexcept { return apic_task_priority_; }
  void set_apic_task_priority(std::uint8_t value) noexcept { apic_task_priority_ = value; }
  bool apic_global_enabled() const noexcept { return (apic_base_ & kApicEnable) != 0; }
  // Read-only diagnostics must not materialize flags or advance the board clock.
  std::uint64_t sampled_apic_base() const noexcept { return apic_base_; }
  bool local_apic_present() const noexcept { return local_apic_present_; }
  void set_local_apic_present(bool present) noexcept { local_apic_present_ = present; }
  // A live motherboard spends a cycle even while waiting for an interrupt.
  void advance_idle_clock(unsigned cycles=1) noexcept { idle_clock_steps_+=cycles; }
  std::uint64_t clock_cycles() const noexcept { return instructions + idle_clock_steps_; }
  static constexpr std::uint64_t kTscTicksPerCycle = 64;
  const std::vector<std::uint8_t>& last_decoded_bytes() const noexcept { return decoded_; }
  std::uint64_t single_step_traps() const noexcept { return single_step_traps_; }
  // Consult immediately after an executed scalar step. Ordinary NOP is not a yield hint.
  bool last_step_was_pause() const noexcept {
    return decoded_.size() == 2 && decoded_[0] == 0xf3 && decoded_[1] == 0x90;
  }
  unsigned last_rep_batch_bytes() const noexcept { return last_rep_batch_bytes_; }
  unsigned last_rep_direct_page_copy_bytes() const noexcept { return last_rep_direct_page_copy_bytes_; }
  bool rep_batch_candidate() const noexcept {
    return repeat_ && start_ip_ == eip && start_cs_ == segments[CS] &&
           ((opcode_&0xfeU)==0xa4||(opcode_&0xfeU)==0xaa||
            (pio_batch_limit_hook&&pio_batch_transfer_hook&&opcode_>=0x6c&&opcode_<=0x6f)) &&
           decoded_.size() >= 2;
  }
  bool scan_loop_batch_candidate() const noexcept {
    if (!page_translation_cache_enabled_ || (opcode_ != 0x75 && opcode_ != 0x72) || !ip_written_ ||
        start_cs_ != segments[CS] || decoded_.size() != 2 || decoded_[0] != opcode_) return false;
    if (opcode_ == 0x72) {
      if (cursor_ <= eip || start_ip_ != cursor_ - 2 || !is_long_mode()) return false;
      const auto length = cursor_ - eip;
      return (decoded_[1] == 0xd9 && length == kBitmapZeroScanBytes) ||
             (decoded_[1] == 0xee && length == kByteRangeScanBytes);
    }
    const auto long_mode = is_long_mode();
    if (!long_mode && ((cr0 & 0x80000001U) != 1 || (efer & 0x400U) || !cache_[CS].big))
      return false;
    const auto length = long_mode ? (decoded_[1] == 0xcf ? kDirectoryEntryScanBytes : 22U) : 17U;
    return decoded_[1] == 0x100U - length && start_ip_ == eip + length - 2 && cursor_ == eip + length;
  }
  unsigned try_scan_loop_batch(unsigned budget);
  std::uint64_t scan_loop_iterations() const noexcept { return scan_loop_iterations_; }
  std::uint64_t scan_loop_neon_bytes() const noexcept { return scan_loop_neon_bytes_; }
  std::uint64_t directory_entry_scan_steps() const noexcept { return directory_entry_scan_steps_; }
  std::uint64_t bitmap_zero_scan_steps() const noexcept { return bitmap_zero_scan_steps_; }
  std::uint64_t byte_range_scan_steps() const noexcept { return byte_range_scan_steps_; }
  std::uint64_t byte_range_scan_neon_bytes() const noexcept { return byte_range_scan_neon_bytes_; }
  // The machine must bound this budget by the next device observation. Zero
  // means call step() for the original fault/IO behavior and diagnostics.
  unsigned try_rep_batch(unsigned budget);
  bool shift_loop_batch_candidate() const noexcept {
    return opcode_ == 0xe2 && ip_written_ && start_cs_ == segments[CS] &&
           decoded_.size() == 2 && decoded_[0] == 0xe2 && decoded_[1] == 0xfa &&
           eip <= 0xfffa && start_ip_ == eip + 4 && cursor_ == eip + 6 && code_mask() == 0xffff;
  }
  // Keep device observations on their original guest instruction boundaries.
  // Returns only complete shift/rotate/LOOP iterations within the granted budget.
  unsigned try_shift_loop_batch(unsigned step_budget);
  bool zero_loop_batch_candidate() const noexcept {
    if (streaming_fill_loop_candidate() || aligned_fill_loop_candidate()) return true;
    return opcode_ == 0x75 && ip_written_ && start_cs_ == segments[CS] &&
           decoded_.size() == 2 && decoded_[0] == 0x75 && decoded_[1] == 0xf7 &&
           eip <= UINT32_MAX - 8 && start_ip_ == eip + 7 && cursor_ == eip + 9 &&
           !is_real_mode() && !(efer & 0x400U) && cache_[CS].big;
  }
  unsigned try_zero_loop_batch(unsigned step_budget);
  std::uint64_t streaming_zero_loop_steps() const noexcept { return streaming_zero_loop_steps_; }
  std::uint64_t streaming_pattern_fill_bytes() const noexcept { return streaming_pattern_fill_bytes_; }
  std::uint64_t overlapping_rep_copy_bytes() const noexcept { return overlapping_rep_copy_bytes_; }
  std::uint64_t aligned_fill_loop_steps() const noexcept { return aligned_fill_loop_steps_; }
  bool forward_copy_loop_batch_candidate() const noexcept {
    return opcode_ == 0x7f && ip_written_ && start_cs_ == segments[CS] &&
           decoded_.size() == 2 && decoded_[0] == 0x7f && decoded_[1] == 0xf4 &&
           eip <= UINT32_MAX - 11 && start_ip_ == eip + 10 && cursor_ == eip + 12 &&
           (cr0 & 0x80000001U) == 1 && !(efer & 0x400U) && cache_[CS].big;
  }
  unsigned try_forward_copy_loop_batch(unsigned step_budget);
  bool movntdq_store_batch_candidate() const noexcept {
    const bool adjacent = opcode_ == 0x0fe7 && cursor_ == eip;
    const bool after_arithmetic = (opcode_ == 0x03 || opcode_ == 0xff) &&
        last_movntdq_end_ip_ == start_ip_ && !ip_written_ && cursor_ == eip;
    // The observed streaming fill returns to its first store with JNZ -47.
    const bool backedge = opcode_ == 0x75 && ip_written_ && last_movntdq_end_ip_ == start_ip_ &&
        decoded_.size() == 2 && decoded_[1] == 0xd1 && cursor_ > eip && cursor_ - eip == 47;
    return (adjacent || after_arithmetic || backedge) && page_translation_cache_enabled_ &&
        is_long_mode() && start_cs_ == segments[CS];
  }
  unsigned try_movntdq_store_batch(unsigned budget);
  bool rotate_xor_loop_batch_candidate() const noexcept {
    return opcode_ == 0x75 && ip_written_ && start_cs_ == segments[CS] &&
        cursor_ > eip && cursor_ - eip >= 12 && cursor_ - eip <= 17 &&
        start_ip_ == cursor_ - 2 && decoded_.size() == 2 && cursor_ - eip == 0x100U - decoded_[1] &&
        eip <= last_immediate_rotate_ip_ && last_immediate_rotate_ip_ < start_ip_ && is_long_mode();
  }
  bool affine_ram_rotate_loop_candidate() const noexcept {
    return opcode_ == 0x75 && ip_written_ && start_cs_ == segments[CS] &&
        cursor_ > eip && cursor_ - eip >= 13 && cursor_ - eip <= ether_arm64::Block::kMaxBytes &&
        start_ip_ == cursor_ - 2 && decoded_.size() == 2 && cursor_ - eip == 0x100U - decoded_[1] &&
        eip <= last_variable_rotate_ip_ && last_variable_rotate_ip_ < start_ip_ && is_long_mode();
  }
  std::uint64_t try_affine_ram_rotate_loop(std::uint64_t step_budget);
  bool wide_multiply_loop_batch_candidate() const noexcept {
    return opcode_ == 0x75 && ip_written_ && start_cs_ == segments[CS] &&
        cursor_ > eip && cursor_ - eip == kWideMultiplyLoopBytes &&
        start_ip_ == cursor_ - 2 && decoded_.size() == 2 && decoded_[1] == 0xe1 &&
        (regs[R9] >> 63) && is_long_mode();
  }
  struct PeChecksumStats {
    std::uint64_t attempts=0, hits=0, steps=0, bytes=0, neon_bytes=0, iterations=0;
    std::uint64_t direct_bytes=0, copied_bytes=0, pages=0, host_ns=0;
    std::uint64_t state_rejects=0, signature_rejects=0, memory_rejects=0;
    std::uint64_t joint_transforms=0, joint_bytes=0, joint_neon_bytes=0, joint_rejects=0, joint_host_ns=0;
    std::uint64_t joint_spans=0;
    unsigned joint_active_qubits=0, joint_state_bytes=0, joint_max_spans=0;
    unsigned max_batch_bytes=0;
  };
  const PeChecksumStats& pe_checksum_stats() const noexcept { return pe_checksum_stats_; }
  bool pe_checksum_loop_batch_candidate() const noexcept {
    return is_long_mode() && opcode_==0x72 && ip_written_ && start_cs_==segments[CS] &&
        cursor_>eip && cursor_-eip==sizeof(pe_checksum::signature) &&
        start_ip_==cursor_-2 && decoded_.size()==2 && decoded_[0]==0x72 && decoded_[1]==0xc9;
  }
  unsigned try_pe_checksum_loop_batch(unsigned budget,
      EtherLoopWork::Clock::time_point deadline = EtherLoopWork::Clock::time_point::max());
  enum class RamProbeReject : unsigned {
    PageBoundary, Alignment, PageAccessedBitClear, TranslationUnavailable, OutsideRam,
    Mmio, UnknownMmioRange, MappedWindow, QuantumBytes, PageNotPresent, PageProtection,
    ReservedPte, GuestTrap, BackendException, Count
  };
  static constexpr std::array<const char*,unsigned(RamProbeReject::Count)> ram_reject_names{
    "page_boundary","alignment","accessed_bit_clear","translation_unavailable","outside_ram",
    "mmio","unknown_mmio_range","mapped_window","quantum_bytes","page_not_present",
    "page_protection","reserved_pte","guest_trap","backend_exception"
  };
  struct Sha256RejectSample {
    const char* operand = nullptr;
    RamProbeReject reason = RamProbeReject::BackendException;
    std::uint64_t rip = 0, linear = 0;
  };
  struct Sha256LoopStats {
    std::uint64_t attempts = 0, batches = 0, blocks = 0, steps = 0, arm_sha2_blocks = 0;
    std::uint64_t signature_rejects = 0, memory_rejects = 0, host_ns = 0;
    std::uint64_t deadline_rejects = 0, cross_page_blocks = 0;
    std::array<std::uint64_t,ram_reject_names.size()> memory_reject_counts{};
    Sha256RejectSample first_memory_reject{};
  };
  const Sha256LoopStats& sha256_loop_stats() const noexcept { return sha256_loop_stats_; }
  bool sha256_loop_batch_candidate() const noexcept {
    return opcode_ == 0x0f85 && ip_written_ && start_cs_ == segments[CS] && cursor_ > eip &&
           cursor_ - eip == sha256_loop::code_size && decoded_.size() == sha256_loop::backedge.size() &&
           start_ip_ == cursor_ - decoded_.size() &&
           std::equal(decoded_.begin(), decoded_.end(), sha256_loop::backedge.begin()) &&
           is_long_mode() && !step_trace_hook && !irq_trace_hook;
  }
  unsigned try_sha256_loop_batch(unsigned budget, EtherLoopWork::Clock::time_point deadline);
  static constexpr unsigned kMulxAdxChainSteps = 20;
  bool mulx_adx_chain_candidate() const noexcept {
    static constexpr std::array<std::uint8_t,5> head{0xc4,0xe2,0xfb,0xf6,0x19};
    return opcode_==0xc4 && mulx_adx_chains_enabled_ && decoded_.size()==head.size() &&
        std::equal(decoded_.begin(),decoded_.end(),head.begin()) && cursor_==eip &&
        start_cs_==segments[CS] && !ip_written_ && is_long_mode();
  }
  void enable_mulx_adx_chains(bool enabled=true) noexcept { mulx_adx_chains_enabled_=enabled; }
  // A/B control for structural-code reuse only. Guest data is always read anew.
  void enable_mulx_adx_code_cache(bool enabled=true) noexcept { mulx_adx_code_cache_enabled_=enabled; }
  std::uint64_t mulx_adx_chain_batches() const noexcept { return mulx_adx_chain_batches_; }
  std::uint64_t mulx_adx_code_checks() const noexcept { return mulx_adx_code_checks_; }
  std::uint64_t mulx_adx_code_cache_hits() const noexcept { return mulx_adx_code_cache_hits_; }
  unsigned try_mulx_adx_chain(unsigned budget);
  // ci!SymCryptFdefRawDivMod limb loop through InfiniteCore's joint register.
  // Dispatched unless MUNDO_X_CI_MULSUB32_HOOK=0 or a host disables it.
  struct CiMulSub32Stats {
    enum class Reject : unsigned {
      Budget, CpuState, OperandRange, CounterShort, PageEdge, Memory, Alias, PageTables, Joint, Count
    };
    static constexpr std::array<const char*, unsigned(Reject::Count)> reject_names{
      "budget","cpu_state","operand_range","counter_short","page_edge","memory","alias",
      "page_tables","joint"};
    // foreign_loops and code_unreadable are not attempts: the bytes at RIP
    // were another loop, or could not be read as ordinary executable RAM.
    std::uint64_t foreign_loops = 0, code_unreadable = 0;
    std::uint64_t attempts = 0, hits = 0, steps = 0, limbs = 0;
    std::array<std::uint64_t, unsigned(Reject::Count)> rejects{};
    std::array<std::uint64_t, unsigned(RamProbeReject::Count)> memory_reasons{};
    unsigned max_limbs = 0;
    // Largest grant that was still too small for two limbs (32 guest steps).
    unsigned largest_rejected_budget = 0;
    mundo_x::crypto_detail::CryptoStats joint;
    std::uint64_t misses() const noexcept { return attempts - hits; }
    CiMulSub32Stats& operator+=(const CiMulSub32Stats& other) noexcept {
      foreign_loops += other.foreign_loops; code_unreadable += other.code_unreadable;
      attempts += other.attempts; hits += other.hits; steps += other.steps; limbs += other.limbs;
      for (unsigned i = 0; i < rejects.size(); ++i) rejects[i] += other.rejects[i];
      for (unsigned i = 0; i < memory_reasons.size(); ++i) memory_reasons[i] += other.memory_reasons[i];
      max_limbs = std::max(max_limbs, other.max_limbs);
      largest_rejected_budget = std::max(largest_rejected_budget, other.largest_rejected_budget);
      joint.ops += other.joint.ops; joint.limbs += other.joint.limbs; joint.tiles += other.joint.tiles;
      joint.host_ns += other.joint.host_ns; joint.rejects += other.joint.rejects;
      joint.active_qubits = std::max(joint.active_qubits, other.joint.active_qubits);
      return *this;
    }
  };
  const CiMulSub32Stats& ci_mulsub32_stats() const noexcept { return ci_mulsub32_stats_; }
  // Cheap shape only: a taken 2-byte JNE whose target is 51 bytes back.
  bool ci_mulsub32_loop_shape() const noexcept {
    return opcode_ == 0x75 && ip_written_ && start_cs_ == segments[CS] && cursor_ > eip &&
        cursor_ - eip == 51 && start_ip_ == cursor_ - 2 && decoded_.size() == 2 &&
        decoded_[1] == 0xcd && is_long_mode();
  }
  unsigned try_ci_mulsub32_loop_batch(unsigned budget);
  static constexpr bool kCiMulSub32HookCompiled = MUNDO_X_CI_MULSUB32_HOOK != 0;
  void enable_ci_mulsub32_hook(bool enabled = true) noexcept { ci_mulsub32_hook_enabled_ = enabled; }
  bool ci_mulsub32_hook_enabled() const noexcept { return ci_mulsub32_hook_enabled_; }
  // What dispatchers ask. False in a default build, so nothing else changes.
  bool ci_mulsub32_loop_candidate() const noexcept {
    return ci_mulsub32_hook_enabled_ && ci_mulsub32_loop_shape();
  }
  bool counter_loop_batch_candidate() const noexcept {
    return ci_mulsub32_loop_candidate() || generic_counter_loop_batch_candidate();
  }
  bool generic_counter_loop_batch_candidate() const noexcept {
    if (!ip_written_ || start_cs_ != segments[CS] || cursor_ <= eip) return false;
    const unsigned branch_bytes = opcode_ == 0x75 ? 2 : opcode_ == 0x0f85 ? 6 : 0;
    if (!branch_bytes || decoded_.size() != branch_bytes || start_ip_ != cursor_ - branch_bytes)
      return false;
    const auto length = cursor_ - eip;
    if (length >= 12 && length <= 17 && rotate_xor_loop_batch_candidate()) return true;
    if (length >= 17) {
      if (!is_long_mode()) return false;
      if (sse_copy_loop_tail(length, branch_bytes) ||
          (length == kWideMultiplyLoopBytes && wide_multiply_loop_batch_candidate())) return true;
      if (length > ether_arm64::Block::kMaxBytes ||
          last_relative_call_return_ip_ <= eip || last_relative_call_return_ip_ >= start_ip_) return false;
      const auto counter_bytes = start_ip_ - last_relative_call_return_ip_;
      return counter_bytes >= 3 && counter_bytes <= 7;
    }
    if (branch_bytes != 2 || decoded_[0] != 0x75 || length != 0x100U - decoded_[1]) return false;
    const bool supported_length = (length >= 3 && length <= 7) ||
        ((length == 9 || length == 10) && is_long_mode());
    return supported_length && eip <= code_mask() - length;
  }
  // The machine supplies a budget up to the next device observation.
  // The returned count is the number of equivalent x86 instructions retired.
  std::uint64_t try_counter_loop_batch(std::uint64_t step_budget);
  static constexpr unsigned kMaxDecodedRegisterBatchSteps = 32'768;
  struct StateVectorInterpreterStats {
    std::uint64_t steps = 0, projected_steps = 0;
    std::uint64_t blocks = 0, decoded_steps = 0, bitwise_projected_steps = 0;
    unsigned largest_decoded_batch_steps = 0;
    void add(const StateVectorInterpreterStats& other) noexcept {
      steps += other.steps;
      projected_steps += other.projected_steps;
      blocks += other.blocks;
      decoded_steps += other.decoded_steps;
      bitwise_projected_steps += other.bitwise_projected_steps;
      largest_decoded_batch_steps = std::max(largest_decoded_batch_steps, other.largest_decoded_batch_steps);
    }
  };
  const StateVectorInterpreterStats& state_vector_interpreter_stats() const noexcept {
    return state_vector_interpreter_stats_;
  }
  bool state_vector_batch_candidate() const noexcept {
    if (rejected_register_loop_ && rejected_register_loop_->rip == eip &&
        rejected_register_loop_->cr3 == cr3 && rejected_register_loop_->cs == segments[CS] &&
        instructions - rejected_register_loop_->steps < 256) return false;
    return ip_written_ && start_cs_ == segments[CS] && eip < start_ip_ &&
        start_ip_ < cursor_ && cursor_ - eip <= ether_arm64::Block::kMaxBytes &&
        ((opcode_ & 0xfff0U) == 0x70 || (opcode_ & 0xfff0U) == 0x0f80 ||
         opcode_ == 0xeb || opcode_ == 0xe9);
  }
  // Use the same ownership as step() and stop at the caller's device boundary.
  unsigned try_state_vector_batch(unsigned budget, EtherLoopWork::Clock::time_point deadline =
      EtherLoopWork::Clock::time_point::max());
  unsigned try_register_projection(unsigned budget, EtherLoopWork::Clock::time_point deadline =
      EtherLoopWork::Clock::time_point::max());
  std::uint16_t reg16(unsigned r) const { check_register(r); return std::uint16_t(regs[r]); }
  void set_reg16(unsigned r, std::uint16_t value) {
    check_register(r); regs[r] = (regs[r] & ~std::uint64_t{0xffff}) | value;
  }
  std::uint8_t reg8(unsigned r) const {
    if (r >= 8) throw std::out_of_range("legacy byte register index");
    return std::uint8_t(regs[r & 3U] >> (r < 4 ? 0 : 8));
  }
  void set_reg8(unsigned r, std::uint8_t value) {
    if (r >= 8) throw std::out_of_range("legacy byte register index");
    const unsigned shift = r < 4 ? 0 : 8;
    auto& target = regs[r & 3U];
    target = (target & ~(std::uint64_t{0xff} << shift)) | (std::uint64_t(value) << shift);
  }
  bool is_long_mode() const { return (efer & 0x400) && cache_[CS].long_code; }
  bool is_real_mode() const { return !(cr0 & 1); }
  std::uint32_t real_mode_segment_address(unsigned segment, std::uint16_t offset) const {
    return std::uint32_t(segment_linear(segment, offset, 1, Access::Read));
  }
  void load_real_data_segment(unsigned segment, std::uint16_t selector) {
    if (!is_real_mode() || segment >= segments.size() || segment == CS)
      fail("BIOS data segment requires real mode", FaultCode::InvalidInstruction);
    reload_real_segment(segment, selector);
  }
  unsigned cpl() const {
    return is_real_mode() || cache_[CS].inherited_from_real_mode
        ? 0U : unsigned(segments[CS] & 3U);
  }
  const char* mode_name() const {
    if (is_real_mode()) return cache_[CS].big ? "real32" : "real16";
    if (is_long_mode()) return "long64";
    if (efer & 0x400) return cache_[CS].big ? "compat32" : "compat16";
    return cache_[CS].big ? "protected32" : "protected16";
  }
  bool flag(std::uint32_t bit) const {
    if (ether_lazy_flags_.pending() & bit) materialize_ether_flags(bit);
    return (eflags & bit) != 0;
  }
  void set_flag(std::uint32_t bit, bool value) {
    // Keep the interpreter/eager return path free of telemetry stores when
    // there is no pending producer to supersede.
    if (ether_lazy_flags_.pending() & bit)
      ether_arm64_stats_.lazy_flags_overwritten += ether_lazy_flags_.discard(bit);
    if (value) eflags |= bit; else eflags &= ~bit;
    eflags |= 2;
  }
  [[noreturn]] void fail(const std::string& reason,
                         FaultCode code = FaultCode::HostError, std::uint32_t error = 0) const {
    Trap trap{code, reason};
    trap.error = error;
    throw trap;
  }

  // Physical BUS accesses: A20 masking applies. Direct memory[] access is for
  // host image loading and bypasses CPU bus semantics and the write journal.
  bool try_read_ram_block(std::uint64_t address, std::uint8_t* data, unsigned bytes) const {
    if (!bulk_ram_range(address, bytes)) return false;
    memory.read_block(bus_address(address), data, bytes);
    return true;
  }
  // Read from an already quiescent snapshot. The range-claim predicate is a
  // pure address-map query; no device read/write hooks are ever invoked.
  // A machine with an unverified MMIO map is rejected conservatively.
  DiagnosticReadStatus diagnostic_read_physical(std::uint64_t address,
      std::uint8_t* data, std::size_t bytes) const noexcept {
    if (bytes > kDiagnosticReadMaxBytes || (bytes && !data) ||
        (bytes && address > UINT64_MAX - (bytes - 1))) return DiagnosticReadStatus::InvalidRange;
    if (!bytes) return address <= memory.size() ? DiagnosticReadStatus::Ok : DiagnosticReadStatus::InvalidRange;
    const auto bus = bus_address(address);
    if (bus >= memory.size() || bytes > memory.size() - bus ||
        bus_address(address + bytes - 1) != bus + bytes - 1) return DiagnosticReadStatus::InvalidRange;
    if (mmio_claim_hook) {
      try {
        if (!mmio_range_claim_hook || mmio_range_claim_hook(bus, bytes))
          return DiagnosticReadStatus::DeviceOrUnverified;
      } catch (...) { return DiagnosticReadStatus::DeviceOrUnverified; }
    }
    try { return memory.diagnostic_peek_ram_block(bus, data, bytes); }
    catch (...) { return DiagnosticReadStatus::DecodeFailed; }
  }
  unsigned diagnostic_physical_address_bits() const noexcept { return physical_address_bits_; }
  std::uint64_t diagnostic_lstar() const noexcept { return system_call_msrs_.lstar; }
  std::uint64_t diagnostic_exception_deliveries() const noexcept { return diagnostic_exception_deliveries_; }
  int diagnostic_last_exception_vector() const noexcept { return diagnostic_last_exception_vector_; }

  // Firmware services can validate an EFI buffer without raising a guest fault or setting PTE bits.
  // An entry to ring 3 only arms the probe. Its identity is read under
  // the guest bus for the first instruction or batch that actually retires.
  struct UserExecution {
    unsigned identity = 0;
    std::uint64_t cr3 = 0, step = 0;
  };
  using UserExecutionProbe = unsigned (*)(Cpu&) noexcept;
  const UserExecution& user_execution() const noexcept { return user_execution_; }
  void configure_user_execution_probe(UserExecutionProbe probe, const std::atomic<bool>* enabled) noexcept {
    user_execution_probe_ = probe;
    user_probe_enabled_ = enabled;
    reset_user_execution_probe();
  }
  void refresh_user_execution_probe() noexcept {
    if (probe_user_retirement_ || user_execution_.identity || !is_long_mode() || cpl() != 3) return;
    if (last_user_probe_cr3_ == cr3 && instructions - last_user_probe_step_ < 4096) return;
    prepare_user_execution_probe();
  }
  void prepare_user_execution_probe() noexcept {
    const bool eligible = !user_execution_.identity && user_execution_probe_ && is_long_mode() &&
                          cpl() == 3 && !halted && !fault;
    probe_user_retirement_ = eligible && user_probe_enabled_->load(std::memory_order_acquire);
    await_user_probe_gate_ = eligible && !probe_user_retirement_;
  }
  // An AP can enter user mode before the BSP exits firmware. Admit an
  // already-running context only at the start of an actual bus-owned grant.
  // An off-bus frame prepared before the handoff cannot attest earlier work.
  void admit_user_execution_probe() noexcept {
    if (await_user_probe_gate_ && user_probe_enabled_->load(std::memory_order_acquire)) {
      probe_user_retirement_ = is_long_mode() && cpl() == 3;
      await_user_probe_gate_ = false;
    }
  }
  void disable_user_execution_probe() noexcept {
    user_execution_probe_ = nullptr;
    user_probe_enabled_ = nullptr;
    probe_user_retirement_ = await_user_probe_gate_ = false;
  }
  std::optional<std::uint64_t> firmware_ram_page(std::uint64_t linear, unsigned bytes, bool write) {
    if (!bytes || bytes > 4096 - (linear & 0xfffU)) return std::nullopt;
    try {
      const auto address = translate<true>(linear, write ? Access::Write : Access::Read);
      if (address == UINT64_MAX || !bulk_ram_range(address, bytes)) return std::nullopt;
      return bus_address(address);
    } catch (const Trap&) {
      return std::nullopt;
    }
  }
  bool try_write_ram_block(std::uint64_t address, const std::uint8_t* data, unsigned bytes) {
    if (!bulk_ram_range(address, bytes)) return false;
    const auto physical = bus_address(address);
    if (transaction_) {
      // Capture the original RAM and commit the store in one backing pass.
      const auto position = block_journal_bytes_.size();
      block_journal_bytes_.resize(position + bytes);
      block_journal_.push_back({physical, journal_.size(), position, 0});
      memory.write_ram_block_with_previous(physical, data, block_journal_bytes_.data() + position, bytes);
      block_journal_.back().count = bytes;
      return true;
    }
    memory.write_block(physical, data, bytes);
    return true;
  }
  std::size_t reference_committed_media(std::uint64_t address, std::uint64_t offset,
                                        const std::uint8_t* data, unsigned bytes) {
    if (transaction_ || !bulk_ram_range(address, bytes)) return 0;
    return memory.reference_media_transfer(bus_address(address), offset, data, bytes);
  }
  std::uint8_t read8(std::uint64_t address) const {
    const auto bus=bus_address(address);
    if (mmio_claim_hook && mmio_claim_hook(bus)) {
      const BootScalarTiming::Scope sample(boot_scalar_timing_, BootTimePart::GuestIo);
      if (mmio_read_hook) {
        const auto byte=mmio_read_hook(bus);
        if (byte) return *byte;
      }
      fail_unsupported_mmio(bus, 1, false);
    }
    return memory[physical_index(address)];
  }
  std::uint16_t read16(std::uint64_t address) const { return std::uint16_t(read_physical(address, 2)); }
  std::uint32_t read32(std::uint64_t address) const { return std::uint32_t(read_physical(address, 4)); }
  std::uint64_t read64(std::uint64_t address) const { return read_physical(address, 8); }
  void write8(std::uint64_t address, std::uint8_t value) {
    const auto bus=bus_address(address);
    if (mmio_claim_hook && mmio_claim_hook(bus)) {
      const BootScalarTiming::Scope sample(boot_scalar_timing_, BootTimePart::GuestIo);
      if (!mmio_write_hook || !mmio_write_hook(bus,value))
        fail_unsupported_mmio(bus, 1, true);
      return; // device-side MMIO writes cannot be reversed by RAM journaling
    }
    const auto index = physical_index(address);
    if (memory.compact_writes_enabled() && bulk_ram_range(address, 1)) {
      write_ram_word(index, 1, value);
      return;
    }
    memory.prepare_write(index, 1);
    if (transaction_) journal_.push_back({index, {memory.read_byte(index)}, 1});
    memory.write_byte(index, value);
  }
  void write16(std::uint64_t address, std::uint16_t value) { write_physical(address, 2, value); }
  void write32(std::uint64_t address, std::uint32_t value) { write_physical(address, 4, value); }
  void write64(std::uint64_t address, std::uint64_t value) { write_physical(address, 8, value); }
  std::uint32_t linear(std::uint16_t segment, std::uint32_t offset,
                       unsigned bytes = 1) const {
    if (bytes == 0 || std::uint64_t(offset) + bytes > 0x10000ULL)
      fail("real-mode segment limit (64 KiB) exceeded", FaultCode::SegmentLimit);
    return (std::uint32_t(segment) << 4U) + offset;
  }

  StepResult step() {
    // Interpreter reads include PUSHF/LAHF, exceptions and helpers that take
    // an entire flags image. Never expose a native descriptor to that path.
    materialize_ether_flags();
    if (fault) return StepResult::Faulted;
    if (halted) return StepResult::Halted;
    failed_idt_count_ = 0;
    struct FinishBulkWrites {
      MemoryFabric& memory;
      ~FinishBulkWrites() noexcept { memory.finish_bulk_writes(); }
    } bulk_writes{memory};
    const auto memory_writes = memory.pin_writes();
    auto before = snapshot(false);
    admit_user_execution_probe();
    // SYSCALL and software interrupts may leave ring 3 in this same
    // instruction. Keep its source identity local until the transaction commits.
    const bool probing_user = probe_user_retirement_ && is_long_mode() && cpl() == 3;
    const auto source_user_identity = probing_user ? user_execution_probe_(*this) : 0U;
    const bool was_shadowed=interrupt_shadow_;
    interrupt_shadow_=false;
    stack_segment_shadow_ = false;
    const auto trace_mode_before=step_trace_hook?std::string(mode_name()):std::string{};
    const auto trace_walks_before=page_walks;
    int delivered_vector=-1;
    std::uint32_t delivered_error=0;
    std::uint64_t delivered_linear=0;
    bool waiting_for_x87=false;
    bool single_step_debug=false;
    auto publish_trace=[&]() noexcept {
      if(!step_trace_hook)return;
      try {
        StepTrace record;
        record.sequence=instructions;
        record.rip_before=before.eip;record.rip_after=eip;
        record.cs_before=before.segments[CS];record.cs_after=segments[CS];
        record.opcode=opcode_;record.flags_before=before.eflags;record.flags_after=eflags;
        record.rsp_before=before.regs[ESP];record.rsp_after=regs[ESP];
        record.cr2=cr2;record.cr3=cr3;
        record.page_walks_delta=page_walks-trace_walks_before;
        record.mode_before=trace_mode_before;record.mode_after=mode_name();
        record.outcome=fault?"fault":delivered_vector>=0?"exception-delivered":
                       waiting_for_x87?"waiting-for-x87":halted?"halted":"executed";
        record.decoded_bytes=decoded_;
        record.delivered_vector=delivered_vector;
        record.delivered_error=delivered_error;
        record.delivered_linear=delivered_linear;
        record.terminal_fault=fault;
        step_trace_hook(record);
      }catch(...){
        // Instrumentation is never allowed to mutate or fail the guest step.
      }
    };
    struct TraceGuard {
      decltype(publish_trace)& callback;
      ~TraceGuard() noexcept {callback();}
    } trace_guard{publish_trace};
    start_ip_ = eip; start_cs_ = segments[CS]; cursor_ = eip;
    instruction_bytes_.valid = false;
    decoded_.clear(); clear_write_journal(); opcode_ = 0;
    operand_override_ = address_override_ = lock_prefix_ = false; rex_ = 0;
    op32_ = is_long_mode() || cache_[CS].big;
    addr32_ = op32_; repeat_ = 0; override_ = -1;
    ip_written_ = false; transaction_ = true;
    pending_simd_flags_=0;
    pending_io_debug_=0;
    try {
      if (!is_real_mode() && cpl() != 0 && cpl() != 3)
        fail("only CPL0/CPL3 are modeled", FaultCode::UnsupportedState);
      if (eflags & 0x20000U)
        fail("virtual-8086 state is not implemented", FaultCode::UnsupportedState);
      std::uint8_t op;
      for (;;) {
        op = fetch8();
        if (is_long_mode() && op >= 0x40 && op <= 0x4f) { rex_ = op; continue; }
        if (op == 0x66) { operand_override_ = true; rex_ = 0; continue; }
        if (op == 0x67) { address_override_ = true; rex_ = 0; continue; }
        if (op == 0xf2 || op == 0xf3) { repeat_ = op; rex_ = 0; continue; }
        if (op == 0x26) { override_ = ES; rex_ = 0; continue; }
        if (op == 0x2e) { override_ = CS; rex_ = 0; continue; }
        if (op == 0x36) { override_ = SS; rex_ = 0; continue; }
        if (op == 0x3e) { override_ = DS; rex_ = 0; continue; }
        if (op == 0x64) { override_ = FS; rex_ = 0; continue; }
        if (op == 0x65) { override_ = GS; rex_ = 0; continue; }
        opcode_ = op;
        if (op == 0xf0) {
          if (lock_prefix_) fail("duplicate LOCK prefix", FaultCode::InvalidInstruction);
          lock_prefix_=true;rex_=0;continue;
        }
        break;
      }
      op32_ = (is_long_mode() || cache_[CS].big) != operand_override_;
      addr32_ = is_long_mode() ? address_override_
          : (cache_[CS].big != address_override_);
      if (!preserves_floating_state(op)) before.floating.emplace(snapshot_floating());
      execute(op);
      if (fault) fail(fault->reason, fault->code);
      if ((before.eflags | eflags) & TF) {
        const bool software_interrupt = opcode_ == 0xcc || opcode_ == 0xcd ||
            (opcode_ == 0xce && (before.eflags & OF));
        const bool masked_syscall = opcode_ == 0x0f05 && !flag(TF);
        // POPF and IRET that enable TF start stepping at the next instruction.
        // SYSRET can instead trap immediately at its return address.
        const bool stepping = (before.eflags & TF) || (opcode_ == 0x0f07 && flag(TF));
        single_step_debug = stepping && !stack_segment_shadow_ && !software_interrupt && !masked_syscall;
      }
      // Only the first instruction in a consecutive blocking sequence
      // inhibits IRQ delivery. A bounded REP step consumes the shadow at
      // the first interruptible element boundary.
      if(was_shadowed) {
        interrupt_shadow_ = false;
        stack_segment_shadow_ = false;
      }
      if (!ip_written_) eip = cursor_ & code_mask();
      eflags |= 2;
      // SYSRET/IRET into user mode do not themselves establish user work.
      // SYSCALL as the first user instruction does, using its source CR3.
      if (probing_user)
        finish_user_probe(source_user_identity, before.cr3, 1);
      ++instructions;
      transaction_ = false; clear_write_journal();
      if ((segments[CS] & 3U) == 3 && ((before.segments[CS] & 3U) != 3 ||
          !before.cache[CS].long_code) && is_long_mode())
        prepare_user_execution_probe();
      if (opcode_ == 0x72) observe_pe_checksum_loop_iterations(1);
      if (pending_io_debug_ || single_step_debug) {
        dr6_ |= pending_io_debug_ | (single_step_debug ? (1U << 14) : 0U);
        dr7_ &= ~0x2000U; // The debug handler can access DRn.
        halted = false; // A pending #DB also wakes a single-stepped HLT.
        Trap debug{FaultCode::DebugException, single_step_debug ? "single-step debug trap" : "I/O breakpoint"};
        debug.after_instruction = true;
        throw debug;
      }
      return halted ? StepResult::Halted : StepResult::Executed;
    } catch (const WaitingForX87&) {
      rollback(before);
      waiting_for_x87=true;
      return StepResult::WaitingForX87;
    } catch (const Trap& t) {
      // Debug traps preserve the retired instruction and any device effects
      // even if delivery of #DB faults.
      const auto retired = t.after_instruction ? std::optional<Snapshot>{snapshot()} : std::nullopt;
      if (!retired && !before.floating) before.floating.emplace(snapshot_floating());
      const auto& saved = retired ? *retired : before;
      const auto resume_ip = retired ? saved.eip : start_ip_;
      rollback(saved);
      // Intel preserves MXCSR sticky status across #XM/#UD on an unmasked
      // SIMD arithmetic exception even when the instruction does not retire.
      // Snapshot rollback must NOT erase these architecturally sticky flags.
      if(pending_simd_flags_)mxcsr|=pending_simd_flags_;
      fault = Fault{t.code, start_cs_, start_ip_, opcode_, decoded_, t.reason, t.address, t.error};
      if (t.code == FaultCode::PageFault) cr2 = t.address;
      int vector = exception_vector(t.code);
      const bool real_exception = retired || t.code == FaultCode::X87FloatingPoint ||
          t.code == FaultCode::SimdFloatingPoint || t.code == FaultCode::DeviceNotAvailable ||
          t.code == FaultCode::InvalidInstruction;
      if (is_real_mode() && real_exception) {
        // Deliver architectural exceptions regardless of IF or BIOS hooks.
        // An empty or inaccessible vector preserves the terminal diagnostic.
        try {
          transaction_ = true;
          const auto target = real_ivt_target(std::uint8_t(vector));
          if (target.cs || target.ip) {
            dispatch_real_interrupt(target, resume_ip);
            transaction_ = false; clear_write_journal();
            if (!retired) ++instructions;
            delivered_vector = vector;
            ++diagnostic_exception_deliveries_;
            diagnostic_last_exception_vector_ = vector;
            if (vector == 1 && single_step_debug) ++single_step_traps_;
            fault.reset();
            return StepResult::Executed;
          }
          transaction_ = false;
        } catch (const std::exception&) {
          rollback(saved);
          if(pending_simd_flags_)mxcsr|=pending_simd_flags_;
        }
      }
      // Restore the proper resume IP for a fault or a post-instruction trap.
      if (vector >= 0 && !is_real_mode()) {
        auto error = t.error;
        auto address = t.address;
        bool shutdown = false;
        for (unsigned i = 0; i < Fault::kMaxIdtAttempts; ++i) {
          const auto saved_cr2 = cr2;
          const auto restore = [&] {
            rollback(saved);
            cr2 = saved_cr2;
            if (pending_simd_flags_) mxcsr |= pending_simd_flags_;
          };
          try {
            transaction_ = true;
            const bool with_error = vector == 8 || (vector >= 11 && vector <= 14);
            dispatch_idt(std::uint8_t(vector), resume_ip, IdtSource::CpuException, with_error, error);
            transaction_ = false; clear_write_journal();
            if (!retired) ++instructions; // Ordinary faults count as a bounded interpreter step.
            delivered_vector = vector;
            ++diagnostic_exception_deliveries_;
            diagnostic_last_exception_vector_ = vector;
            if (vector == 1 && single_step_debug) ++single_step_traps_;
            delivered_error = error;
            delivered_linear = address;
            fault.reset();
            return StepResult::Executed;
          } catch (const Trap& nested) {
            restore();
            if (nested.code == FaultCode::PageFault) cr2 = nested.address;
            const auto next = exception_vector(nested.code);
            if (next < 0) break;
            if (vector == 8 && (contributory_exception(next) || next == 14)) {
              shutdown = true;
              break;
            }
            const bool double_fault =
                (contributory_exception(vector) && contributory_exception(next)) ||
                (vector == 14 && (contributory_exception(next) || next == 14));
            vector = double_fault ? 8 : next;
            error = double_fault ? 0 : nested.error;
            address = double_fault ? 0 : nested.address;
          } catch (const std::exception&) {
            restore();
            break;
          }
        }
        fault = Fault{t.code, start_cs_, start_ip_, opcode_, decoded_,
                      t.reason + (shutdown ? " (guest IDT delivery failed; triple fault)"
                                           : " (guest IDT delivery stopped)"), t.address, t.error};
        attach_idt_attempts();
        return StepResult::Faulted;
      }
    } catch (const MemoryFabric::BudgetExceeded& e) {
      rollback(before);
      fault = Fault{FaultCode::MemoryBudget, start_cs_, start_ip_, opcode_, decoded_, e.what()};
    } catch (const std::exception& e) {
      rollback(before);
      fault = Fault{FaultCode::HostError, start_cs_, start_ip_, opcode_, decoded_, e.what()};
    }
    attach_idt_attempts();
    return StepResult::Faulted;
  }

  StepResult step_with_timing(BootTiming& timing) {
    BootScalarTiming sample(timing);
    boot_scalar_timing_ = &sample;
    memory.set_boot_scalar_timing(&sample);
    struct ResetTiming {
      Cpu& cpu;
      ~ResetTiming() {
        cpu.memory.set_boot_scalar_timing(nullptr);
        cpu.boot_scalar_timing_ = nullptr;
      }
    } reset{*this};
    return step();
  }

  // External hardware IRQ is not a software INT: it ignores gate DPL,
  // uses the next instruction's IP and obeys IF and the interrupt shadow.
  // Pending IRQs remain with the originating device/controller.
  bool raise_external_irq(std::uint8_t vector) {
    if (!flag(IF) || interrupt_shadow_ || fault) return false;
    return raise_hardware_interrupt(vector);
  }

  bool accepts_nmi() const noexcept {
    return !nmi_blocked_ && !stack_segment_shadow_ && !fault;
  }
  bool raise_nmi() {
    if (!accepts_nmi() || !raise_hardware_interrupt(2)) return false;
    nmi_blocked_ = true;
    return true;
  }

 private:
  bool raise_hardware_interrupt(std::uint8_t vector) {
    failed_idt_count_ = 0;
    const auto memory_writes = memory.pin_writes();
    const auto before = snapshot();
    start_ip_=eip;start_cs_=segments[CS];clear_write_journal();transaction_=true;
    try {
      if (is_real_mode()) {
        dispatch_real_interrupt(real_ivt_target(vector), eip);
      } else {
        dispatch_idt(vector,eip,IdtSource::HardwareInterrupt,false,0);
      }
      halted=false;
      transaction_=false;clear_write_journal();
      if(irq_trace_hook) {
        try {
          irq_trace_hook(IrqTrace{vector,before.segments[CS],segments[CS],
                                 before.eip,eip,instructions,true});
        }catch(...){ /* IRQ observation must not alter the guest */ }
      }
      return true;
    } catch (const Trap& t) {
      rollback(before);
      fault=Fault{t.code,start_cs_,start_ip_,0,{},"hardware IRQ delivery: "+t.reason,t.address,t.error};
      if(t.code==FaultCode::PageFault)cr2=t.address;
    } catch(const std::exception& e) {
      rollback(before);
      fault=Fault{FaultCode::HostError,start_cs_,start_ip_,0,{},std::string("hardware IRQ delivery: ")+e.what()};
    }
    attach_idt_attempts();
    return false;
  }

  static constexpr unsigned kDirectoryEntryScanBytes = 49;
  unsigned try_directory_entry_scan(unsigned budget);
  std::uint64_t directory_entry_scan_steps_ = 0;
  struct { std::uint64_t physical = 0, version = 0; } directory_code_;
  static constexpr unsigned kBitmapZeroScanBytes = 39;
  unsigned try_bitmap_zero_scan(unsigned budget);
  std::uint64_t bitmap_zero_scan_steps_ = 0;
  static constexpr unsigned kByteRangeScanBytes = 18;
  unsigned try_byte_range_scan(unsigned budget);
  std::uint64_t byte_range_scan_steps_ = 0, byte_range_scan_neon_bytes_ = 0;
  std::uint64_t scan_loop_iterations_ = 0, scan_loop_neon_bytes_ = 0;
  static constexpr unsigned kStreamingFillLoopBytes = 47;
  static constexpr unsigned kAlignedFillLoopBytes = 43;
  static constexpr unsigned kStreamingFillIterationBytes = 128;
  bool streaming_fill_loop_candidate() const noexcept {
    return opcode_ == 0x75 && ip_written_ && decoded_.size() == 2 && decoded_[1] == 0xd1 &&
           start_cs_ == segments[CS] && last_movntdq_end_ip_ == start_ip_ &&
           cursor_ > eip && cursor_ - eip == kStreamingFillLoopBytes && is_long_mode() &&
           regs[EAX] == kStreamingFillIterationBytes && regs[EDX] >= 2;
  }
  bool aligned_fill_loop_candidate() const noexcept {
    return opcode_ == 0x75 && ip_written_ && decoded_.size() == 2 && decoded_[1] == 0xd5 &&
           start_cs_ == segments[CS] && cursor_ > eip && cursor_ - eip == kAlignedFillLoopBytes &&
           start_ip_ == cursor_ - 2 && is_long_mode() && regs[R9] >= 2;
  }
  unsigned try_long_mode_fill_loop(unsigned step_budget);
  std::uint64_t streaming_zero_loop_steps_ = 0;
  std::uint64_t streaming_pattern_fill_bytes_ = 0;
  std::uint64_t overlapping_rep_copy_bytes_ = 0;
  std::uint64_t aligned_fill_loop_steps_ = 0;

  struct WaitingForX87 {};
  bool x87_ignne_ = false;
  bool interrupt_shadow_ = false;
  bool stack_segment_shadow_ = false;
  bool nmi_blocked_ = false;
  unsigned last_rep_batch_bytes_ = 0;
  unsigned last_rep_direct_page_copy_bytes_ = 0;
  std::array<IdtAttempt, Fault::kMaxIdtAttempts> failed_idt_attempts_{};
  unsigned failed_idt_count_ = 0;
  std::optional<IdtLoad> last_idt_load_;
  std::array<NearCall, InterruptFaultOrigin::kRecentCalls> recent_near_calls_{};
  std::uint64_t last_relative_call_return_ip_ = 0;
  std::uint64_t last_xmm_copy_end_ip_ = 0;
  std::uint64_t last_immediate_rotate_ip_ = UINT64_MAX;
  std::uint64_t last_variable_rotate_ip_ = UINT64_MAX;
  std::uint64_t last_movntdq_end_ip_ = UINT64_MAX;
  unsigned near_calls_written_ = 0, near_calls_count_ = 0;

  void remember_idt_failure(IdtAttempt& attempt, const char* message) noexcept {
    if (failed_idt_count_ == failed_idt_attempts_.size()) return;
    try {
      attempt.failure = message;
    } catch (...) {
      // Preserve the original exception if there is no space for its text.
    }
    failed_idt_attempts_[failed_idt_count_++] = std::move(attempt);
  }
  void attach_idt_attempts() noexcept {
    if (!fault) return;
    for (unsigned i = 0; i < failed_idt_count_; ++i)
      fault->idt_attempts[i] = std::move(failed_idt_attempts_[i]);
    fault->idt_attempt_count = std::exchange(failed_idt_count_, 0);
    if (fault->idt_attempt_count && is_long_mode() && cpl() == 0) capture_interrupt_origin();
  }
  void capture_interrupt_origin() noexcept;

  struct Trap : std::runtime_error {
    FaultCode code;
    std::string reason;
    std::uint64_t address = 0;
    std::uint32_t error = 0;
    bool after_instruction = false;
    Trap(FaultCode c, std::string message)
        : std::runtime_error(message), code(c), reason(std::move(message)) {}
  };
  UserExecutionProbe user_execution_probe_ = nullptr;
  const std::atomic<bool>* user_probe_enabled_ = nullptr;
  UserExecution user_execution_{};
  bool probe_user_retirement_ = false, await_user_probe_gate_ = false;
  std::uint64_t last_user_probe_cr3_ = UINT64_MAX, last_user_probe_step_ = 0;

  void reset_user_execution_probe() noexcept {
    probe_user_retirement_ = await_user_probe_gate_ = false;
    user_execution_ = {};
    last_user_probe_cr3_ = UINT64_MAX;
    last_user_probe_step_ = 0;
  }
  void finish_user_probe(unsigned identity, std::uint64_t user_cr3, std::uint64_t steps) noexcept {
    probe_user_retirement_ = false;
    last_user_probe_cr3_ = user_cr3;
    last_user_probe_step_ = instructions + steps;
    if (identity) user_execution_ = {identity, user_cr3, last_user_probe_step_};
  }

  // Batched instructions cannot switch CPL or CR3. A CPU awaiting an
  // identity read is excluded from private/parallel frames for this commit.
  // Guest exceptions, idle ticks and speculative evaluations never come here.
  void retire_guest_work(std::uint64_t count) noexcept {
    if (probe_user_retirement_ && count && is_long_mode() && cpl() == 3)
      finish_user_probe(user_execution_probe_(*this), cr3, count);
    instructions += count;
  }

  struct SystemCallMsrs {
    std::uint64_t star = 0, lstar = 0, cstar = 0, kernel_gs_base = 0;
    std::uint32_t fmask = 0;
  };
  struct PlatformMsrs {
    std::uint64_t pat = 0x0007040600070406ULL;
    std::uint64_t misc_enable = 1;
    std::uint64_t mtrr_default_type = 0;
    std::array<std::uint64_t, 16> mtrr_variable{};
    std::array<std::uint64_t, 11> mtrr_fixed{};
    std::uint64_t machine_check_control = 0;
    std::uint64_t sysenter_esp = 0, sysenter_eip = 0;
    std::uint32_t sysenter_cs = 0, tsc_aux = 0;
  };
  struct FloatingSnapshot {
    std::array<std::array<std::uint8_t,16>,16> xmm;
    std::uint32_t mxcsr;
    std::array<Extended80,8> x87;
    std::uint16_t control, status, tags, opcode, cs, ds;
    std::uint64_t ip, dp;
  };
  FloatingSnapshot snapshot_floating() const noexcept {
    return {xmm, mxcsr, x87, fpu_control, fpu_status, fpu_tags,
            fpu_opcode, fpu_cs, fpu_ds, fpu_ip, fpu_dp};
  }
  static bool preserves_floating_state(std::uint8_t op) noexcept {
    // Primary integer ALU, Jcc, TEST, XCHG and MOV leave x87, XMM and MXCSR intact.
    // Keep the full checkpoint for other opcodes, including the 0F and x87 maps.
    return (op <= 0x3d && (op & 7U) <= 5U) || (op >= 0x70 && op <= 0x8b) ||
        (op >= 0xb0 && op <= 0xbf);
  }
  struct Snapshot {
    std::array<std::uint64_t, 16> regs;
    std::array<std::uint16_t, 6> segments;
    std::array<SegmentCache, 6> cache;
    std::uint64_t eip;
    std::uint32_t eflags, cr0, cr4;
    std::uint64_t cr2, cr3, efer, fs_base, gs_base;
    std::array<std::uint64_t, 4> pae_pdpte_registers;
    SystemCallMsrs system_call_msrs;
    DescriptorTable gdtr, idtr;
    SystemRegister ldtr, tr;
    bool a20, halted;
    std::uint64_t tsc_offset, apic_base;
    std::uint8_t apic_task_priority;
    std::optional<FloatingSnapshot> floating;
  };
  Snapshot snapshot(bool include_floating = true) const noexcept {
    materialize_ether_flags();
    return {regs, segments, cache_, eip, eflags, cr0, cr4, cr2, cr3, efer, fs_base, gs_base, pae_pdpte_registers_,
            system_call_msrs_, gdtr, idtr, ldtr, tr, a20_enabled, halted, tsc_offset_, apic_base_,
            apic_task_priority_, include_floating ? std::optional{snapshot_floating()} : std::nullopt};
  }
  struct Operand {
    bool is_register = false;
    unsigned index = 0;
    unsigned segment = DS;
    std::uint64_t offset = 0;
    bool uses_esp = false;
    bool rip_relative = false;
  };
  struct CountedCallLoop {
    std::array<std::uint8_t, ether_arm64::Block::kMaxBytes> code{};
    std::array<std::uint8_t, 12> callee{};
    std::array<ether_arm64::Instruction, 4> stores{};
    std::uint64_t entry, target, delta, multiplier;
    unsigned code_bytes, callee_bytes, call_offset, store_count;
    unsigned accumulator, counter, counter_width, saved, source, product;
  };
  std::optional<CountedCallLoop> counted_call_loop_;
  std::optional<CountedCallLoop> decode_counted_call_loop(const std::uint8_t* code, unsigned length);
  std::uint64_t try_counted_call_loop_batch(std::uint64_t step_budget);
  static constexpr unsigned kSseCopyLoopBytes = 47, kStreamingSseCopyLoopBytes = 52;
  bool sse_copy_loop_tail(std::uint64_t length, unsigned branch_bytes) const noexcept {
    return (length == kSseCopyLoopBytes || length == kStreamingSseCopyLoopBytes) &&
        branch_bytes == 2 && last_xmm_copy_end_ip_ == start_ip_;
  }
  std::uint64_t try_sse_copy_loop_batch(std::uint64_t step_budget, unsigned length);
  static constexpr unsigned kWideMultiplyLoopBytes = 31;
  std::uint64_t try_wide_multiply_loop_batch(std::uint64_t step_budget);
  std::uint64_t try_rotate_xor_loop_batch(std::uint64_t step_budget);
  struct AffineRamRotateBlock {
    std::uint64_t ip, physical, version;
    unsigned length;
    ether_arm64::Block block;
  };
  std::optional<AffineRamRotateBlock> affine_ram_rotate_block_;
  PeChecksumStats pe_checksum_stats_;
  Sha256LoopStats sha256_loop_stats_;
  std::uint64_t mulx_adx_chain_batches_ = 0, mulx_adx_code_checks_ = 0;
  std::uint64_t mulx_adx_code_cache_hits_ = 0;
  bool mulx_adx_chains_enabled_ = true;
  bool mulx_adx_code_cache_enabled_ = true;
  struct MulxAdxMiss {
    std::uint64_t rip=0, physical=0, cr3=0, epoch=0, version=0;
  } mulx_adx_miss_;
  // Unrolled multiplication visits several independent sites in each row.
  // Keep the validated rotation and final instruction, never operand data.
  // Physical execute translation is rechecked even on a cache hit.
  struct MulxAdxCode {
    std::uint64_t physical=0, version=0;
    std::array<std::uint8_t,6> last{};
    unsigned rotation=0;
  };
  std::array<MulxAdxCode,16> mulx_adx_code_cache_{};
  unsigned mulx_adx_code_cache_next_ = 0;
  struct {
    std::array<std::uint64_t,2> physical{}, version{};
    sha256_loop::OperandOffsets offsets{};
    bool matches=false;
  } sha256_code_;
  struct PeChecksumCode {
    std::uint64_t physical=0, version=0;
    bool matches=false;
  } pe_checksum_code_;
  std::optional<bool> verify_pe_checksum_loop(std::uint64_t start);
  void observe_pe_checksum_loop_iterations(unsigned rounds) noexcept;
  // Exclusive to this vCPU under the same grant as its architectural state.
  std::optional<mundo_x::InfiniteCore::JointRegister> pe_checksum_joint_;
  CiMulSub32Stats ci_mulsub32_stats_;
  bool ci_mulsub32_hook_enabled_ = kCiMulSub32HookCompiled;
  struct CiMulSub32Code {
    std::uint64_t physical=0, version=0;
    bool matches=false;
  } ci_mulsub32_code_;
  std::optional<bool> verify_ci_mulsub32_loop(std::uint64_t start);
  std::optional<mundo_x::InfiniteCryptoRegister> ci_mulsub32_joint_;
  struct ModRM { unsigned reg; Operand rm; unsigned group = 0; };
  using AtomicRam = std::array<std::size_t, 16>;

  bool op32_ = false, addr32_ = false, ip_written_ = false, transaction_ = false;
  bool operand_override_ = false, address_override_ = false, lock_prefix_ = false;
  std::uint8_t rex_ = 0;
  std::uint8_t apic_task_priority_ = 0;
  static constexpr std::uint64_t kApicBsp = 1U << 8, kApicEnable = 1U << 11;
  enum class Access { Read, Write, Execute };
  std::optional<std::uint64_t> counted_loop_ram_address(unsigned segment, std::uint64_t offset,
                                                        unsigned bytes, Access access,
                                                        RamProbeReject* why = nullptr);
  std::uint64_t apic_base_ = kLocalApicAddress | kApicBsp | kApicEnable;
  bool local_apic_present_ = false;
  bool windows_x64_profile_ = false;
  CpuTopology topology_;
  unsigned apic_id_ = 0;
  const std::uint64_t* shared_clock_ = nullptr;
  std::array<std::uint64_t, 4> debug_address_{};
  std::uint32_t dr6_ = 0xffff0ff0, dr7_ = 0x400;
  std::uint64_t single_step_traps_ = 0;
  std::uint64_t diagnostic_exception_deliveries_ = 0;
  int diagnostic_last_exception_vector_ = -1;
  unsigned pending_io_debug_ = 0;
  unsigned io_breakpoint_mask(std::uint16_t port, unsigned bytes) const noexcept;

  void reserve_execution_state() {
    if (memory.empty()) throw std::invalid_argument("RAM must not be empty");
    decoded_.reserve(15);
    journal_.reserve(64);
  }
  std::array<SegmentCache, 6> cache_{};
  SystemCallMsrs system_call_msrs_;
  PlatformMsrs platform_msrs_;
  std::array<std::uint64_t, 4> pae_pdpte_registers_{};
  static constexpr std::uint64_t kMiscXdDisable = 1ULL << 34;
  static int fixed_mtrr_index(std::uint32_t number) noexcept;
  std::optional<std::uint64_t> read_platform_msr(std::uint32_t number) const noexcept;
  bool write_platform_msr(std::uint32_t number, std::uint64_t value);
  template <bool Inspect>
  std::uint64_t translate_legacy(std::uint64_t address, Access access, bool speculative,
                                 unsigned* mapping_bytes_left);
  template <bool Inspect>
  std::uint64_t translate_legacy_pae(std::uint64_t address, Access access, bool speculative,
                                     unsigned* mapping_bytes_left);
  bool legacy_pae_enabled(std::uint32_t control0, std::uint32_t control4) const noexcept {
    return windows_x64_profile_ && !(efer & 0x100U) && (control0 & 0x80000000U) && (control4 & 0x20U);
  }
  void load_legacy_pae_pdpte(std::uint64_t root);
  int override_ = -1;
  std::uint8_t repeat_ = 0;
  std::uint16_t start_cs_ = 0, opcode_ = 0;
  std::uint64_t start_ip_ = 0, cursor_ = 0;
  struct InstructionPage {
    std::uint64_t linear = 0, physical = 0;
    std::uint64_t memory_epoch = 0, cr3 = 0;
    unsigned policy = 0;
    bool reusable = false;
    bool tracked = false;
  };
  InstructionPage instruction_page_;
  struct InstructionBytes {
    static constexpr unsigned kCapacity = 15;
    std::array<std::uint8_t, kCapacity> bytes;
    std::uint64_t physical = 0;
    bool valid = false;

    const std::uint8_t* find(std::uint64_t address, unsigned count) const noexcept {
      const auto offset = address - physical;
      return valid && offset < kCapacity && count <= kCapacity - offset
          ? bytes.data() + offset : nullptr;
    }
  };
  InstructionBytes instruction_bytes_;
  struct CachedTranslation {
    std::uint64_t linear_page = 0, physical_page = 0;
    std::uint64_t cr3 = 0, memory_epoch = 0;
    unsigned policy = 0;
    unsigned page_offset_mask = 0; // Size of the original paging leaf, minus one.
  };
  struct TranslationSet {
    std::array<CachedTranslation, 2> ways{};
    unsigned recent = 0;
  };
  std::array<TranslationSet, 128> page_translations_{};
  bool page_translation_cache_enabled_ = false;
  mutable EtherArm64Stats ether_arm64_stats_{};
  mutable ether_arm64::LazyFlags ether_lazy_flags_;
  unsigned ether_flag_scope_depth_ = 0;
  [[gnu::always_inline]] inline void record_ether_alu_flags(ether_arm64::LazyFlags::Operation operation,
                              std::uint64_t left, std::uint64_t right, unsigned width,
                              std::uint32_t writes = ether_arm64::LazyFlags::kArithmetic) noexcept {
    // A block returning to C++ must expose its complete architectural flags.
    // Reuse the existing ALU at that boundary instead of allocating a producer
    // only to resolve it immediately. Within a native chain, keep it deferred.
    if (!ether_flag_scope_depth_ && writes == ether_arm64::LazyFlags::kArithmetic) {
      using Operation = ether_arm64::LazyFlags::Operation;
      const auto op = operation == Operation::Add ? 0U : operation == Operation::Subtract ? 5U
          : operation == Operation::And ? 4U : operation == Operation::Or ? 1U : 6U;
      alu(op, left, right, width);
      return;
    }
    ++ether_arm64_stats_.lazy_flag_records;
    ether_arm64_stats_.lazy_flags_overwritten +=
        ether_lazy_flags_.record(operation, left, right, width, writes);
    if (!ether_flag_scope_depth_) materialize_ether_flags();
  }
  StateVectorInterpreterStats state_vector_interpreter_stats_{};
  struct RejectedRegisterLoop {
    std::uint64_t rip, cr3, steps;
    std::uint16_t cs;
  };
  std::optional<RejectedRegisterLoop> rejected_register_loop_;
  void retire_ether_decoded_block(const ether_arm64::Block& block, const std::uint8_t* code,
                                  std::uint64_t origin, bool taken, unsigned retired);
  bool supports_decoded_register_loop(const ether_arm64::Block& block) const noexcept;
  unsigned run_decoded_register_loop(const ether_arm64::Block& block, const std::uint8_t* code,
                                     unsigned budget, EtherLoopWork::Clock::time_point deadline);
  std::uint64_t ether_arm64_cache_trims_ = 0;
#if defined(MUNDO_X_ETHER_ARM64_BLOCKS)
  std::unique_ptr<mundo_x::ether_virtual::Space> ether_arm64_space_;
  std::shared_ptr<ether_arm64::Cache> ether_arm64_cache_;
  bool ether_arm64_enabled_ = false;
  bool ether_arm64_resident_reads_ = true;
  EtherBranchMode ether_branch_mode_ = EtherBranchMode::Off;
  EtherBranchDispatch ether_branch_dispatch_;
  bool ether_arm64_dispatch_ready() const noexcept;
  bool ether_joint_pair_ready(const ether_arm64::Cache::Entry& branch, unsigned budget) const noexcept;
  template<class Dispatch>
  EtherJointCompile compile_ether_joint_pair(const std::array<std::uint64_t, 2>& successor,
                                             unsigned budget, Dispatch&& dispatch);
  const ether_arm64::Cache::Entry* cached_ether_arm64_work(EtherLoopAccess access, bool loop_only,
                                                         std::uint64_t rip) const noexcept;
  unsigned retire_ether_arm64_block(unsigned budget, unsigned loop_budget, std::unique_lock<std::mutex>* bus,
                                    ether_arm64::ResidentReadPages& resident, bool projection_only = false,
                                    EtherLoopWork::Clock::time_point deadline = EtherLoopWork::Clock::time_point::max());
  struct EtherRamView;
  unsigned run_ether_ram_view(const ether_arm64::Cache::Entry& entry, ether_arm64::Frame& frame,
                              unsigned rounds, std::unique_lock<std::mutex>& bus, unsigned& off_bus_steps);
  unsigned commit_ether_arm64_result(const ether_arm64::Cache::Entry& entry, const ether_arm64::Frame& frame,
                                      unsigned rounds, unsigned outcome, bool direct_regs, bool private_frame);
  static const void* ether_arm64_chain_next(ether_arm64::Frame* frame, unsigned outcome) noexcept;
  template <bool ParallelRead = false, bool ResidentOnly = false>
  static unsigned ether_arm64_read(ether_arm64::Frame* frame, std::uint64_t address,
                                  unsigned width) noexcept;
  static unsigned ether_arm64_write(ether_arm64::Frame* frame, std::uint64_t address,
                                    unsigned width, std::uint64_t value) noexcept;
  std::uint64_t ether_arm64_load_ram(const ether_arm64::Frame& frame, std::uint64_t physical, unsigned width);
  void ether_arm64_commit_word(std::uint64_t physical, unsigned width, std::uint64_t value);
  template <bool ParallelRead = false, bool ResidentOnly = false>
  std::optional<std::uint64_t> ether_arm64_ram_address(std::uint64_t address, unsigned width,
                                                      bool stack, Access access);
#endif
  TranslationSet& translation_set(std::uint64_t linear_page, Access access) noexcept {
    const auto index = (linear_page ^ (linear_page >> 8) ^ (linear_page >> 16) ^
                        (unsigned(access) * 73U)) &
        (page_translations_.size() - 1);
    return page_translations_[index];
  }
  bool same_translation(const CachedTranslation& entry, std::uint64_t page, unsigned policy,
                        std::uint64_t epoch) const noexcept {
    return epoch && entry.memory_epoch == epoch &&
        entry.linear_page == page && entry.cr3 == cr3 && entry.policy == policy;
  }
  bool can_cache_translations() const noexcept {
    return page_translation_cache_enabled_ && a20_enabled && !step_trace_hook &&
        !irq_trace_hook && (!mmio_claim_hook || mmio_range_claim_hook);
  }
  unsigned paging_policy(Access access) const noexcept {
    return unsigned(access) | (unsigned(cpl() == 3 && !supervisor_internal_) << 2) |
        (unsigned((efer & 0x800U) != 0) << 3) | (unsigned((cr0 & 0x10000U) != 0) << 4);
  }
  static constexpr std::uint32_t kTscMsr = 0x10U, kTscDeadlineMsr = 0x6e0U, kTscAuxMsr = 0xc0000103U;
  static constexpr std::uint32_t kCr4Tsd = 1U << 2;
  std::uint64_t tsc_offset_ = 0;
  std::uint64_t idle_clock_steps_ = 0;
  std::uint64_t timestamp_counter() const {
    if (before_timestamp_read_hook) before_timestamp_read_hook();
    return sampled_tsc();
  }
  bool tsc_deadline_available() const noexcept {
    return local_apic_present() && tsc_deadline_read_hook && tsc_deadline_write_hook;
  }
  std::vector<std::uint8_t> decoded_;
  struct WordUndo {
    std::uint64_t address;
    std::array<std::uint8_t, 8> previous;
    unsigned count;
  };
  std::vector<WordUndo> journal_;
  struct BlockUndo { std::uint64_t address; std::size_t after_words, position; unsigned count; };
  std::vector<BlockUndo> block_journal_;
  std::vector<std::uint8_t> block_journal_bytes_;
  BootScalarTiming* boot_scalar_timing_ = nullptr;
  // Architectural descriptor/IDT/TSS reads and a supervisor stack switch are
  // performed by the virtual CPU at privilege 0, not by guest CPL3 code.
  bool supervisor_internal_ = false;
  std::uint32_t pending_simd_flags_=0;
#if defined(MUNDO_X_PC_ETHER_NEXT)
  mundo_x::ether_next::Cache ether_next_cache_{32};
  std::uint64_t ether_next_native_instructions_ = 0;
  bool ether_next_enabled_ = false;
#endif
  struct SupervisorAccess {
    Cpu& cpu;
    bool old;
    explicit SupervisorAccess(Cpu& owner) : cpu(owner), old(owner.supervisor_internal_) {
      cpu.supervisor_internal_ = true;
    }
    ~SupervisorAccess() { cpu.supervisor_internal_ = old; }
  };

  void clear_write_journal() noexcept {
    journal_.clear();
    block_journal_.clear();
    block_journal_bytes_.clear();
    // A retired instruction remains committed when a subsequent trap frame
    // fails. Start the quantum undo baseline at the same boundary as the
    // classical journal; exception-delivery retries also begin here.
    memory.commit_write_scope();
  }
  void rollback(const Snapshot& s) {
    // Only our architectural state and write* calls are transactional. Host
    // callbacks can have external side effects that cannot be rolled back.
    auto words = journal_.size();
    const auto restore_words = [&](std::size_t until) {
      while (words > until) {
        const auto& entry = journal_[--words];
        for (unsigned i = entry.count; i > 0; --i)
          memory.restore_byte(entry.address + i - 1, entry.previous[i - 1]);
      }
    };
    for (auto it = block_journal_.rbegin(); it != block_journal_.rend(); ++it) {
      restore_words(it->after_words);
      for (unsigned i = 0; i < it->count; ++i)
        memory.restore_byte(it->address + i, block_journal_bytes_[it->position + i]);
    }
    restore_words(0);
    transaction_ = false; clear_write_journal();
    ether_lazy_flags_.clear();
    regs = s.regs; segments = s.segments; eip = s.eip; eflags = s.eflags;
    cache_ = s.cache; cr0 = s.cr0; cr4 = s.cr4; cr2 = s.cr2; cr3 = s.cr3;
    efer = s.efer; fs_base = s.fs_base; gs_base = s.gs_base;
    pae_pdpte_registers_ = s.pae_pdpte_registers;
    system_call_msrs_ = s.system_call_msrs;
    gdtr = s.gdtr; idtr = s.idtr;
    ldtr = s.ldtr; tr = s.tr;
    if (s.floating) {
      const auto& floating = *s.floating;
      xmm = floating.xmm; mxcsr = floating.mxcsr; x87 = floating.x87;
      fpu_control = floating.control; fpu_status = floating.status; fpu_tags = floating.tags;
      fpu_opcode = floating.opcode; fpu_cs = floating.cs; fpu_ds = floating.ds;
      fpu_ip = floating.ip; fpu_dp = floating.dp;
    }
    tsc_offset_ = s.tsc_offset;
    apic_base_ = s.apic_base;
    apic_task_priority_ = s.apic_task_priority;
    a20_enabled = s.a20; halted = s.halted;
  }
  static void check_register(unsigned r) {
    if (r >= 16) throw std::out_of_range("register index");
  }
  std::uint64_t bus_address(std::uint64_t address) const {
    return a20_enabled ? address : address & ~std::uint64_t{0x100000};
  }
  static unsigned physical_address_width(std::uint64_t ram_bytes) noexcept {
    unsigned bits = 32;
    for (auto high = ram_bytes ? (ram_bytes - 1) >> 32 : 0; high && bits < 52; high >>= 1)
      ++bits;
    return bits;
  }
  unsigned physical_address_bits_;
  std::uint64_t physical_page_mask_;
  bool mmio_at(std::uint64_t address) const {
    return mmio_claim_hook && mmio_claim_hook(bus_address(address));
  }
  static std::uint64_t little_endian_word(const std::uint8_t* data, unsigned bytes) noexcept {
    std::uint64_t result = 0;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    switch (bytes) {
      case 1: return *data;
      case 2: {
        std::uint16_t word;
        std::memcpy(&word, data, sizeof(word));
        return word;
      }
      case 4: {
        std::uint32_t word;
        std::memcpy(&word, data, sizeof(word));
        return word;
      }
      case 8: std::memcpy(&result, data, sizeof(result)); break;
      default: std::memcpy(&result, data, bytes); break;
    }
#else
    for (unsigned i = 0; i < bytes; ++i) result |= std::uint64_t(data[i]) << (8U * i);
#endif
    return result;
  }
  template <bool ParallelRead = false>
  std::uint64_t read_ram_span(std::uint64_t index, unsigned bytes) const {
    std::array<std::uint8_t, 8> data;
    if (memory.field_writes()) {
      if (memory.try_read_present_ram_block<ParallelRead>(index, data.data(), bytes))
        return little_endian_word(data.data(), bytes);
    } else if (const auto* span = memory.resident_ram_span(index, bytes, !ParallelRead)) {
      return little_endian_word(span, bytes);
    }
    if constexpr (ParallelRead) memory.read_parallel_ram_block(index, data.data(), bytes);
    else memory.read_block(index, data.data(), bytes);
    return little_endian_word(data.data(), bytes);
  }
  void write_ram_word(std::uint64_t index, unsigned bytes, std::uint64_t value) {
    std::array<std::uint8_t, 8> data;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    std::memcpy(data.data(), &value, bytes);
#else
    for (unsigned i = 0; i < bytes; ++i) data[i] = std::uint8_t(value >> (8U * i));
#endif
    if (transaction_) {
      if (!memory.has_window_block(index, bytes)) {
        // Reserve the undo record before touching RAM. A failed preflight
        // leaves the record empty and the original bytes intact.
        journal_.push_back({index, {}, 0});
        auto& entry = journal_.back();
        memory.write_ram_block_with_previous(index, data.data(), entry.previous.data(), bytes);
        entry.count = bytes;
        return;
      }
      memory.prepare_write(index, bytes);
      WordUndo entry{index, {}, bytes};
      memory.read_block(index, entry.previous.data(), bytes);
      journal_.push_back(entry);
    }
    memory.write_block(index, data.data(), bytes);
  }
  bool bulk_memory_range(std::uint64_t address, unsigned bytes, bool allow_window = false,
                         RamProbeReject* why = nullptr) const {
    if (!bytes || address > UINT64_MAX - (bytes - 1)) {
      if (why) *why = RamProbeReject::OutsideRam;
      return false;
    }
    const auto bus = bus_address(address);
    if (bus >= memory.size() || bytes > memory.size() - bus ||
        bus_address(address + bytes - 1) != bus + bytes - 1) {
      if (why) *why = RamProbeReject::OutsideRam;
      return false;
    }
    if (mmio_claim_hook && (!mmio_range_claim_hook || mmio_range_claim_hook(bus, bytes))) {
      if (why) *why = mmio_range_claim_hook ? RamProbeReject::Mmio : RamProbeReject::UnknownMmioRange;
      return false;
    }
    if (!memory.has_window() || bus >= memory.window_base() + memory.window_bytes() ||
        memory.window_base() >= bus + bytes) return true;
    if (allow_window && memory.has_window_block(bus, bytes)) return true;
    if (why) *why = RamProbeReject::MappedWindow;
    return false;
  }
  bool bulk_ram_range(std::uint64_t address, unsigned bytes) const {
    return bulk_memory_range(address, bytes);
  }
  std::uint64_t read_page_entry(std::uint64_t address, bool& ordinary_ram) const {
    if (bulk_ram_range(address, 8)) return read_ram_span(bus_address(address), 8);
    ordinary_ram = false;
    return read64(address);
  }
  std::size_t physical_index(std::uint64_t address) const {
    const std::uint64_t bus = bus_address(address);
    if (bus >= memory.size()) fail("physical RAM access outside allocation", FaultCode::MemoryBounds);
    return bus;
  }
  [[noreturn]] void fail_unsupported_mmio(std::uint64_t physical, unsigned bytes, bool write) const {
    std::ostringstream message;
    message << "claimed MMIO " << (write ? "write" : "read") << " is unsupported: physical=0x"
            << std::hex << physical << ", bytes=" << std::dec << bytes;
    fail(message.str(), FaultCode::UnsupportedPort);
  }
  void preflight(std::uint64_t address, unsigned bytes) const {
    if (bytes == 0 || address > std::numeric_limits<std::uint64_t>::max() - (bytes - 1))
      fail("physical address overflow", FaultCode::MemoryBounds);
    for (unsigned i = 0; i < bytes; ++i)
      if (!mmio_at(address + i)) (void)physical_index(address + i);
  }
  template <typename Word>
  std::optional<Word> read_mmio(std::uint64_t address,
      const std::function<std::optional<Word>(std::uint64_t)>& hook) const {
    if (!hook || (address & (sizeof(Word) - 1U)) || !mmio_at(address)) return std::nullopt;
    const BootScalarTiming::Scope sample(boot_scalar_timing_, BootTimePart::GuestIo);
    return hook(bus_address(address));
  }
  template <typename Word>
  bool write_mmio(std::uint64_t address, Word value,
                  const std::function<std::optional<bool>(std::uint64_t, Word)>& hook) {
    if (!hook || (address & (sizeof(Word) - 1U)) || !mmio_at(address)) return false;
    const BootScalarTiming::Scope sample(boot_scalar_timing_, BootTimePart::GuestIo);
    const auto written = hook(bus_address(address), value);
    if (!written) return false;
    if (!*written) fail_unsupported_mmio(bus_address(address), sizeof(Word), true);
    return true;
  }
  std::uint64_t read_physical(std::uint64_t address, unsigned bytes) const {
    if (bytes == 4)
      if (const auto word = read_mmio(address, mmio_read32_hook)) return *word;
    if (bytes == 8)
      if (const auto word = read_mmio(address, mmio_read64_hook)) return *word;
    if (bulk_ram_range(address, bytes)) return read_ram_span(bus_address(address), bytes);
    preflight(address, bytes);
    std::uint64_t result = 0;
    for (unsigned i = 0; i < bytes; ++i) result |= std::uint64_t(read8(address + i)) << (8U * i);
    return result;
  }
  void write_physical(std::uint64_t address, unsigned bytes, std::uint64_t value) {
    if (bytes == 4 && write_mmio(address, std::uint32_t(value), mmio_write32_hook)) return;
    if (bytes == 8 && write_mmio(address, value, mmio_write64_hook)) return;
    if (bulk_ram_range(address, bytes)) {
      write_ram_word(bus_address(address), bytes, value);
      return;
    }
    preflight(address, bytes);
    bool ram_only=true;
    for (unsigned i=0;i<bytes;++i) ram_only &= !mmio_at(address+i);
    if (ram_only) {
      const auto first = physical_index(address), last = physical_index(address + bytes - 1);
      if (last == first + bytes - 1) memory.prepare_write(first, bytes);
    }
    for (unsigned i = 0; i < bytes; ++i) write8(address + i, std::uint8_t(value >> (8U * i)));
  }
  static bool canonical(std::uint64_t value) {
    return (value >> 48) == ((value & (std::uint64_t{1} << 47)) ? 0xffffU : 0U);
  }
  std::uint64_t real_segment_base(unsigned segment) const noexcept {
    // Host setup can assign a public visible selector before running guest
    // code. A guest segment load always updates both representations.
    const auto& cache = cache_[segment];
    return cache.selector == segments[segment]
        ? cache.base : std::uint64_t(segments[segment]) << 4;
  }
  void reload_real_segment(unsigned segment, std::uint16_t selector) {
    auto& cache = cache_[segment];
    segments[segment] = selector;
    cache.selector = selector;
    cache.base = std::uint64_t(selector) << 4;
    cache.valid = true;
    // A real-mode load changes the base without reloading limit or D/B.
    cache.inherited_from_real_mode = true;
  }
  std::uint64_t segment_linear(unsigned segment, std::uint64_t offset,
                               unsigned bytes, Access access) const {
    if (segment >= 6) fail("segment index", FaultCode::InvalidInstruction);
    if (is_real_mode()) {
      const auto& cache = cache_[segment];
      if (!cache.valid) fail("null/unusable real-mode segment", FaultCode::ProtectionFault);
      // Keep legacy CS overrides usable in real mode. Other registers retain
      // the memory permissions of the descriptors loaded in protected mode.
      if (segment != CS && ((access == Access::Write && !cache.writable) ||
                           (access == Access::Read && !cache.readable)))
        fail("real-mode segment access denied", FaultCode::ProtectionFault);
      const auto limit = cache.limit;
      if (bytes == 0 || offset > limit || bytes - 1 > limit - offset)
        fail("real-mode segment limit exceeded", FaultCode::SegmentLimit);
      return std::uint32_t(real_segment_base(segment) + offset);
    }
    if (is_long_mode()) {
      const auto base = segment == FS ? fs_base : segment == GS ? gs_base : 0;
      const auto address = base + offset;
      if (!canonical(address) || bytes == 0 || address > UINT64_MAX - (bytes - 1) || !canonical(address + bytes - 1))
        fail("non-canonical long-mode address", segment == SS ? FaultCode::StackFault : FaultCode::ProtectionFault);
      return address;
    }
    const auto& cache = cache_[segment];
    if (!cache.valid) fail("null/unusable protected-mode segment", FaultCode::ProtectionFault);
    if (!supervisor_internal_ && segment != CS) {
      const auto privilege = cpl();
      // On entry to protected mode the visible selector is still a real-mode
      // segment value. Its low bits become RPL only after a descriptor load.
      const auto requested = cache.inherited_from_real_mode
          ? 0U : unsigned(segments[segment] & 3U);
      if (segment == SS) {
        if (requested != privilege || cache.dpl != privilege)
          fail("protected-mode SS RPL/DPL does not match CPL", FaultCode::ProtectionFault);
      } else if (!cache.conforming && std::max(privilege,requested) > cache.dpl) {
        fail("protected-mode data-segment privilege check failed", FaultCode::ProtectionFault);
      }
    }
    const auto upper = cache.expand_down ? (cache.big ? 0xffffffffU : 0xffffU) : cache.limit;
    if (bytes == 0 || offset > upper || bytes - 1 > upper - offset ||
        (cache.expand_down && offset <= cache.limit))
      fail("protected-mode segment limit exceeded",
           segment == SS && (efer & 0x400U) ? FaultCode::StackFault : FaultCode::SegmentLimit);
    if ((access == Access::Write && (cache.code || !cache.writable)) ||
        (access == Access::Read && cache.code && !cache.readable) ||
        (access == Access::Execute && !cache.code))
      fail("protected-mode segment access denied", FaultCode::ProtectionFault);
    return std::uint32_t(cache.base + offset);
  }
  template <bool Inspect = false, bool ParallelRead = false, bool ResidentOnly = false>
  std::uint64_t translate(std::uint64_t address, Access access, bool* ordinary_page = nullptr,
                          bool speculative = false, unsigned* mapping_bytes_left = nullptr,
                          RamProbeReject* why = nullptr);
  template <bool ParallelRead = false, bool ResidentOnly = false>
  std::uint64_t translate_instruction(std::uint64_t linear, bool& ordinary, bool speculative = false) {
    const auto page = linear & ~std::uint64_t{0xfff};
    const auto& cached = instruction_page_;
    const bool cacheable = can_cache_translations();
    const auto policy = paging_policy(Access::Execute);
    if (cacheable && cached.tracked && cached.linear == page && cached.memory_epoch &&
        cached.memory_epoch == memory.page_table_epoch() && cached.cr3 == cr3 &&
        cached.policy == policy && (efer & 0x400U) && (cr4 & 0x20U) &&
        bulk_ram_range(cached.physical, 4096)) {
      // The mapping and permissions match. Fetch the current bytes from RAM
      // and recheck that no device owns the page on this instruction boundary.
      ordinary = true;
      ++page_translation_hits;
      ++instruction_page_reuses;
      return cached.physical | (linear & 0xfffU);
    }
    // Worker walks do not watch page-table dependencies and must not install a fetch cache entry.
    if constexpr (ParallelRead)
      return translate<false, true, ResidentOnly>(linear, Access::Execute, &ordinary, true);
    const auto physical = translate(linear, Access::Execute, &ordinary, speculative);
    // Only walks with dependency tracking can outlive the current instruction.
    instruction_page_ = {page, physical & ~std::uint64_t{0xfff},
                         memory.page_table_epoch(), cr3, policy, ordinary, ordinary && cacheable};
    return physical;
  }
  template <bool ParallelRead>
  bool prepare_ether_arm64_work(unsigned budget, EtherLoopWork& work, EtherLoopAccess access, std::uint64_t rip);
  std::uint64_t read_linear(std::uint64_t address, unsigned bytes, Access access = Access::Read) {
    if (bytes == 0 || bytes > 8 || address > UINT64_MAX - (bytes - 1))
      fail("invalid linear read width", FaultCode::InvalidInstruction);
    std::uint64_t result = 0;
    unsigned done = 0;
    while (done < bytes) {
      const auto linear = address + done;
      // One page-table walk validates the contiguous remainder of this page.
      const auto physical = translate(linear, access);
      const unsigned chunk = std::min<unsigned>(bytes - done, 0x1000U - unsigned(linear & 0xfffU));
      if (chunk > 1 && bulk_memory_range(physical, chunk, access != Access::Execute)) {
        result |= read_ram_span(bus_address(physical), chunk) << (8U * done);
      } else {
        if (bytes == 4 && chunk == 4 && access == Access::Read)
          if (const auto word = read_mmio(physical, mmio_read32_hook)) return *word;
        if (bytes == 8 && chunk == 8 && access == Access::Read)
          if (const auto word = read_mmio(physical, mmio_read64_hook)) return *word;
        for (unsigned i = 0; i < chunk; ++i)
          result |= std::uint64_t(read8(physical + i)) << (8U * (done + i));
      }
      done += chunk;
    }
    return result;
  }
  void write_linear(std::uint64_t address, unsigned bytes, std::uint64_t value) {
    // A single byte has no second address to preflight. write8 still handles
    // MMIO, A20, the Ether window, RAM preparation and rollback.
    if (bytes == 1) {
      write8(translate(address, Access::Write), std::uint8_t(value));
      return;
    }
    std::array<std::uint64_t, 8> physical{};
    if (bytes == 0 || bytes > physical.size() || address > UINT64_MAX - (bytes - 1))
      fail("invalid write width", FaultCode::InvalidInstruction);
    const bool page_local = bytes <= 0x1000U - unsigned(address & 0xfffU);
    const auto translated = page_local ? translate(address, Access::Write) : 0;
    if (page_local && bytes > 1) {
      if (bulk_memory_range(translated, bytes, true)) {
        write_ram_word(bus_address(translated), bytes, value);
        return;
      }
      if (bytes == 4 && write_mmio(translated, std::uint32_t(value), mmio_write32_hook)) return;
      if (bytes == 8 && write_mmio(translated, value, mmio_write64_hook)) return;
    }
    // Resolve one translation per touched page, then validate every physical
    // byte before committing any guest write. This preserves the previous
    // all-or-nothing preflight semantics across page boundaries.
    unsigned done = 0;
    while (done < bytes) {
      const auto linear = address + done;
      const auto first_physical = page_local ? translated : translate(linear, Access::Write);
      const unsigned chunk = std::min<unsigned>(bytes - done, 0x1000U - unsigned(linear & 0xfffU));
      for (unsigned i = 0; i < chunk; ++i) {
        physical[done + i] = first_physical + i;
        if (!mmio_at(physical[done + i])) (void)physical_index(physical[done + i]);
      }
      done += chunk;
    }
    bool contiguous=true,ram_only=true;
    for (unsigned i=0;i<bytes;++i) if (mmio_at(physical[i])) ram_only=false;
    if (ram_only) {
      const auto first=physical_index(physical[0]);
      for(unsigned i=1;i<bytes;++i)
        if(physical_index(physical[i])!=first+i)contiguous=false;
      if(contiguous)memory.prepare_write(first,bytes);
      else for(unsigned i=0;i<bytes;++i)memory.prepare_write(physical_index(physical[i]),1);
    }
    for (unsigned i = 0; i < bytes; ++i)
      write8(physical[i], std::uint8_t(value >> (8U * i)));
  }
  std::uint64_t read_segment(unsigned segment, std::uint64_t offset, unsigned bytes, Access access = Access::Read) {
    return read_linear(segment_linear(segment, offset, bytes, access), bytes, access);
  }
  void write_segment(unsigned segment, std::uint64_t offset, unsigned bytes, std::uint64_t value) {
    write_linear(segment_linear(segment, offset, bytes, Access::Write), bytes, value);
  }
  unsigned width() const { return is_long_mode() && (rex_ & 8) ? 8 : op32_ ? 4 : 2; }
  unsigned address_width() const { return is_long_mode() ? (addr32_ ? 4 : 8) : addr32_ ? 4 : 2; }
  unsigned stack_operand_width() const { return is_long_mode() ? (operand_override_ && !(rex_ & 8) ? 2 : 8) : width(); }
  unsigned stack_address_width() const { return is_long_mode() ? 8 : cache_[SS].big ? 4 : 2; }
  std::uint64_t code_mask() const { return is_long_mode() ? UINT64_MAX : cache_[CS].big ? 0xffffffffULL : 0xffffULL; }
  static std::uint64_t mask(unsigned bytes) { return bytes == 8 ? UINT64_MAX : ((std::uint64_t{1} << (8U * bytes)) - 1); }
  static std::uint64_t reverse_bytes(std::uint64_t value, unsigned bytes) {
    std::uint64_t reversed = 0;
    for (unsigned i = 0; i < bytes; ++i) {
      reversed = (reversed << 8) | (value & 0xffU);
      value >>= 8;
    }
    return reversed;
  }
  static std::uint64_t sign_bit(unsigned bytes) { return std::uint64_t{1} << (8U * bytes - 1); }
  static std::int64_t signed_value(std::uint64_t value, unsigned bytes) {
    const std::uint64_t v = value & mask(bytes);
    if (bytes == 8) return (v & sign_bit(8)) ? -1 - std::int64_t(~v) : std::int64_t(v);
    return (v & sign_bit(bytes)) ? std::int64_t(v) - (std::int64_t{1} << (8 * bytes)) : std::int64_t(v);
  }
  bool can_reuse_long_code_page(unsigned bytes) const noexcept {
    const auto offset = unsigned(cursor_ & 0xfffU);
    return !decoded_.empty() && instruction_page_.reusable &&
        instruction_page_.linear == cursor_ - offset && bytes <= 0x1000U - offset &&
        instruction_page_.memory_epoch == memory.page_table_epoch() &&
        (cr0 & 0x80000000U) && is_long_mode();
  }
  bool can_fetch_flat_unpaged_immediate(unsigned bytes) const {
    const auto& code = cache_[CS];
    return (cr0 & 0x80000001U) == 1 && !(efer & 0x400U) && a20_enabled &&
        code.valid && code.code && code.big && !code.expand_down && !code.base &&
        cursor_ <= code.limit && bytes - 1 <= code.limit - cursor_ &&
        bytes <= 0x1000U - unsigned(cursor_ & 0xfffU) && bulk_ram_range(cursor_, bytes);
  }

  std::uint8_t fetch_ram_code_byte(std::uint64_t physical) {
    if (const auto* data = instruction_bytes_.find(physical, 1)) return *data;
    if (decoded_.empty() && instruction_page_.tracked && is_long_mode()) {
      // Copy only an already mapped, resident RAM span. The next instruction
      // reads its own bytes, including any changes made by guest writes or DMA.
      if (const auto* data = memory.resident_ram_span(physical, InstructionBytes::kCapacity)) {
        std::memcpy(instruction_bytes_.bytes.data(), data, InstructionBytes::kCapacity);
        instruction_bytes_.physical = physical;
        instruction_bytes_.valid = true;
        return instruction_bytes_.bytes[0];
      }
    }
    return memory.read_byte(physical);
  }
  std::uint8_t fetch8() {
    const BootScalarTiming::Scope sample(boot_scalar_timing_, BootTimePart::Decode);
    if (decoded_.size() >= 15) fail("instruction exceeds 15 bytes", FaultCode::InvalidInstruction);
    if (can_reuse_long_code_page(1)) {
      const auto value = fetch_ram_code_byte(bus_address(instruction_page_.physical | (cursor_ & 0xfffU)));
      ++instruction_page_hits;
      ++cursor_;
      decoded_.push_back(value);
      return value;
    }
    const auto linear = segment_linear(CS, cursor_, 1, Access::Execute);
    auto physical = linear;
    bool reusable = false;
    if (cr0 & 0x80000000U) {
      const auto page = linear & ~std::uint64_t{0xfff};
      if (!decoded_.empty() && instruction_page_.reusable && instruction_page_.linear == page &&
          instruction_page_.memory_epoch == memory.page_table_epoch()) {
        physical = instruction_page_.physical | (linear & 0xfffU);
        ++instruction_page_hits;
      } else {
        bool ordinary_page;
        physical = translate_instruction(linear, ordinary_page);
      }
      reusable = instruction_page_.reusable;
    }
    const auto value = reusable ? fetch_ram_code_byte(bus_address(physical)) : read8(physical);
    ++cursor_; decoded_.push_back(value);
    return value;
  }
  std::uint64_t consume_immediate(const std::uint8_t* data, unsigned bytes) {
    decoded_.insert(decoded_.end(), data, data + bytes);
    cursor_ += bytes;
    return little_endian_word(data, bytes);
  }
  std::uint64_t immediate(unsigned bytes) {
    const bool can_fetch_block = bytes >= 2 && bytes <= 8 && decoded_.size() + bytes <= 15;
    if (can_fetch_block && can_reuse_long_code_page(bytes)) {
      // The opcode already established a readable executable RAM page.
      // Page crossings and overlength encodings keep byte-precise fetches.
      const BootScalarTiming::Scope sample(boot_scalar_timing_, BootTimePart::Decode);
      const auto physical = bus_address(instruction_page_.physical | (cursor_ & 0xfffU));
      std::array<std::uint8_t, 8> buffer;
      const auto* data = instruction_bytes_.find(physical, bytes);
      if (!data) data = memory.resident_ram_span(physical, bytes);
      if (!data) {
        memory.read_block(physical, buffer.data(), bytes);
        data = buffer.data();
      }
      instruction_page_hits += bytes;
      return consume_immediate(data, bytes);
    }
    if (can_fetch_block && can_fetch_flat_unpaged_immediate(bytes)) {
      const BootScalarTiming::Scope sample(boot_scalar_timing_, BootTimePart::Decode);
      std::array<std::uint8_t, 8> buffer;
      if (memory.try_read_present_ram_block(cursor_, buffer.data(), bytes))
        return consume_immediate(buffer.data(), bytes);
    }
    std::uint64_t value = 0;
    for (unsigned i = 0; i < bytes; ++i) value |= std::uint64_t(fetch8()) << (8 * i);
    return value;
  }
  std::uint64_t arithmetic_immediate(unsigned bytes) {
    return bytes == 8 ? std::uint64_t(signed_value(immediate(4), 4)) : immediate(bytes);
  }
  std::uint64_t get_reg(unsigned r, unsigned bytes) const {
    check_register(r);
    if (bytes == 1) return rex_ ? regs[r] & 0xffU : reg8(r);
    return regs[r] & mask(bytes);
  }
  void put_reg(unsigned r, unsigned bytes, std::uint64_t value) {
    check_register(r);
    if (bytes == 1 && rex_) regs[r] = (regs[r] & ~std::uint64_t{0xff}) | (value & 0xffU);
    else if (bytes == 1) set_reg8(r, std::uint8_t(value));
    else if (bytes == 2) set_reg16(r, std::uint16_t(value));
    else regs[r] = value & mask(bytes);  // 32-bit register writes zero the upper half.
  }
  unsigned data_segment(unsigned fallback = DS) const {
    return override_ < 0 ? fallback : unsigned(override_);
  }
  ModRM modrm(int prefetched = -1) {
    const BootScalarTiming::Scope sample(boot_scalar_timing_, BootTimePart::Decode);
    const auto encoded = prefetched < 0 ? fetch8() : unsigned(prefetched);
    const unsigned mod = encoded >> 6, group = (encoded >> 3) & 7, rm = encoded & 7;
    const unsigned reg = group + ((rex_ & 4) ? 8 : 0), rm_reg = rm + ((rex_ & 1) ? 8 : 0);
    if (mod == 3) return {reg, Operand{true, rm_reg, DS, 0, false, false}, group};
    std::uint64_t offset = 0;
    unsigned default_segment = DS;
    bool uses_esp = false, rip_relative = false;
    if (address_width() == 2) {
      switch (rm) {
        case 0: offset = reg16(EBX) + reg16(ESI); break;
        case 1: offset = reg16(EBX) + reg16(EDI); break;
        case 2: offset = reg16(EBP) + reg16(ESI); default_segment = SS; break;
        case 3: offset = reg16(EBP) + reg16(EDI); default_segment = SS; break;
        case 4: offset = reg16(ESI); break;
        case 5: offset = reg16(EDI); break;
        case 6:
          if (mod == 0) offset = immediate(2);
          else { offset = reg16(EBP); default_segment = SS; }
          break;
        case 7: offset = reg16(EBX); break;
      }
      if (mod == 1) offset += std::uint64_t(signed_value(immediate(1), 1));
      if (mod == 2) offset += immediate(2);
      offset &= 0xffffU;
    } else {
      if (rm == 4) {
        const auto sib = fetch8();
        const unsigned scale = sib >> 6, index = ((sib >> 3) & 7) + ((rex_ & 2) ? 8 : 0);
        const unsigned base_low = sib & 7, base = base_low + ((rex_ & 1) ? 8 : 0);
        if (index != 4) offset += regs[index] << scale;
        if (base_low == 5 && mod == 0) offset += std::uint64_t(signed_value(immediate(4), 4));
        else {
          offset += regs[base];
          if (base_low == ESP || base_low == EBP) default_segment = SS;
          uses_esp = base == ESP;
        }
      } else if (rm == 5 && mod == 0) {
        offset = std::uint64_t(signed_value(immediate(4), 4)); rip_relative = is_long_mode();
      } else { offset = regs[rm_reg]; if (rm == EBP) default_segment = SS; }
      if (mod == 1) offset += std::uint64_t(signed_value(immediate(1), 1));
      if (mod == 2) offset += std::uint64_t(signed_value(immediate(4), 4));
    }
    offset &= mask(address_width());
    return {reg, Operand{false, 0, data_segment(default_segment), offset, uses_esp, rip_relative}, group};
  }
  std::uint64_t operand_offset(const Operand& operand) const {
    return (operand.offset + (operand.rip_relative ? cursor_ : 0)) & mask(address_width());
  }
  std::uint64_t get(const Operand& operand, unsigned bytes) {
    return operand.is_register ? get_reg(operand.index, bytes)
        : read_segment(operand.segment, operand_offset(operand), bytes);
  }
  void put(const Operand& operand, unsigned bytes, std::uint64_t value) {
    if (operand.is_register) put_reg(operand.index, bytes, value);
    else write_segment(operand.segment, operand_offset(operand), bytes, value);
  }
  void require_lock_destination(const Operand& operand, bool modifies_memory = true) const {
    if (lock_prefix_ && (operand.is_register || !modifies_memory))
      fail("LOCK requires a writable memory destination", FaultCode::InvalidInstruction);
  }
  AtomicRam atomic_ram(std::uint64_t address, unsigned bytes) {
    AtomicRam indices{};
    // The single-vCPU board ticks between instructions. Resolve all page and
    // bus addresses before reading the operand, using write-sense access for RMW.
    for (unsigned done = 0; done < bytes;) {
      const auto linear = address + done;
      const auto physical = translate(linear, Access::Write);
      const auto chunk = std::min(bytes - done, 0x1000U - unsigned(linear & 0xfffU));
      for (unsigned i = 0; i < chunk; ++i) {
        const auto bus = physical + i;
        if (mmio_at(bus))
          fail("atomic memory operation on MMIO is unsupported", FaultCode::UnsupportedState);
        const auto index = physical_index(bus);
        if (index >= memory.window_base() && index - memory.window_base() < memory.window_bytes())
          fail("atomic memory operation on the Ether window is unsupported", FaultCode::UnsupportedState);
        indices[done + i] = index;
      }
      done += chunk;
    }
    return indices;
  }
  std::uint64_t read_atomic_ram(const AtomicRam& indices, unsigned offset, unsigned bytes) const {
    std::uint64_t value = 0;
    for (unsigned i = 0; i < bytes; ++i)
      value |= std::uint64_t(memory.read_byte(indices[offset + i])) << (8U * i);
    return value;
  }
  void write_atomic_ram(const AtomicRam& indices, unsigned offset, unsigned bytes,
                        std::uint64_t value) {
    for (unsigned i = 0; i < bytes; ++i) {
      const auto index = indices[offset + i];
      const auto previous = memory.read_byte(index);
      const auto next = std::uint8_t(value >> (8U * i));
      if (previous == next) continue;
      journal_.push_back({index, {previous}, 1});
      memory.write_byte(index, next);
    }
  }
  template<class Update>
  void modify_operand(const Operand& operand, unsigned bytes, Update update,
                      bool implicit_atomic = false) {
    if (!operand.is_register && (lock_prefix_ || implicit_atomic)) {
      const auto address = segment_linear(operand.segment, operand_offset(operand), bytes, Access::Write);
      const auto indices = atomic_ram(address, bytes);
      write_atomic_ram(indices, 0, bytes, update(read_atomic_ram(indices, 0, bytes)));
    } else {
      put(operand, bytes, update(get(operand, bytes)));
    }
  }
  void fpu_init() {
    fpu_control=0x037f;fpu_status=0;fpu_tags=0xffff;
    fpu_opcode=fpu_cs=fpu_ds=0;fpu_ip=fpu_dp=0;
    // x87 register data becomes architecturally empty; data bits are stale.
  }
  void fpu_recompute_summary() noexcept {
    if(fpu_status&~fpu_control&0x3fU)fpu_status|=0x8080U;
    else fpu_status&=~std::uint16_t(0x8080U);
  }
  static constexpr std::uint16_t fpu_normalize_control(std::uint16_t word) noexcept {
    return std::uint16_t((word&0x1f3fU)|0x0040U);
  }
  unsigned fpu_top() const {return unsigned((fpu_status>>11)&7U);}
  unsigned fpu_slot(unsigned logical) const {return (fpu_top()+logical)&7U;}
  unsigned fpu_tag(unsigned slot) const {return (fpu_tags>>(2*slot))&3U;}
  void fpu_tag_set(unsigned slot,unsigned tag) {
    fpu_tags=std::uint16_t((fpu_tags&~(3U<<(2*slot)))|((tag&3U)<<(2*slot)));
  }
  static std::uint64_t ext_significand(const Extended80& value) {
    std::uint64_t v=0;for(unsigned i=0;i<8;++i)v|=std::uint64_t(value[i])<<(8*i);
    return v;
  }
  static unsigned ext_biased_exp(const Extended80& value) {
    return unsigned(value[8])|((unsigned(value[9])&0x7fU)<<8);
  }
  static unsigned classify_ext(const Extended80& value) {
    const auto exp=ext_biased_exp(value);
    const auto sig=ext_significand(value);
    if(!exp&&!sig)return 1U; // zero
    if(exp==0x7fff||!exp||!(sig&(1ULL<<63)))return 2U; // special
    return 0U; // valid finite normal
  }
  // IEEE binary32 / binary64 -> 80-bit extended is always exact. Decode
  // exponent and fraction directly, independent of whether Android's
  // long double is IEEE binary128 or the x86 host's extended80 format.
  static Extended80 extended_from_ieee(std::uint64_t raw,unsigned width) {
    if(width!=4&&width!=8)
      throw std::runtime_error("x87 FLD IEEE source width invalid");
    const unsigned frac_bits=width==4?23U:52U;
    const unsigned exp_bits=width==4?8U:11U;
    const int bias=width==4?127:1023;
    const auto frac_mask=(std::uint64_t{1}<<frac_bits)-1U;
    const auto exp_mask=(1U<<exp_bits)-1U;
    const auto fraction=raw&frac_mask;
    const auto exponent=unsigned((raw>>frac_bits)&exp_mask);
    const auto sign=((raw>>(frac_bits+exp_bits))&1U)!=0;
    std::uint64_t significand=0;
    unsigned extended_exp=0;
    if(exponent==exp_mask) {
      extended_exp=0x7fff;
      significand=(1ULL<<63)|(fraction<<(63-frac_bits));
    }else if(exponent||fraction) {
      int e=exponent?int(exponent)-bias:1-bias;
      significand=(exponent?(1ULL<<frac_bits):0ULL)|fraction;
      if(!exponent)
        while(!(significand&(1ULL<<frac_bits))) {
          significand<<=1;--e;
        }
      extended_exp=unsigned(e+16383);
      significand<<=(63-frac_bits);
    }
    Extended80 out{};
    for(unsigned byte=0;byte<8;++byte)
      out[byte]=std::uint8_t(significand>>(byte*8));
    out[8]=std::uint8_t(extended_exp);
    out[9]=std::uint8_t((extended_exp>>8)|(sign?0x80U:0U));
    return out;
  }
  static Extended80 x87_indefinite() {
    Extended80 value{};
    value[7]=0xc0;value[8]=0xff;value[9]=0xff;
    return value; // sign=1, exponent=all ones, QNaN integer/quiet bits
  }
  void fpu_stack_fault(bool overflow) {
    // Native x87 preserves a deferred IE+SF fault when unmasked. C1 reflects
    // overflow (1) versus underflow (0). The TOP remains unchanged until
    // a masked stack operation commits; #MF may later be raised by FWAIT.
    fpu_status=std::uint16_t((fpu_status&~0x0200U)|0x0041U|
                              (overflow?0x0200U:0U));
    if(!(fpu_control&1U))fpu_status|=0x8080U; // ES+B
  }
  void fpu_arithmetic_result(const x87_numeric::Result& result, unsigned slot, bool pop) {
    using namespace x87_numeric;
    fpu_status=std::uint16_t((fpu_status&~0x0200U) | (result.rounded_up?0x0200U:0U) |
                             result.exceptions);
    const auto unmasked=result.exceptions&~fpu_control&0x3fU;
    if(unmasked) fpu_status|=0x8080U; // ES+B; the next waiting instruction raises #MF.
    // Invalid operands and division by zero leave the destination unchanged.
    // Range exceptions with x87 register destinations use a biased exponent.
    if(unmasked&(Invalid|Denormal|DivideByZero)) return;
    x87[slot]=result.value;
    fpu_tag_set(slot,classify_ext(result.value));
    if(pop) fpu_retire_pop();
  }
  void fpu_arithmetic(unsigned group,const Extended80& lhs,const Extended80& rhs,
                      unsigned slot,bool pop=false,bool memory_denormal=false) {
    if(((fpu_control>>8)&3U)==1U) fail("reserved x87 PC=01",FaultCode::UnsupportedState);
    fpu_arithmetic_result(x87_numeric::arithmetic(group,lhs,rhs,fpu_control,memory_denormal),slot,pop);
  }
  void fpu_sqrt() {
    if(((fpu_control>>8)&3U)==1U) fail("reserved x87 PC=01",FaultCode::UnsupportedState);
    fpu_arithmetic_result(x87_numeric::square_root(fpu_peek(),fpu_control),fpu_slot(0),false);
  }
  void fpu_push(Extended80 value) {
    const auto top=(fpu_top()+7U)&7U;
    if(fpu_tag(top)!=3U) {
      fpu_stack_fault(true);
      if(!(fpu_control&1U))return; // unmasked: no TOP/data update
      value=x87_indefinite(); // masked: push Intel indefinite 80-bit
    } else fpu_status=std::uint16_t(fpu_status&~0x0200U);
    x87[top]=value;
    fpu_tag_set(top,classify_ext(value));
    fpu_status=std::uint16_t((fpu_status&~0x3800U)|(top<<11));
  }
  Extended80 fpu_peek(unsigned logical=0) const {
    const auto slot=fpu_slot(logical);
    if(fpu_tag(slot)==3U)
      fail("x87 stack underflow exception handling not implemented",FaultCode::UnsupportedState);
    return x87[slot];
  }
  void require_fpu() const {
    if(cr0&0xcU)fail("x87 CR0.TS/EM device unavailable",FaultCode::DeviceNotAvailable);
  }
#include "x86_x87_state.inc"
  static std::uint16_t load16(const std::array<std::uint8_t,512>& src,unsigned off) {
    return std::uint16_t(src[off])|(std::uint16_t(src[off+1])<<8);
  }
  static std::uint32_t load32(const std::array<std::uint8_t,512>& src,unsigned off) {
    std::uint32_t result=0;
    for(unsigned i=0;i<4;++i)result|=std::uint32_t(src[off+i])<<(i*8);
    return result;
  }
  static std::uint64_t load64(const std::array<std::uint8_t,512>& src,unsigned off) {
    return std::uint64_t(load32(src,off))|(std::uint64_t(load32(src,off+4))<<32);
  }
  static void store16(std::array<std::uint8_t,512>& dst,unsigned off,std::uint16_t value) {
    dst[off]=std::uint8_t(value);dst[off+1]=std::uint8_t(value>>8);
  }
  static void store32(std::array<std::uint8_t,512>& dst,unsigned off,std::uint32_t value) {
    for(unsigned i=0;i<4;++i)dst[off+i]=std::uint8_t(value>>(8*i));
  }
  static void store64(std::array<std::uint8_t,512>& dst,unsigned off,std::uint64_t value) {
    store32(dst,off,std::uint32_t(value));store32(dst,off+4,std::uint32_t(value>>32));
  }
  void fxstate(const Operand& memory_operand,bool restore) {
    require_memory(memory_operand);
    require_fpu();
    // With OSFXSR clear the x87 image is still available. This CPU profile
    // omits the implementation-dependent XMM and MXCSR fields in that mode.
    const bool save_simd = (cr4 & 0x200U) != 0;
    const auto access=restore?Access::Read:Access::Write;
    const auto address=segment_linear(memory_operand.segment,operand_offset(memory_operand),512,access);
    if(address&15U)fail("FXSAVE/FXRSTOR require 16-byte aligned memory",FaultCode::ProtectionFault);
    // The architecture checks all 512 bytes, including the software tail.
    // Preflight both pages exactly once before accessing the state image.
    std::array<std::size_t,512> indices{};
    for(unsigned offset=0;offset<indices.size();) {
      const auto linear=address+offset;
      const auto physical=translate(linear,access);
      const auto count=std::min(unsigned(indices.size())-offset,0x1000U-unsigned(linear&0xfffU));
      for(unsigned i=0;i<count;++i) {
        const auto bus=physical+i;
        if(mmio_at(bus))fail("FXSAVE/FXRSTOR requires RAM",FaultCode::UnsupportedState);
        const auto index=physical_index(bus);
        if(index>=memory.window_base() && index-memory.window_base()<memory.window_bytes())
          fail("FXSAVE/FXRSTOR cannot access the Ether window",FaultCode::UnsupportedState);
        indices[offset+i]=index;
      }
      offset+=count;
    }
    std::array<std::uint8_t,512> buffer{};
    if(restore) {
      for(unsigned i=0;i<(save_simd?416U:160U);++i) {
        if(!save_simd&&i>=24&&i<32)continue;
        buffer[i]=memory.read_byte(indices[i]);
      }
      const auto candidate_mxcsr=save_simd?load32(buffer,24):mxcsr;
      if(save_simd&&(candidate_mxcsr&~kMxcsrMask))
        fail("FXRSTOR reserved MXCSR bit",FaultCode::ProtectionFault);
      // Parse and validate entire image before committing any CPU state.
      const auto new_control=fpu_normalize_control(load16(buffer,0));
      const auto new_status=load16(buffer,2);
      const auto abridged=buffer[4];
      const auto new_opcode=std::uint16_t(load16(buffer,6)&0x7ffU);
      const bool wide_pointers=is_long_mode()&&(rex_&8);
      const auto new_ip=wide_pointers?load64(buffer,8):load32(buffer,8);
      const auto new_dp=wide_pointers?load64(buffer,16):load32(buffer,16);
      const auto new_cs=wide_pointers?std::uint16_t{0}:load16(buffer,12);
      const auto new_ds=wide_pointers?std::uint16_t{0}:load16(buffer,20);
      std::array<Extended80,8> new_regs{};
      std::uint16_t new_tags=0xffff;
      // FXSAVE stores DATA in logical ST(0..7) order, while FTW bits
      // describe PHYSICAL R(0..7) tags. Recover the physical data slots
      // using the TOP field from the saved x87 status word.
      const auto new_top=(new_status>>11)&7U;
      for(unsigned i=0;i<8;++i) {
        const unsigned physical=(new_top+i)&7U;
        for(unsigned j=0;j<10;++j)
          new_regs[physical][j]=buffer[32+16*i+j];
      }
      for(unsigned physical=0;physical<8;++physical)
        if(abridged&(1U<<physical))
          new_tags=std::uint16_t(
              (new_tags&~(3U<<(2*physical)))|
              (classify_ext(new_regs[physical])<<(2*physical)));

      std::array<std::array<std::uint8_t,16>,16> new_xmm=xmm;
      if(save_simd)
        for(unsigned i=0;i<xmm_count();++i)
          for(unsigned j=0;j<16;++j)new_xmm[i][j]=buffer[160+16*i+j];
      fpu_control=new_control;fpu_status=new_status;fpu_tags=new_tags;
      fpu_recompute_summary();
      fpu_opcode=new_opcode;fpu_ip=new_ip;fpu_dp=new_dp;
      fpu_cs=new_cs;fpu_ds=new_ds;x87=new_regs;
      mxcsr=candidate_mxcsr;xmm=new_xmm;
    }else{
      store16(buffer,0,fpu_control);store16(buffer,2,fpu_status);
      for(unsigned i=0;i<8;++i)
        if(fpu_tag(i)!=3U)buffer[4]|=std::uint8_t(1U<<i);
      store16(buffer,6,fpu_opcode&0x7ffU);
      const bool wide_pointers=is_long_mode()&&(rex_&8);
      if(wide_pointers){
        store64(buffer,8,fpu_ip);store64(buffer,16,fpu_dp);
      }else {
        store32(buffer,8,std::uint32_t(fpu_ip));store16(buffer,12,fpu_cs);
        store32(buffer,16,std::uint32_t(fpu_dp));store16(buffer,20,fpu_ds);
      }
      if(save_simd) {
        store32(buffer,24,mxcsr);store32(buffer,28,kMxcsrMask);
      }
      // X87 saved data ST(i) is LOGICAL, not the physical R(i)
      // position indicated by the separate abridged tag mask.
      for(unsigned i=0;i<8;++i)
        for(unsigned j=0;j<10;++j)
          buffer[32+16*i+j]=x87[fpu_slot(i)][j];
      if(save_simd)
        for(unsigned i=0;i<xmm_count();++i)
          for(unsigned j=0;j<16;++j)buffer[160+16*i+j]=xmm[i][j];
      // Intel reserves bytes 464-511 for software; never overwrite them.
      for(unsigned i=0;i<464;++i) {
        if(!save_simd&&((i>=24&&i<32)||(i>=160&&i<416)))continue;
        write8(indices[i],buffer[i]);
      }
    }
  }
  unsigned xmm_count() const {return is_long_mode()?16U:8U;}
  void require_xmm(unsigned index) const {
    if(index>=xmm_count())fail("XMM register index unavailable",FaultCode::InvalidInstruction);
  }
  void require_sse_state() const {
    if(!(cr4&0x200U))
      fail("SSE2 requires CR4.OSFXSR",FaultCode::InvalidInstruction);
    if(cr0&0x4U)
      fail("SSE2 disabled by CR0.EM",FaultCode::InvalidInstruction);
    if(cr0&0x8U)
      fail("SSE2 task-switched CR0.TS",FaultCode::DeviceNotAvailable);
  }
  void sha_extension(unsigned opcode_map, unsigned opcode);
  void aes_extension(unsigned opcode_map, unsigned opcode);
#if defined(MUNDO_X_PC_ETHER_NEXT)
  bool try_ether_next(const ModRM& operands) {
    if (!ether_next_native_host() || !ether_next_enabled_ ||
        !operands.rm.is_register || !is_long_mode() || override_ >= 0 ||
        address_override_ || lock_prefix_ || step_trace_hook || irq_trace_hook)
      return false;
    // The caller already validated this specific SSE2 register opcode and
    // its architectural state. Reuse the bytes fetched for this instruction.
    // Cpu::step still owns RIP, retirement, rollback, and device boundaries.
    mundo_x::ether_next::Guard guard;
    guard.sse2_enabled = true;
    guard.osfxsr = (cr4 & 0x200U) != 0;
    guard.cr0_em = (cr0 & 4U) != 0;
    guard.cr0_ts = (cr0 & 8U) != 0;
    guard.single_step = flag(TF);
    if (!ether_next_cache_.execute(decoded_, xmm, guard)) return false;
    ++ether_next_native_instructions_;
    return true;
  }
#endif
  std::array<std::uint8_t,16> read_xmm_operand(const Operand& m,bool aligned) {
    if(m.is_register){require_xmm(m.index);return xmm[m.index];}
    const auto address=segment_linear(m.segment,operand_offset(m),16,Access::Read);
    if(aligned&&(address&15U))fail("aligned SSE2 operand requires 16-byte alignment",FaultCode::ProtectionFault);
    std::array<std::uint8_t,16> result{};
    if (result.size() <= MemoryFabric::kPageSize - (address % MemoryFabric::kPageSize)) {
      const auto physical = translate(address, Access::Read);
      if (bulk_ram_range(physical, result.size())) {
        memory.read_block(bus_address(physical), result.data(), result.size());
        return result;
      }
    }
    for(unsigned i=0;i<16;++i)result[i]=std::uint8_t(read_linear(address+i,1));
    return result;
  }
  void write_xmm_operand(const Operand& m,const std::array<std::uint8_t,16>& value,bool aligned) {
    if(m.is_register){require_xmm(m.index);xmm[m.index]=value;return;}
    const auto address=segment_linear(m.segment,operand_offset(m),16,Access::Write);
    if(aligned&&(address&15U))fail("aligned SSE2 operand requires 16-byte alignment",FaultCode::ProtectionFault);
    if (value.size() <= MemoryFabric::kPageSize - (address % MemoryFabric::kPageSize) &&
        (!(cr0 & 0x80000000U) || can_cache_translations())) {
      const auto physical = translate(address, Access::Write);
      if (!memory.may_touch_page_tables(bus_address(physical), value.size()) &&
          try_write_ram_block(physical, value.data(), value.size())) return;
    }
    // Preflight the entire destination before the first guest byte write.
    for(unsigned i=0;i<16;++i){
      const auto p=translate(address+i,Access::Write);
      if(mmio_at(p))fail("128-bit SSE2 MMIO write unsupported",FaultCode::UnsupportedState);
      (void)physical_index(p);
    }
    for(unsigned i=0;i<16;++i)write_linear(address+i,1,value[i]);
  }
  void masked_store(const std::array<std::uint8_t,16>& data,
                    const std::array<std::uint8_t,16>& mask_bytes,unsigned bytes) {
    const auto segment=override_>=0?unsigned(override_):DS;
    const auto address=segment_linear(segment,get_reg(EDI,address_width()),bytes,Access::Write);
    std::array<std::uint64_t,16> physical{};
    // Match the modelled Intel behavior: even masked-off addresses are
    // checked, but only selected bytes reach the memory bus as stores.
    for(unsigned done=0;done<bytes;){
      const auto linear=address+done;
      const auto first=translate(linear,Access::Write);
      const auto count=std::min(bytes-done,0x1000U-unsigned(linear&0xfffU));
      for(unsigned i=0;i<count;++i){
        const auto bus=first+i;
        physical[done+i]=bus;
        if(mask_bytes[done+i]&0x80U){
          if(mmio_at(bus))
            fail("masked SIMD store cannot write MMIO",FaultCode::UnsupportedState);
          (void)physical_index(bus);
        }
      }
      done+=count;
    }
    for(unsigned i=0;i<bytes;++i)
      if(mask_bytes[i]&0x80U)memory.prepare_write(physical_index(physical[i]),1);
    for(unsigned i=0;i<bytes;++i)
      if(mask_bytes[i]&0x80U)write8(physical[i],data[i]);
  }
  static std::uint64_t packed_lane(const std::array<std::uint8_t,16>& value,
                                   unsigned offset,unsigned size) {
    std::uint64_t result=0;
    for(unsigned i=0;i<size;++i)result|=std::uint64_t(value[offset+i])<<(8*i);
    return result;
  }
  static void packed_set(std::array<std::uint8_t,16>& value,
                         unsigned offset,unsigned size,std::uint64_t bits) {
    for(unsigned i=0;i<size;++i)value[offset+i]=std::uint8_t(bits>>(8*i));
  }
  // The host rounding environment is borrowed for ONE guest operation and
  // restored even on exceptions. Volatile arithmetic forces a runtime FP op
  // at -O2; oracle tests compare status/results to real x86 hardware.
  struct HostRound {
    std::fenv_t saved{};
    explicit HostRound(std::uint32_t csr) {
      if(std::feholdexcept(&saved)!=0)
        throw std::runtime_error("host non-trapping floating environment unavailable");
      const int mode=((csr>>13)&3U)==0?FE_TONEAREST:
                     ((csr>>13)&3U)==1?FE_DOWNWARD:
                     ((csr>>13)&3U)==2?FE_UPWARD:FE_TOWARDZERO;
      if(std::fesetround(mode)!=0) {
        (void)std::fesetenv(&saved);
        throw std::runtime_error("host IEEE rounding mode unsupported");
      }
      // Compute with gradual underflow. Guest DAZ/FTZ are applied explicitly.
#if defined(__SSE__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 1)
      _mm_setcsr(_mm_getcsr()&~0x8040U); // MXCSR FTZ and DAZ.
#elif defined(__aarch64__) && (defined(__GNUC__) || defined(__clang__))
      std::uint64_t control=0;
      asm volatile("mrs %0, fpcr":"=r"(control)::"memory");
      control&=~((1ULL<<24)|3ULL); // FPCR FZ, AH and FIZ.
      asm volatile("msr fpcr, %0"::"r"(control):"memory");
#endif
    }
    ~HostRound() noexcept {(void)std::fesetenv(&saved);}
    std::uint32_t status() const {
      const int f=std::fetestexcept(FE_ALL_EXCEPT);
      return ((f&FE_INVALID)?1U:0U)|((f&FE_DIVBYZERO)?4U:0U)|
             ((f&FE_OVERFLOW)?8U:0U)|((f&FE_UNDERFLOW)?16U:0U)|
             ((f&FE_INEXACT)?32U:0U);
    }
  };
  static double fp64_from_bits(std::uint64_t bits) {
    double result{};std::memcpy(&result,&bits,sizeof(result));return result;
  }
  static std::uint64_t fp64_bits(double value) {
    std::uint64_t bits{};std::memcpy(&bits,&value,sizeof(bits));return bits;
  }
  static bool fp64_subnormal(std::uint64_t raw) {
    return (raw&0x7ff0000000000000ULL)==0 &&
           (raw&0x000fffffffffffffULL)!=0;
  }
  static bool fp64_nan(std::uint64_t raw) {
    return (raw&0x7ff0000000000000ULL)==0x7ff0000000000000ULL &&
           (raw&0x000fffffffffffffULL)!=0;
  }
  static bool fp64_snan(std::uint64_t raw) {
    return fp64_nan(raw) && !(raw&(1ULL<<51));
  }
  static std::uint32_t fp32_bits(float value) {
    std::uint32_t bits{};std::memcpy(&bits,&value,sizeof(bits));return bits;
  }
  static std::uint32_t sse_approximate_lane(std::uint32_t raw,bool rsqrt) {
    const auto sign=raw&0x80000000U;
    const auto magnitude=raw&0x7fffffffU;
    if(magnitude>0x7f800000U)return raw|0x00400000U;
    if(magnitude<0x00800000U)return sign|0x7f800000U; // Signed zero or denormal.
    if(rsqrt&&sign)return 0xffc00000U;
    if(magnitude==0x7f800000U)return sign;
    float value;
    std::memcpy(&value,&raw,sizeof(value));
    // The architectural accuracy bound does not prescribe a lookup table.
    // Round using nearest regardless of guest MXCSR and discard host flags.
    HostRound nearest(0x1f80);
    volatile double input=value;
    volatile float approximate=static_cast<float>(1.0/(rsqrt?std::sqrt(input):input));
    const auto result=fp32_bits(approximate);
    return (result&0x7f800000U)?result:sign; // RCP always flushes tiny results.
  }
  void sse_approximate(unsigned opcode) {
    if(operand_override_||(repeat_&&repeat_!=0xf3))
      fail("invalid reciprocal SSE prefix",FaultCode::InvalidInstruction);
    require_sse_state();
    const auto m=modrm();require_xmm(m.reg);
    const bool scalar=repeat_==0xf3,rsqrt=opcode==0x52;
    auto result=xmm[m.reg];
    if(scalar)packed_set(result,0,4,sse_approximate_lane(sse32_source(m.rm),rsqrt));
    else {
      const auto source=read_xmm_operand(m.rm,true);
      for(unsigned offset=0;offset<16;offset+=4)
        packed_set(result,offset,4,sse_approximate_lane(std::uint32_t(packed_lane(source,offset,4)),rsqrt));
    }
    xmm[m.reg]=result;
  }
  static bool fp32_denormal(std::uint32_t raw) {
    return (raw&0x7f800000U)==0 && (raw&0x007fffffU)!=0;
  }
  static bool fp32_nan(std::uint32_t raw) {
    return (raw&0x7f800000U)==0x7f800000U && (raw&0x007fffffU)!=0;
  }
  static bool fp32_snan(std::uint32_t raw) {
    return fp32_nan(raw) && !(raw&0x00400000U);
  }
  std::uint32_t fp32_apply_daz(std::uint32_t raw) const {
    return (mxcsr&0x40U)&&fp32_denormal(raw) ? raw&0x80000000U : raw;
  }
  static std::uint32_t fp32_order_key(std::uint32_t raw) {
    constexpr std::uint32_t sign=0x80000000U;
    if((raw&~sign)==0)raw=0;
    return (raw&sign)?~raw:(raw^sign);
  }
  static std::uint64_t fp64_order_key(std::uint64_t raw) {
    // For ordered operands the sign-adjusted bit pattern sorts numerically.
    // The two signed zeros compare equal.
    constexpr auto sign=0x8000000000000000ULL;
    if((raw&~sign)==0)raw=0;
    return (raw&sign)?~raw:(raw^sign);
  }
  std::uint64_t fp64_apply_daz(std::uint64_t raw) const {
    if((mxcsr&0x40U)&&fp64_subnormal(raw))
      return raw&0x8000000000000000ULL;
    return raw;
  }
  void simd_status(std::uint32_t flags) {
    flags&=0x3fU;
    // These exceptions are detected before the rounded result is formed.
    const auto unmasked=flags&~(mxcsr>>7);
    if(unmasked&7U)flags&=7U;
    if(!flags)return;
    mxcsr|=flags;
    if(unmasked) {
      pending_simd_flags_|=flags;
      if(!(cr4&0x400U))
        fail("unmasked SSE2 exception requires CR4.OSXMMEXCPT (#UD)",
             FaultCode::InvalidInstruction);
      fail("unmasked SSE2 SIMD floating point exception (#XM)",
           FaultCode::SimdFloatingPoint);
    }
  }
  std::uint64_t sse64_source(const Operand& source) {
    if(source.is_register){
      require_xmm(source.index);
      return packed_lane(xmm[source.index],0,8);
    }
    return read_segment(source.segment,operand_offset(source),8);
  }
  std::uint32_t sse32_source(const Operand& source) {
    if(source.is_register){require_xmm(source.index);return std::uint32_t(packed_lane(xmm[source.index],0,4));}
    return std::uint32_t(get(source,4));
  }
  template<typename Float>
  Float compute_simd_float(unsigned opcode,volatile Float a,volatile Float b) {
    switch(opcode) {
      case 0x58:{volatile Float result=a+b;return result;}
      case 0x5c:{volatile Float result=a-b;return result;}
      case 0x59:{volatile Float result=a*b;return result;}
      case 0x5e:{volatile Float result=a/b;return result;}
      case 0x51:{volatile Float result=std::sqrt(b);return result;}
      default:fail("unsupported SSE floating-point operation",FaultCode::UnsupportedOpcode);
    }
  }
  template<typename Bits>
  static std::pair<Bits,int> simd_normalized(Bits magnitude) {
    constexpr bool single=sizeof(Bits)==4;
    constexpr unsigned shift=single?23:52;
    constexpr int bias=single?127:1023;
    constexpr auto fraction=(Bits{1}<<shift)-1;
    auto exponent=int(magnitude>>shift);
    if(!exponent) {
      exponent=1;
      while(!(magnitude&(Bits{1}<<shift))){magnitude<<=1;--exponent;}
    }
    return {(Bits(bias)<<shift)|(magnitude&fraction),exponent-bias};
  }
  template<typename Float, typename Bits>
  Bits simd_float_op(unsigned opcode,Bits left_raw,Bits right_raw,std::uint32_t& status) {
    constexpr bool single=sizeof(Bits)==4;
    constexpr Bits sign=Bits{1}<<(sizeof(Bits)*8-1);
    constexpr Bits quiet=Bits{1}<<(single?22:51);
    constexpr Bits indefinite=static_cast<Bits>(single?0xffc00000ULL:0xfff8000000000000ULL);
    constexpr Bits min_normal=Bits{1}<<(single?23:52);
    constexpr Bits infinity=static_cast<Bits>(single?0x7f800000ULL:0x7ff0000000000000ULL);
    const auto nan=[](Bits raw) { if constexpr(single)return fp32_nan(raw);else return fp64_nan(raw); };
    const auto denormal=[](Bits raw) { if constexpr(single)return fp32_denormal(raw);else return fp64_subnormal(raw); };
    const auto order=[](Bits raw) { if constexpr(single)return fp32_order_key(raw);else return fp64_order_key(raw); };
    const auto daz=[&](Bits raw) { return (mxcsr&0x40U)&&denormal(raw)?raw&~(sign-1):raw; };
    left_raw=opcode==0x51?0:daz(left_raw);
    right_raw=daz(right_raw);
    const bool minmax=opcode==0x5d||opcode==0x5f;
    const bool left_nan=nan(left_raw),right_nan=nan(right_raw);
    if(left_nan||right_nan) {
      if(minmax||(left_nan&&!(left_raw&quiet))||(right_nan&&!(right_raw&quiet)))status|=1U;
      // MIN/MAX select the second operand unchanged. Arithmetic quiets
      // the first NaN in operand order, preserving its sign and payload.
      if(minmax)return right_raw;
      return (left_nan?left_raw:right_raw)|quiet;
    }
    const auto left_magnitude=left_raw&~sign,right_magnitude=right_raw&~sign;
    if(opcode==0x51&&(right_raw&sign)&&right_magnitude) {
      status|=1U;return indefinite; // Invalid precedes denormal on a negative root.
    }
    if(opcode==0x5e&&left_magnitude&&left_magnitude<infinity&&!right_magnitude) {
      status|=4U;return ((left_raw^right_raw)&sign)|infinity; // Divide-by-zero suppresses DE.
    }
    const bool denormal_source=denormal(left_raw)||denormal(right_raw);
    if(denormal_source) {
      status|=2U;
      if(!(mxcsr&(1U<<8)))return indefinite; // Unmasked DE precedes arithmetic.
    }
    if(minmax) {
      const auto l=order(left_raw),r=order(right_raw);
      if(l==r)return right_raw;
      return opcode==0x5d?(l<r?left_raw:right_raw):
                             (l>r?left_raw:right_raw);
    }
    Float left{},right{},rounded{};
    std::memcpy(&left,&left_raw,sizeof(left));
    std::memcpy(&right,&right_raw,sizeof(right));
    std::uint32_t result_status=0;
    {
      HostRound rounding(mxcsr);
      rounded=compute_simd_float(opcode,left,right);
      result_status=rounding.status();
    }
    if(result_status&1U) {
      status|=result_status;
      return indefinite;
    }
    Bits bits{};std::memcpy(&bits,&rounded,sizeof(bits));
    const auto magnitude=bits&~sign;
    bool tiny=magnitude<min_normal&&(magnitude||(result_status&16U));
    std::uint32_t normal_precision=result_status&32U;
    const bool near_tiny=magnitude<=min_normal&&(magnitude||(result_status&16U));
    const bool overflow_traps=(result_status&8U)&&!(mxcsr&(1U<<10));
    if((near_tiny||overflow_traps)&&(result_status&32U)&&
       (opcode==0x59||opcode==0x5e||overflow_traps)) {
      // Intel detects tininess from the arithmetic rounded at its precision
      // with an unbounded exponent. Rescale the original significands to a
      // portable normal operation, avoiding host underflow/tininess policy.
      constexpr int bias=single?127:1023;
      constexpr unsigned shift=single?23:52;
      auto l=simd_normalized(left_magnitude),r=simd_normalized(right_magnitude);
      if(opcode==0x58||opcode==0x5c) {
        // Overflowing finite sums cannot be produced by a zero plus a
        // representable operand. Uniform rescaling preserves their sum.
        const auto maximum=std::max(l.second,r.second);
        const auto scale=[&](auto& value) {
          const auto exponent=std::max(1,bias+value.second-maximum);
          value.first=(value.first&(min_normal-1))|(Bits(exponent)<<shift);
        };
        scale(l);scale(r);
      }
      const auto lbits=l.first|(left_raw&sign),rbits=r.first|(right_raw&sign);
      Float a{},b{};
      std::memcpy(&a,&lbits,sizeof(a));std::memcpy(&b,&rbits,sizeof(b));
      HostRound rounding(mxcsr);
      volatile Float normal=compute_simd_float(opcode,a,b);
      const Float normal_value=normal;
      Bits normalized{};std::memcpy(&normalized,&normal_value,sizeof(normalized));
      if(near_tiny) {
        const auto exponent=int((normalized&~sign)>>shift)-bias+l.second+
                            (opcode==0x59?r.second:-r.second);
        tiny=exponent<1-bias;
      }
      normal_precision=rounding.status()&32U;
    }
    if(overflow_traps)result_status=(result_status&~32U)|normal_precision;
    result_status&=~16U;
    if(tiny&&!(mxcsr&(1U<<11))) {
      result_status=(result_status&~32U)|16U|normal_precision;
    }else if((mxcsr&0x8000U)&&tiny) {
      bits&=sign;
      result_status|=16U|32U;
    }else if(tiny&&(result_status&32U))result_status|=16U;
    status|=result_status;
    return bits;
  }
  void sse_float(unsigned opcode) {
    if(operand_override_&&repeat_)
      fail("conflicting SSE floating-point prefixes",FaultCode::InvalidInstruction);
    const bool scalar=repeat_!=0;
    const bool single=repeat_==0xf3 || (!scalar&&!operand_override_);
    const unsigned n=single?4:8;
    require_sse_state();
    const auto m=modrm();
    require_xmm(m.reg);
    const auto before=xmm[m.reg];
    auto result=before;
    std::uint32_t aggregated_status=0;
    std::array<std::uint8_t,16> source{};
    if(!scalar)source=read_xmm_operand(m.rm,true);
    else if(m.rm.is_register){require_xmm(m.rm.index);source=xmm[m.rm.index];}
    else packed_set(source,0,n,get(m.rm,n));
    for(unsigned at=0;at<(scalar?n:16U);at+=n) {
      const auto left=packed_lane(before,at,n),right=packed_lane(source,at,n);
      const auto value=single?std::uint64_t(simd_float_op<float>(opcode,std::uint32_t(left),std::uint32_t(right),aggregated_status)):
                              simd_float_op<double>(opcode,left,right,aggregated_status);
      packed_set(result,at,n,value);
    }
    simd_status(aggregated_status);
    xmm[m.reg]=result;
  }
  std::uint64_t sse2_fp64_to_integer(std::uint64_t raw,unsigned bytes,
                                    bool truncate,std::uint32_t& status) {
    // These conversions honor DAZ without raising a denormal-operand
    // exception. Rounding a nonzero subnormal to an integer raises PE.
    raw=fp64_apply_daz(raw);
    if((raw&0x7ff0000000000000ULL)!=0x7ff0000000000000ULL) {
      HostRound mode(mxcsr);
      const auto value=fp64_from_bits(raw);
      volatile double input=value;
      volatile double rounded=truncate?std::trunc(input):std::rint(input);
      const double limit=bytes==8?0x1p63:0x1p31;
      if(rounded>=-limit && rounded<limit) {
        if(rounded!=value)status|=32U;
        return std::uint64_t(static_cast<std::int64_t>(rounded));
      }
    }
    status|=1U;
    return std::uint64_t{1}<<(8*bytes-1); // Integer indefinite.
  }
  void sse2_scalar_misc(unsigned opcode) {
    require_sse_state();
    const auto m=modrm();
    const bool compare=opcode==0x2e||opcode==0x2f;
    if(compare) {
      if(repeat_)fail("invalid UCOMIS/COMIS prefix",FaultCode::InvalidInstruction);
      require_xmm(m.reg);
      std::uint32_t status=0;
      bool unordered,equal,less,signaling,denormal;
      if(operand_override_) {
        const auto left=fp64_apply_daz(packed_lane(xmm[m.reg],0,8));
        const auto right=fp64_apply_daz(sse64_source(m.rm));
        unordered=fp64_nan(left)||fp64_nan(right);
        signaling=fp64_snan(left)||fp64_snan(right);
        denormal=fp64_subnormal(left)||fp64_subnormal(right);
        equal=fp64_order_key(left)==fp64_order_key(right);
        less=fp64_order_key(left)<fp64_order_key(right);
      }else {
        const auto left=fp32_apply_daz(std::uint32_t(packed_lane(xmm[m.reg],0,4)));
        const auto right=fp32_apply_daz(sse32_source(m.rm));
        unordered=fp32_nan(left)||fp32_nan(right);
        signaling=fp32_snan(left)||fp32_snan(right);
        denormal=fp32_denormal(left)||fp32_denormal(right);
        equal=fp32_order_key(left)==fp32_order_key(right);
        less=fp32_order_key(left)<fp32_order_key(right);
      }
      if(!unordered&&denormal)status|=2U;
      if(unordered&&(opcode==0x2f||signaling))status|=1U;
      simd_status(status);
      eflags&=~std::uint32_t(CF|PF|AF|ZF|SF|OF);
      set_flag(ZF,unordered||equal);set_flag(PF,unordered);set_flag(CF,unordered||less);
      return;
    }
    if(!repeat_||operand_override_)
      fail("scalar SSE conversion requires F2 or F3",FaultCode::UnsupportedOpcode);
    const bool single=repeat_==0xf3;
    if(opcode==0x2a) { // CVTSI2SS/CVTSI2SD
      require_xmm(m.reg);
      const unsigned bytes=is_long_mode()&&(rex_&8U)?8U:4U;
      const auto integer=signed_value(get(m.rm,bytes),bytes);
      std::uint32_t status=0;
      std::uint64_t result=0;
      {
        HostRound mode(mxcsr);
        volatile std::int64_t input=integer;
        if(single) {
          volatile float converted=static_cast<float>(input);
          result=fp32_bits(converted);
        }else {
          volatile double converted=static_cast<double>(input);
          result=fp64_bits(converted);
        }
        status|=mode.status();
      }
      simd_status(status);
      packed_set(xmm[m.reg],0,single?4:8,result);
      return;
    }
    if(opcode==0x2c||opcode==0x2d) { // CVTT/CVT SS/SD to a GPR.
      const unsigned bytes=is_long_mode()&&(rex_&8U)?8U:4U;
      std::uint32_t status=0;
      const auto converted=single?sse_fp32_to_integer(sse32_source(m.rm),bytes,opcode==0x2c,status):
          sse2_fp64_to_integer(sse64_source(m.rm),bytes,opcode==0x2c,status);
      simd_status(status);
      put_reg(m.reg,bytes,converted);
      return;
    }
    fail("unsupported SSE2 scalar conversion",FaultCode::UnsupportedOpcode);
  }
  static std::uint64_t fp32_promote(std::uint32_t raw) {
    constexpr auto fraction_mask=0x007fffffU;
    const auto sign=std::uint64_t(raw&0x80000000U)<<32;
    const auto exponent=(raw>>23)&0xffU;
    auto fraction=raw&fraction_mask;
    if(exponent==0xffU)
      return sign|0x7ff0000000000000ULL|(std::uint64_t(fraction)<<29);
    if(exponent)
      return sign|(std::uint64_t(exponent+896U)<<52)|(std::uint64_t(fraction)<<29);
    if(!fraction)return sign;
    unsigned exp=897;
    while(!(fraction&0x00800000U)){fraction<<=1;--exp;}
    return sign|(std::uint64_t(exp)<<52)|(std::uint64_t(fraction&fraction_mask)<<29);
  }
  std::uint64_t sse_fp32_to_integer(std::uint32_t raw,unsigned bytes,
                                     bool truncate,std::uint32_t& status) {
    return sse2_fp64_to_integer(fp32_promote(fp32_apply_daz(raw)),bytes,truncate,status);
  }
  std::uint64_t sse2_widen_fp32(std::uint32_t raw,std::uint32_t& status) const {
    raw=fp32_apply_daz(raw);
    const auto promoted=fp32_promote(raw);
    if(fp32_snan(raw)) {
      status|=1U;
      return promoted|(1ULL<<51);
    }
    if(fp32_denormal(raw))status|=2U;
    return promoted;
  }
  std::uint32_t sse2_narrow_fp64(std::uint64_t raw,std::uint32_t& status) {
    raw=fp64_apply_daz(raw);
    const auto sign=std::uint32_t((raw>>32)&0x80000000U);
    if(fp64_nan(raw)) {
      if(fp64_snan(raw))status|=1U;
      return sign|0x7fc00000U|std::uint32_t((raw>>29)&0x003fffffU);
    }
    if(fp64_subnormal(raw))status|=2U;
    std::uint32_t result=0;
    std::uint32_t flags=0;
    {
      HostRound mode(mxcsr);
      volatile double source=fp64_from_bits(raw);
      volatile float rounded=static_cast<float>(source);
      result=fp32_bits(rounded);
      flags=mode.status();
    }
    if((flags&8U)&&!(mxcsr&(1U<<10))) {
      // The unmasked result keeps binary32 precision with an unbounded
      // exponent. Losing only exponent range does not signal precision.
      flags=(flags&~32U)|((raw&0x1fffffffU)?32U:0U);
    }
    constexpr auto single_min_normal=0x3810000000000000ULL;
    const auto magnitude=raw&0x7fffffffffffffffULL;
    if(magnitude&&magnitude<single_min_normal) {
      // x86 tests tininess after rounding to 24 significant bits with an
      // unbounded exponent, before applying the binary32 subnormal range.
      const auto rc=(mxcsr>>13)&3U;
      const bool away=(rc==1&&sign)||(rc==2&&!sign);
      const bool tiny=rc==0?magnitude<0x380ffffff0000000ULL:
                      away?magnitude<=0x380fffffe0000000ULL:true;
      flags&=~16U;
      if(tiny&&!(mxcsr&(1U<<11))) {
        // Unmasked underflow reports only precision lost in the unbounded
        // rounding, independently of rounded bits in the stored format.
        auto normalized=magnitude;
        if(fp64_subnormal(raw)) {
          while(!(normalized&(1ULL<<52)))normalized<<=1;
        }
        flags=(flags&~32U)|16U|((normalized&0x1fffffffU)?32U:0U);
      }else if(tiny&&(mxcsr&0x8000U)) {
        result=sign;
        flags|=16U|32U;
      }else if(tiny&&(flags&32U)) {
        flags|=16U;
      }
    }
    status|=flags;
    return result;
  }
  void sse2_convert_precision() { // 0F 5A: binary32/binary64
    if(operand_override_&&repeat_)
      fail("conflicting SSE2 conversion prefixes",FaultCode::InvalidInstruction);
    require_sse_state();
    const auto m=modrm();
    require_xmm(m.reg);
    const bool scalar=repeat_!=0;
    const bool widen=repeat_==0xf3||(!scalar&&!operand_override_);
    auto result=scalar?xmm[m.reg]:std::array<std::uint8_t,16>{};
    std::uint32_t status=0;
    if(widen) {
      const auto source=scalar?sse32_source(m.rm):sse64_source(m.rm);
      packed_set(result,0,8,sse2_widen_fp32(std::uint32_t(source),status));
      if(!scalar)packed_set(result,8,8,sse2_widen_fp32(std::uint32_t(source>>32),status));
    }else if(scalar) {
      packed_set(result,0,4,sse2_narrow_fp64(sse64_source(m.rm),status));
    }else{
      const auto source=read_xmm_operand(m.rm,true);
      for(unsigned lane=0;lane<2;++lane)
        packed_set(result,lane*4,4,sse2_narrow_fp64(packed_lane(source,lane*8,8),status));
    }
    simd_status(status);
    xmm[m.reg]=result;
  }
  void sse2_convert_dword() { // 0F 5B: binary32/signed32
    if(repeat_==0xf2||(operand_override_&&repeat_))
      fail("invalid SSE2 dword conversion prefix",FaultCode::InvalidInstruction);
    require_sse_state();
    const auto m=modrm();
    require_xmm(m.reg);
    const auto source=read_xmm_operand(m.rm,true);
    std::array<std::uint8_t,16> result{};
    std::uint32_t status=0;
    if(!operand_override_&&!repeat_) {
      HostRound mode(mxcsr);
      for(unsigned lane=0;lane<4;++lane) {
        volatile std::int64_t input=signed_value(packed_lane(source,lane*4,4),4);
        volatile float rounded=static_cast<float>(input);
        packed_set(result,lane*4,4,fp32_bits(rounded));
      }
      status=mode.status();
    }else{
      for(unsigned lane=0;lane<4;++lane) {
        const auto raw=std::uint32_t(packed_lane(source,lane*4,4));
        packed_set(result,lane*4,4,sse_fp32_to_integer(raw,4,repeat_==0xf3,status));
      }
    }
    simd_status(status);
    xmm[m.reg]=result;
  }
  void sse2_convert_packed() { // F3 CVTDQ2PD, F2 CVTPD2DQ, 66 CVTTPD2DQ
    const bool dq_to_pd=repeat_==0xf3 && !operand_override_;
    const bool pd_to_dq=repeat_==0xf2 && !operand_override_;
    const bool pd_to_dq_trunc=operand_override_ && repeat_==0;
    if(!dq_to_pd&&!pd_to_dq&&!pd_to_dq_trunc)
      fail("SSE2 packed integer/FP conversion requires F3/F2/66",
           FaultCode::UnsupportedOpcode);
    require_sse_state();
    const auto m=modrm();
    require_xmm(m.reg);
    std::array<std::uint8_t,16> result{};
    if(dq_to_pd) {
      std::uint64_t low=0;
      if(m.rm.is_register) {
        require_xmm(m.rm.index);
        low=packed_lane(xmm[m.rm.index],0,8);
      }else low=get(m.rm,8);
      for(unsigned i=0;i<2;++i) {
        const auto raw=(low>>(i*32))&0xffffffffULL;
        const auto signed_int=(raw&0x80000000ULL)?
            std::int64_t(raw)-0x100000000LL:std::int64_t(raw);
        packed_set(result,i*8,8,fp64_bits(static_cast<double>(signed_int)));
      }
    }else{
      const auto source=read_xmm_operand(m.rm,true);
      std::uint32_t flags=0;
      for(unsigned i=0;i<2;++i) {
        const auto converted=sse2_fp64_to_integer(packed_lane(source,i*8,8),4,
                                                  pd_to_dq_trunc,flags);
        packed_set(result,i*4,4,converted);
      }
      simd_status(flags); // full packed conversion must be atomic on #XM
    }
    xmm[m.reg]=result; // upper64 zero for packed FP->DQ
  }
  void sse_cmp_vector() {
    if(operand_override_&&repeat_)fail("conflicting SSE CMP prefixes",FaultCode::InvalidInstruction);
    const bool scalar=repeat_!=0;
    const bool single=repeat_==0xf3||(!scalar&&!operand_override_);
    const unsigned n=single?4:8;
    require_sse_state();
    const auto m=modrm();
    require_xmm(m.reg);
    // Decode imm8 first: RIP-relative address is based on the next IP.
    const auto predicate=unsigned(immediate(1))&7U;
    const auto before=xmm[m.reg];
    auto result=before;
    std::array<std::uint8_t,16> source{};
    if(scalar)packed_set(source,0,n,single?sse32_source(m.rm):sse64_source(m.rm));
    else source=read_xmm_operand(m.rm,true);
    std::uint32_t status=0;
    const bool signaling=(predicate==1U||predicate==2U||
                          predicate==5U||predicate==6U);
    for(unsigned off=0;off<(scalar?n:16U);off+=n){
      bool unordered,snan,denormal;
      std::uint64_t a,b;
      if(single) {
        const auto left=fp32_apply_daz(std::uint32_t(packed_lane(before,off,n)));
        const auto right=fp32_apply_daz(std::uint32_t(packed_lane(source,off,n)));
        unordered=fp32_nan(left)||fp32_nan(right);
        snan=fp32_snan(left)||fp32_snan(right);
        denormal=fp32_denormal(left)||fp32_denormal(right);
        a=fp32_order_key(left);b=fp32_order_key(right);
      }else {
        const auto left=fp64_apply_daz(packed_lane(before,off,n));
        const auto right=fp64_apply_daz(packed_lane(source,off,n));
        unordered=fp64_nan(left)||fp64_nan(right);
        snan=fp64_snan(left)||fp64_snan(right);
        denormal=fp64_subnormal(left)||fp64_subnormal(right);
        a=fp64_order_key(left);b=fp64_order_key(right);
      }
      if(!unordered&&denormal)status|=2U;
      if((unordered&&signaling)||snan)status|=1U;
      bool matching=false;
      switch(predicate){
        case 0:matching=!unordered&&a==b;break;          // EQ
        case 1:matching=!unordered&&a<b;break;           // LT
        case 2:matching=!unordered&&a<=b;break;          // LE
        case 3:matching=unordered;break;                 // UNORD
        case 4:matching=unordered||a!=b;break;           // NEQ
        case 5:matching=unordered||!(a<b);break;          // NLT
        case 6:matching=unordered||!(a<=b);break;         // NLE
        case 7:matching=!unordered;break;                // ORD
      }
      packed_set(result,off,n,matching?UINT64_MAX:0);
    }
    simd_status(status); // all lanes first, then exception before commit
    xmm[m.reg]=result;
  }
  static void shift_packed_lanes(std::array<std::uint8_t,16>& value,
                                 unsigned bytes, std::uint64_t count, unsigned operation,
                                 unsigned vector_bytes = 16) {
    const unsigned bits = 8U * bytes;
    const auto lane_mask = mask(bytes);
    // /2 = logical right, /4 = arithmetic right, /6 = logical left.
    if (operation == 4) count = std::min<std::uint64_t>(count, bits - 1);
    else if (count >= bits) { value.fill(0); return; }
    if (count == 0) return;
    for (unsigned offset = 0; offset < vector_bytes; offset += bytes) {
      const auto lane = packed_lane(value, offset, bytes);
      auto shifted = operation == 6 ? lane << count : lane >> count;
      if (operation == 4 && (lane & sign_bit(bytes)))
        shifted |= lane_mask ^ (lane_mask >> count);
      packed_set(value, offset, bytes, shifted);
    }
  }
  void sse_integer_shift_immediate(unsigned opcode) {
    if (!operand_override_ || repeat_)
      fail("packed integer immediate shift requires 66", FaultCode::UnsupportedOpcode);
    require_sse_state();
    const auto m = modrm();
    const bool byte_shift = opcode == 0x73 && (m.group == 3 || m.group == 7);
    const bool lane_shift = m.group == 2 || m.group == 6 || (opcode != 0x73 && m.group == 4);
    if (!m.rm.is_register || (!byte_shift && !lane_shift))
      fail("invalid packed integer immediate shift", FaultCode::InvalidInstruction);
    require_xmm(m.rm.index);
    const auto count = unsigned(immediate(1));
    auto& dest = xmm[m.rm.index];
    if (!byte_shift) {
      shift_packed_lanes(dest, 2U << (opcode - 0x71U), count, m.group);
      return;
    }
    const auto source = dest;
    for (unsigned i = 0; i < 16; ++i) {
      const int src = m.group == 3 ? int(i) + int(count) : int(i) - int(count);
      dest[i] = src >= 0 && src < 16 ? source[unsigned(src)] : 0;
    }
  }
  void sse_integer(unsigned opcode) {
    if(!operand_override_||repeat_)
      fail("packed integer SSE2 requires 66 prefix",FaultCode::UnsupportedOpcode);
    require_sse_state();
    const auto m=modrm();require_xmm(m.reg);
#if defined(MUNDO_X_PC_ETHER_NEXT)
    switch (opcode) {
      case 0xdb: case 0xdf: case 0xeb: // PAND/PANDN/POR
      case 0xfc: case 0xfd: case 0xfe: case 0xd4: // PADD
      case 0xf8: case 0xf9: case 0xfa: case 0xfb: // PSUB
        if (try_ether_next(m)) return;
        break;
      default: break;
    }
#endif
    xmm[m.reg]=packed_integer_result<16>(opcode,xmm[m.reg],read_xmm_operand(m.rm,true));
  }
  template<unsigned vector_bytes>
  std::array<std::uint8_t,16> packed_integer_result(unsigned opcode,
        const std::array<std::uint8_t,16>& lhs,const std::array<std::uint8_t,16>& rhs) {
    static_assert(vector_bytes == 8 || vector_bytes == 16);
    constexpr unsigned half=vector_bytes/2;
    auto result=lhs;
    switch(opcode){
      case 0xdb: case 0xdf: case 0xeb: case 0xef: { // PAND, PANDN, POR, PXOR
        for(unsigned i=0;i<vector_bytes;++i)
          result[i]=opcode==0xdb?std::uint8_t(lhs[i]&rhs[i]):
                    opcode==0xdf?std::uint8_t(~lhs[i]&rhs[i]):
                                     opcode==0xeb?std::uint8_t(lhs[i]|rhs[i]):
                                     std::uint8_t(lhs[i]^rhs[i]);
        break;
      }
      case 0x60: case 0x61: case 0x62: case 0x6c:
      case 0x68: case 0x69: case 0x6a: case 0x6d: { // PUNPCK low/high
        const bool high=(opcode==0x68||opcode==0x69||opcode==0x6a||opcode==0x6d);
        const unsigned size=(opcode==0x60||opcode==0x68)?1U:
                            (opcode==0x61||opcode==0x69)?2U:
                            (opcode==0x62||opcode==0x6a)?4U:8U;
        const unsigned first=high?half:0U;
        for(unsigned i=0;i<half/size;++i){
          for(unsigned j=0;j<size;++j) {
            result[(2*i)*size+j]=lhs[first+i*size+j];
            result[(2*i+1)*size+j]=rhs[first+i*size+j];
          }
        }
        break;
      }
      case 0x63: case 0x67: case 0x6b: { // PACKSSWB, PACKUSWB, PACKSSDW.
        const unsigned bytes = opcode == 0x6b ? 2U : 1U;
        const auto low = opcode == 0x67 ? 0 : -(std::int64_t{1} << (8U * bytes - 1));
        const auto high = opcode == 0x67 ? 255 : -low - 1;
        for (unsigned lane = 0; lane < half / bytes; ++lane) {
          const auto at = lane * bytes;
          const auto l = signed_value(packed_lane(lhs, at * 2, bytes * 2), bytes * 2);
          const auto r = signed_value(packed_lane(rhs, at * 2, bytes * 2), bytes * 2);
          packed_set(result, at, bytes, std::uint64_t(std::clamp(l, low, high)));
          packed_set(result, at + half, bytes, std::uint64_t(std::clamp(r, low, high)));
        }
        break;
      }
      case 0xd8: case 0xd9: case 0xdc: case 0xdd:
      case 0xe8: case 0xe9: case 0xec: case 0xed: { // Saturating PADD/PSUB.
        const unsigned bytes = (opcode & 1U) + 1;
        const bool is_signed = (opcode & 0x20U) != 0;
        const bool subtract = (opcode & 4U) == 0;
        const auto low = is_signed ? -(std::int64_t{1} << (8U * bytes - 1)) : 0;
        const auto high = is_signed ? -low - 1 : std::int64_t(mask(bytes));
        for (unsigned at = 0; at < vector_bytes; at += bytes) {
          const auto left = packed_lane(lhs, at, bytes), right = packed_lane(rhs, at, bytes);
          const auto l = is_signed ? signed_value(left, bytes) : std::int64_t(left);
          const auto r = is_signed ? signed_value(right, bytes) : std::int64_t(right);
          const auto answer = std::clamp(subtract ? l - r : l + r, low, high);
          packed_set(result, at, bytes, std::uint64_t(answer));
        }
        break;
      }
      case 0xd5: case 0xe4: case 0xe5: { // PMULLW, PMULHUW, PMULHW.
        for (unsigned at = 0; at < vector_bytes; at += 2) {
          const auto l = packed_lane(lhs, at, 2), r = packed_lane(rhs, at, 2);
          const auto product = opcode == 0xe5
              ? std::uint64_t(signed_value(l, 2) * signed_value(r, 2)) : l * r;
          packed_set(result, at, 2, opcode == 0xd5 ? product : product >> 16);
        }
        break;
      }
      case 0xf4: { // PMULUDQ multiplies even dwords into qwords.
        for (unsigned at = 0; at < vector_bytes; at += 8)
          packed_set(result, at, 8, packed_lane(lhs, at, 4) * packed_lane(rhs, at, 4));
        break;
      }
      case 0xf5: { // PMADDWD wraps the sum of two signed word products.
        for (unsigned at = 0; at < vector_bytes; at += 4) {
          const auto first = signed_value(packed_lane(lhs, at, 2), 2) *
                             signed_value(packed_lane(rhs, at, 2), 2);
          const auto second = signed_value(packed_lane(lhs, at + 2, 2), 2) *
                              signed_value(packed_lane(rhs, at + 2, 2), 2);
          packed_set(result, at, 4, std::uint64_t(first + second));
        }
        break;
      }
      case 0xda: case 0xde: case 0xea: case 0xee: { // PMINUB, PMAXUB, PMINSW, PMAXSW.
        const unsigned bytes = (opcode & 0x20U) ? 2U : 1U;
        const bool maximum = (opcode & 4U) != 0;
        for (unsigned at = 0; at < vector_bytes; at += bytes) {
          const auto left = packed_lane(lhs, at, bytes), right = packed_lane(rhs, at, bytes);
          const auto l = bytes == 2 ? signed_value(left, bytes) : std::int64_t(left);
          const auto r = bytes == 2 ? signed_value(right, bytes) : std::int64_t(right);
          packed_set(result, at, bytes, std::uint64_t(maximum ? std::max(l, r) : std::min(l, r)));
        }
        break;
      }
      case 0xe0: case 0xe3: { // PAVGB/PAVGW round the unsigned mean upward.
        const unsigned bytes = (opcode & 1U) + 1;
        for (unsigned at = 0; at < vector_bytes; at += bytes) {
          const auto l = packed_lane(lhs, at, bytes), r = packed_lane(rhs, at, bytes);
          packed_set(result, at, bytes, (l + r + 1) / 2);
        }
        break;
      }
      case 0xf6: { // PSADBW writes one zero-extended sum per qword.
        for (unsigned at = 0; at < vector_bytes; at += 8) {
          unsigned sum = 0;
          for (unsigned i = at; i < at + 8; ++i)
            sum += lhs[i] >= rhs[i] ? lhs[i] - rhs[i] : rhs[i] - lhs[i];
          packed_set(result, at, 8, sum);
        }
        break;
      }
      case 0xd1: case 0xd2: case 0xd3: // PSRLW/D/Q.
      case 0xe1: case 0xe2:            // PSRAW/D.
      case 0xf1: case 0xf2: case 0xf3: // PSLLW/D/Q.
        shift_packed_lanes(result, 2U << ((opcode & 3U) - 1), packed_lane(rhs, 0, 8),
                           opcode < 0xe0 ? 2 : opcode < 0xf0 ? 4 : 6,vector_bytes);
        break;
      default: { // Packed integer wrapping arithmetic and comparisons.
        const bool is_compare=(opcode>=0x74&&opcode<=0x76)||
                               (opcode>=0x64&&opcode<=0x66);
        const bool is_add=(opcode>=0xfc&&opcode<=0xfe)||opcode==0xd4;
        const bool is_sub=(opcode>=0xf8&&opcode<=0xfa)||opcode==0xfb;
        if(!is_compare&&!is_add&&!is_sub)
          fail("packed SSE2 arithmetic opcode not implemented",FaultCode::UnsupportedOpcode);
        const unsigned size=
          (opcode==0x74||opcode==0x64||opcode==0xfc||opcode==0xf8)?1U:
          (opcode==0x75||opcode==0x65||opcode==0xfd||opcode==0xf9)?2U:
          (opcode==0x76||opcode==0x66||opcode==0xfe||opcode==0xfa)?4U:8U;
        const auto lane_mask=size==8?UINT64_MAX:((1ULL<<(8*size))-1);
        for(unsigned offset=0;offset<vector_bytes;offset+=size){
          const auto l=packed_lane(lhs,offset,size);
          const auto r=packed_lane(rhs,offset,size);
          std::uint64_t next=0;
          if(is_compare) {
            const bool matches=opcode>=0x74?
                l==r:signed_value(l,size)>signed_value(r,size);
            next=matches?lane_mask:0;
          }else next=is_add?l+r:l-r;
          packed_set(result,offset,size,next);
        }
        break;
      }
    }
    return result;
  }
#include "x86_mmx.inc"
#include "x86_sse3.inc"
#include "x86_sse42.inc"
  void require_memory(const Operand& operand) const {
    if (operand.is_register) fail("instruction requires a memory operand", FaultCode::InvalidInstruction);
  }
  void szp(std::uint64_t value, unsigned bytes) {
    value &= mask(bytes);
    set_flag(SF, (value & sign_bit(bytes)) != 0);
    set_flag(ZF, value == 0);
    unsigned parity = value & 0xffU;
    parity ^= parity >> 4; parity ^= parity >> 2; parity ^= parity >> 1;
    set_flag(PF, (parity & 1U) == 0);
  }
  // Group 1: ADD, OR, ADC, SBB, AND, SUB, XOR, CMP.
  std::uint64_t alu(unsigned operation, std::uint64_t a, std::uint64_t b, unsigned bytes) {
    const auto m = mask(bytes), sign = sign_bit(bytes);
    a &= m; b &= m;
    std::uint64_t result;
    if (operation == 1 || operation == 4 || operation == 6) {
      result = operation == 1 ? a | b : operation == 4 ? a & b : a ^ b;
      set_flag(CF, false); set_flag(OF, false);
      // AF is architecturally undefined for logical operations: preserve it.
    } else {
      const unsigned carry = (operation == 2 || operation == 3) && flag(CF) ? 1 : 0;
      const bool subtract = operation == 3 || operation == 5 || operation == 7;
      if (subtract) {
        result = (a - b - carry) & m;
        set_flag(CF, a < b || (carry && a == b));
        set_flag(OF, ((a ^ b) & (a ^ result) & sign) != 0);
      } else {
        const auto partial = a + b, full = partial + carry;
        result = full & m;
        set_flag(CF, bytes == 8 ? (partial < a || full < partial) : full > m);
        set_flag(OF, (~(a ^ b) & (a ^ result) & sign) != 0);
      }
      set_flag(AF, ((a ^ b ^ result) & 0x10U) != 0);
    }
    szp(result, bytes);
    return result;
  }
  bool condition(unsigned cc) const {
    switch (cc) {
      case 0: return flag(OF); case 1: return !flag(OF);
      case 2: return flag(CF); case 3: return !flag(CF);
      case 4: return flag(ZF); case 5: return !flag(ZF);
      case 6: return flag(CF) || flag(ZF); case 7: return !flag(CF) && !flag(ZF);
      case 8: return flag(SF); case 9: return !flag(SF);
      case 10: return flag(PF); case 11: return !flag(PF);
      case 12: return flag(SF) != flag(OF); case 13: return flag(SF) == flag(OF);
      case 14: return flag(ZF) || flag(SF) != flag(OF);
      default: return !flag(ZF) && flag(SF) == flag(OF);
    }
  }
  void jump(std::uint64_t target, unsigned bytes) {
    target &= mask(bytes);
    (void)segment_linear(CS, target, 1, Access::Execute);
    eip = target; ip_written_ = true;
  }
  void relative(std::int64_t displacement, unsigned bytes) {
    jump(cursor_ + std::uint64_t(displacement), is_long_mode() ? 8 : bytes);
  }
  void record_near_call(const NearCall& call) noexcept {
    recent_near_calls_[near_calls_written_] = call;
    near_calls_written_ = (near_calls_written_ + 1) % recent_near_calls_.size();
    near_calls_count_ = std::min(near_calls_count_ + 1, unsigned(recent_near_calls_.size()));
  }
  void near_call(std::uint64_t target, unsigned bytes) {
    const auto return_ip = cursor_ & mask(bytes);
    jump(target, bytes);
    push(return_ip, bytes);
    if (opcode_ == 0xe8) last_relative_call_return_ip_ = return_ip;
    // Only kernel-half calls are needed for the boot fault evidence.
    if ((start_ip_ >> 63) && is_long_mode() && cpl() == 0) {
      record_near_call({start_ip_, eip, return_ip, regs[ESP], {regs[ECX], regs[EDX], regs[R8], regs[R9]}});
    }
  }
  void push(std::uint64_t value, unsigned bytes) {
    const auto n = stack_address_width();
    const auto sp = (get_reg(ESP, n) - bytes) & mask(n);
    write_segment(SS, sp, bytes, value);
    put_reg(ESP, n, sp);
  }
  std::uint64_t pop(unsigned bytes) {
    const auto n = stack_address_width();
    const auto sp = get_reg(ESP, n);
    const auto value = read_segment(SS, sp, bytes);
    put_reg(ESP, n, sp + bytes);
    return value;
  }
  void enter_frame(std::uint16_t allocation, unsigned nesting, unsigned bytes) {
    // Operand size selects the saved frame-pointer slots. SS.B (or long mode)
    // independently selects the stack address width; 67 and segment overrides
    // never redirect these implicit SS accesses. The lexical level is imm8%32,
    // bounding this instruction to at most 32 pushes.
    const auto n = stack_address_width();
    auto previous = get_reg(EBP, n);
    push(get_reg(EBP, bytes), bytes);
    const auto frame = get_reg(ESP, bytes);
    for (unsigned level = 1; level < nesting; ++level) {
      previous = (previous - bytes) & mask(n);
      push(read_segment(SS, previous, bytes), bytes);
    }
    if (nesting != 0) push(frame, bytes);

    const auto sp = (get_reg(ESP, n) - allocation) & mask(n);
    // ENTER validates a write at the final stack pointer even though reserving
    // locals does not write their contents. Keep the probe on the CPU's normal
    // segment/page path, without allocating or modifying the reserved RAM.
    const auto address = segment_linear(SS, sp, bytes, Access::Write);
    for (unsigned i = 0; i < bytes; ++i)
      (void)physical_index(translate(address + i, Access::Write));
    put_reg(EBP, bytes, frame);
    put_reg(ESP, n, sp);
  }
  std::uint64_t index(unsigned r) const { return get_reg(r, address_width()); }
  void put_index(unsigned r, std::uint64_t value) { put_reg(r, address_width(), value); }
  void advance_index(unsigned r, unsigned bytes) {
    put_index(r, index(r) + (flag(DF) ? -std::uint64_t(bytes) : bytes));
  }
  std::uint32_t port_in(std::uint16_t port, unsigned bytes) {
    if (cpl() > ((eflags >> 12) & 3U))
      fail("CPL exceeds IOPL for IN (TSS I/O bitmap not modeled)", FaultCode::ProtectionFault);
    if (!in_hook) fail("IN has no port backend", FaultCode::UnsupportedPort);
    const BootScalarTiming::Scope sample(boot_scalar_timing_, BootTimePart::GuestIo);
    const auto value = in_hook(port, bytes);
    if (!value) fail("IN port not implemented: " + std::to_string(port), FaultCode::UnsupportedPort);
    pending_io_debug_ |= io_breakpoint_mask(port, bytes);
    return *value & mask(bytes);
  }
  void port_out(std::uint16_t port, unsigned bytes, std::uint32_t value) {
    if (cpl() > ((eflags >> 12) & 3U))
      fail("CPL exceeds IOPL for OUT (TSS I/O bitmap not modeled)", FaultCode::ProtectionFault);
    const BootScalarTiming::Scope sample(boot_scalar_timing_, BootTimePart::GuestIo);
    const auto payload = std::uint32_t(value & mask(bytes));
    const bool handled = firmware_out_hook && firmware_out_hook(*this, port, bytes, payload);
    if (!handled && (!out_hook || !out_hook(port, bytes, payload)))
      fail("OUT port not implemented: " + std::to_string(port), FaultCode::UnsupportedPort);
    pending_io_debug_ |= io_breakpoint_mask(port, bytes);
  }
  void restore_flags(std::uint32_t value, unsigned bytes) {
    // POPFD cannot change VM/RF; accepted bits exclude reserved flags.
    std::uint32_t writable = 0x00247fd5U;
    // POPF at CPL3 cannot change IOPL; IF is preserved unless CPL<=IOPL.
    if (cpl() != 0) writable &= ~0x3000U;
    if (cpl() > ((eflags >> 12) & 3U)) writable &= ~IF;
    const auto bits = writable & mask(bytes);
    eflags = (eflags & ~bits) | (value & bits) | 2;
  }
  struct RealInterruptTarget { std::uint16_t cs, ip; };
  RealInterruptTarget real_ivt_target(std::uint8_t vector) {
    const auto offset = std::uint32_t(vector) * 4;
    if (offset + 3 > idtr.limit || idtr.base > UINT64_MAX - offset - 3)
      fail("interrupt vector exceeds real-mode IVT limit", FaultCode::SegmentLimit);
    const auto ip = read16(idtr.base + offset);
    return {read16(idtr.base + offset + 2), ip};
  }
  void dispatch_real_interrupt(RealInterruptTarget target, std::uint64_t resume_ip) {
    // Real-mode IVT delivery saves FLAGS, CS and IP as three words.
    push(eflags, 2); push(segments[CS], 2); push(resume_ip, 2);
    eflags &= ~(IF | TF);
    far_transfer(target.cs, target.ip, 2);
  }
  void interrupt(std::uint8_t vector) {
    if (!is_real_mode()) {
      dispatch_idt(vector, cursor_, IdtSource::SoftwareInterrupt, false, 0);
      return;
    }
    eip = cursor_ & code_mask(); ip_written_ = true;
    if (interrupt_hook) {
      const BootScalarTiming::Scope sample(boot_scalar_timing_, BootTimePart::GuestIo);
      if (interrupt_hook(*this, vector)) return;
    }
    dispatch_real_interrupt(real_ivt_target(vector), eip);
  }

  static SegmentCache null_stack_cache(std::uint16_t selector) noexcept {
    // 64-bit stack addressing ignores SS. Legacy and compatibility
    // code still check the cache, so the null descriptor is unusable.
    SegmentCache stack;
    stack.selector = selector;
    stack.dpl = std::uint8_t(selector & 3U);
    stack.valid = false;
    return stack;
  }

  static int exception_vector(FaultCode code) {
    switch (code) {
      case FaultCode::DivideError: return 0;      // #DE
      case FaultCode::DebugException: return 1;  // #DB
      case FaultCode::InvalidInstruction: return 6;
      case FaultCode::DeviceNotAvailable: return 7; // #NM
      case FaultCode::SimdFloatingPoint: return 19; // #XM/#XF
      case FaultCode::X87FloatingPoint: return 16; // #MF deferred x87 error
      case FaultCode::SegmentNotPresent: return 11; // #NP
      case FaultCode::StackFault: return 12;       // #SS
      case FaultCode::ProtectionFault:
      case FaultCode::SegmentLimit: return 13;    // #GP
      case FaultCode::PageFault: return 14;        // #PF
      default: return -1; // Unsupported opcodes and host/resource failures.
    }
  }
  static bool contributory_exception(int vector) noexcept {
    return vector == 0 || (vector >= 10 && vector <= 13);
  }
  void dispatch_idt(std::uint8_t vector, std::uint64_t resume_ip,
                    IdtSource source, bool has_error, std::uint32_t error) {
    IdtAttempt attempt;
    attempt.source = source;
    attempt.vector = vector;
    attempt.has_error = has_error;
    attempt.stacked_error = error;
    // EFER.LMA selects the IDT format, including for compatibility code.
    attempt.entry_bytes = (efer & 0x400U) ? 16U : 8U;
    try {
      deliver_idt_gate(attempt, resume_ip);
    } catch (const Trap& trap) {
      attempt.failure_vector = exception_vector(trap.code);
      attempt.failure_error = trap.error;
      attempt.failure_address = trap.address;
      remember_idt_failure(attempt, trap.reason.c_str());
      throw;
    } catch (const std::exception& error) {
      remember_idt_failure(attempt, error.what());
      throw;
    }
  }
  void deliver_idt_gate(IdtAttempt& attempt, std::uint64_t resume_ip) {
    const bool software = attempt.source == IdtSource::SoftwareInterrupt;
    const auto external = software ? 0U : 1U;
    const auto idt_error = (std::uint32_t(attempt.vector) << 3) | 2U | external;
    const auto length = attempt.entry_bytes;
    const bool long_gate = length == 16;
    const auto old_cpl = cpl();
    const auto slot = std::uint64_t(attempt.vector) * length;
    if (idtr.base <= UINT64_MAX - slot) attempt.entry_address = idtr.base + slot;
    if (slot + length - 1 > idtr.limit || idtr.base > UINT64_MAX - slot - (length - 1))
      fail("interrupt vector outside guest IDT", FaultCode::ProtectionFault, idt_error);
    const auto address = *attempt.entry_address;
    if (long_gate && (!canonical(address) || !canonical(address + length - 1)))
      fail("noncanonical IDT entry", FaultCode::ProtectionFault);
    {
      SupervisorAccess system(*this);
      if (!long_gate || !try_read_idt_gate(attempt, address)) {
        attempt.low = read_linear(address, 8);
        attempt.bytes_read = 8;
        if (long_gate) {
          attempt.high = read_linear(address + 8, 8);
          attempt.bytes_read = 16;
        }
      }
    }
    const auto low = attempt.low, high = attempt.high;
    const auto selector = std::uint16_t((low >> 16) & 0xffffU);
    const auto ist = unsigned((low >> 32) & 7U);
    const auto reserved = unsigned((low >> 35) & 31U);
    const auto attr = unsigned((low >> 40) & 255U);
    const auto type = attr & 31U;
    const bool gate16 = !long_gate && (type == 6 || type == 7);
    if (!gate16 && type != 0xe && type != 0xf)
      fail("IDT gate is not an interrupt or trap gate for this mode", FaultCode::ProtectionFault, idt_error);
    if (software && old_cpl > ((attr >> 5) & 3U))
      fail("INT gate DPL check failed", FaultCode::ProtectionFault, idt_error);
    if (!(attr & 0x80))
      fail("IDT gate not present", FaultCode::SegmentNotPresent, idt_error);
    if (reserved || (!long_gate && ist) || (long_gate && (high >> 32)))
      fail("IDT gate reserved fields are set", FaultCode::ProtectionFault, idt_error);
    if (!(selector & 0xfffcU))
      fail("IDT gate has a null code selector", FaultCode::ProtectionFault, external);
    const auto target_ip = (low & 0xffffU) | (gate16 ? 0 : ((low >> 48) & 0xffffU) << 16) |
                           ((high & 0xffffffffULL) << 32);
    if (long_gate && !canonical(target_ip))
      fail("noncanonical IDT handler RIP", FaultCode::ProtectionFault);
    const auto target_cache = descriptor(selector);
    if (!target_cache.code || (long_gate && (!target_cache.long_code || target_cache.big)))
      fail("IDT destination is not a compatible code segment", FaultCode::ProtectionFault);
    const auto target_cpl = target_cache.conforming ? old_cpl : unsigned(target_cache.dpl);
    if (target_cache.dpl > old_cpl ||
        target_cpl > old_cpl || (target_cpl != 0 && target_cpl != 3))
      fail("IDT destination privilege transition not supported", FaultCode::ProtectionFault);
    const bool switch_cpl = target_cpl < old_cpl;
    const auto original_cs = segments[CS], original_ss = segments[SS];
    const auto original_rsp = regs[ESP];
    const auto original_flags = eflags;
    const unsigned width = long_gate ? 8U : gate16 ? 2U : 4U;
    if (switch_cpl || (long_gate && ist)) {
      if (!tr.valid) fail("interrupt stack switch needs a loaded TSS", FaultCode::ProtectionFault);
      SupervisorAccess system(*this);
      if (long_gate) {
        const auto tss_offset = ist ? 36U + (ist-1U)*8U : 4U;
        if (tr.limit < tss_offset+7U)
          fail("TSS does not contain the requested 64-bit stack", FaultCode::ProtectionFault);
        const auto new_rsp = read_linear(tr.base+tss_offset,8);
        if (!canonical(new_rsp) || !new_rsp)
          fail("TSS provided a noncanonical or null RSP", FaultCode::ProtectionFault);
        // IA-32e selects a null SS with the handler's RPL on a stack switch.
        segments[SS] = std::uint16_t(target_cpl);
        cache_[SS] = null_stack_cache(segments[SS]);
        regs[ESP] = new_rsp;
      } else {
        const unsigned sp_offset = tr.tss16 ? 2U : 4U;
        const unsigned sp_width = tr.tss16 ? 2U : 4U;
        const auto ss_offset = sp_offset + sp_width;
        if (tr.limit < ss_offset+1)
          fail("TSS does not contain the requested protected-mode stack", FaultCode::ProtectionFault);
        const auto new_sp = read_linear(tr.base+sp_offset,sp_width);
        const auto ss0 = std::uint16_t(read_linear(tr.base+ss_offset,2));
        const auto ss_cache = descriptor(ss0);
        if (!ss_cache.valid || ss_cache.code || !ss_cache.writable ||
            ss_cache.dpl != target_cpl || (ss0 & 3U) != target_cpl)
          fail("TSS stack selector must be writable data for the handler CPL", FaultCode::ProtectionFault);
        segments[SS] = ss0;
        cache_[SS] = ss_cache;
        put_reg(ESP,4,new_sp);
      }
    }
    // The destination stack uses the handler's address size and privilege.
    // For a compatibility-mode source, switch CS before pushing on the
    // 64-bit stack so the pushes do not use that source's 16/32-bit SS cache.
    segments[CS] = std::uint16_t((selector & ~3U) | target_cpl);
    cache_[CS] = target_cache;
    cache_[CS].selector = segments[CS];
    if (long_gate) {
      regs[ESP] &= ~std::uint64_t{15};
      // 64-bit gate pushes SS:RSP even for a same-CPL interrupt.
      push(original_ss,8); push(original_rsp,8);
    } else if (switch_cpl) {
      push(original_ss,width); push(original_rsp,width);
    }
    push(original_flags,width);push(original_cs,width);push(resume_ip,width);
    if (attempt.has_error) push(attempt.stacked_error,width);
    jump(target_ip,width);
    if (type == 6 || type == 0xe) eflags &= ~IF;
    eflags &= ~(TF | 0x34000U); // Clear NT/RF/VM after saving their image.
  }
  bool try_read_idt_gate(IdtAttempt& attempt, std::uint64_t address) {
    if (!page_translation_cache_enabled_ || !a20_enabled || step_trace_hook || irq_trace_hook ||
        (mmio_claim_hook && !mmio_range_claim_hook) || (address & 0xfffU) > 4096 - 16) return false;
    std::uint64_t physical;
    try {
      physical = translate(address, Access::Read, nullptr, true);
    } catch (const std::exception&) {
      return false;
    }
    if (!bulk_ram_range(physical, 16)) return false;
    std::array<std::uint8_t, 16> bytes;
    memory.read_block(bus_address(physical), bytes.data(), bytes.size());
    for (unsigned i = 0; i < 8; ++i) {
      attempt.low |= std::uint64_t(bytes[i]) << (8 * i);
      attempt.high |= std::uint64_t(bytes[i + 8]) << (8 * i);
    }
    attempt.bytes_read = bytes.size();
    ++idt_bulk_reads;
    return true;
  }

  void string_operation(std::uint8_t op);
  void shift(const ModRM& m, unsigned bytes, unsigned count);
  std::uint64_t shift_register_result(unsigned operation, unsigned bytes, unsigned count,
                                      std::uint64_t original);
  void double_shift(const ModRM& m, unsigned bytes, unsigned count, bool left);
  void group3(const ModRM& m, unsigned bytes);
  void group3_wide(unsigned operation, std::uint64_t operand);
  void multiply_signed(unsigned destination, std::uint64_t a, std::uint64_t b, unsigned bytes);
  SegmentCache descriptor(std::uint16_t selector);
  struct TransferDescriptor {
    SegmentCache segment;
    std::uint64_t address;
    unsigned access;
    bool stack;
  };
  static SegmentCache decode_descriptor(std::uint16_t selector, std::uint64_t raw) noexcept;
  TransferDescriptor descriptor_for_transfer(std::uint16_t selector, bool stack = false,
                                               bool allow_system = false);
  void check_transfer_descriptor_present(const TransferDescriptor& descriptor) const;
  void commit_transfer_descriptor(const TransferDescriptor& descriptor);
  void invalidate_outer_data_segments(unsigned target_cpl) noexcept;
  void load_segment(unsigned segment, std::uint16_t selector);
  void far_transfer(std::uint16_t selector, std::uint64_t target, unsigned bytes);
  void far_return(unsigned bytes, std::uint16_t adjustment);
  void indirect_far_branch(const Operand& source, unsigned bytes, bool call);
  void write_cr0(std::uint64_t value);
  void write_cr3(std::uint64_t value);
  void write_cr4(std::uint64_t value);
  void write_msr(std::uint32_t number, std::uint64_t value);
  std::uint64_t read_msr(std::uint32_t number);
  void system_call_segments(std::uint16_t cs, std::uint16_t ss, bool code64);
  void system_call(bool returning);
  [[noreturn]] void page_fault(std::uint64_t address, Access access,
                              bool present, bool reserved, const std::string& reason,
                              bool instruction_fetch_flag = true) const;
  void execute_bmi2(std::uint8_t vex, std::uint8_t map_and_registers);
  void extended();
  bool try_adx(unsigned subopcode);
  void execute(std::uint8_t op);
};

inline Cpu::SegmentCache Cpu::decode_descriptor(std::uint16_t selector, std::uint64_t raw) noexcept {
  const unsigned access = (raw >> 40) & 0xffU, attributes = (raw >> 52) & 15U;
  SegmentCache result;
  result.selector = selector;
  result.base = ((raw >> 16) & 0xffffffU) | ((raw >> 32) & 0xff000000U);
  result.limit = (raw & 0xffffU) | ((raw >> 32) & 0xf0000U);
  if (attributes & 8) result.limit = (result.limit << 12) | 0xfffU;
  result.code = (access & 8) != 0;
  result.dpl = std::uint8_t((access >> 5) & 3U);
  result.conforming = result.code && (access & 4U);
  result.expand_down = !result.code && (access & 4U);
  result.readable = !result.code || (access & 2);
  result.writable = !result.code && (access & 2);
  result.big = (attributes & 4) != 0;
  result.long_code = result.code && (attributes & 2);
  return result;
}

inline Cpu::SegmentCache Cpu::descriptor(std::uint16_t selector) {
  if (selector & 4) fail("LDT selectors are not implemented", FaultCode::UnsupportedState);
  SupervisorAccess system(*this);
  const std::uint32_t offset = selector & 0xfff8U;
  if (!offset || offset + 7 > gdtr.limit)
    fail("selector outside GDT or null code/stack selector", FaultCode::ProtectionFault);
  if (gdtr.base > UINT64_MAX - offset - 7)
    fail("GDT address overflow", FaultCode::ProtectionFault);
  const auto raw = read_linear(gdtr.base + offset, 8);
  const unsigned access = (raw >> 40) & 0xffU, attributes = (raw >> 52) & 15U;
  if (!(access & 0x80)) fail("segment descriptor not present", FaultCode::ProtectionFault);
  if (!(access & 0x10)) fail("system segments, call gates and task switches are not implemented", FaultCode::UnsupportedState);
  const auto result = decode_descriptor(selector, raw);
  // Retain the legacy loader's supported descriptor profile.
  if (result.conforming || result.expand_down)
    fail("conforming code / expand-down segments are not implemented", FaultCode::UnsupportedState);
  if ((result.long_code && result.big) || (!result.code && (attributes & 2)))
    fail("invalid segment L/D attributes", FaultCode::ProtectionFault);
  if (result.long_code && !(efer & 0x400))
    fail("64-bit code descriptor requires active IA-32e paging", FaultCode::ProtectionFault);
  // Loading a segment sets its accessed bit. This write obeys paging/WP.
  if (!(access & 1)) write_linear(gdtr.base + offset + 5, 1, access | 1U);
  return result;
}

inline Cpu::TransferDescriptor Cpu::descriptor_for_transfer(std::uint16_t selector, bool stack,
                                                              bool allow_system) {
  const auto error = selector & 0xfffcU;
  if (error == 0) fail("null far transfer selector", FaultCode::ProtectionFault);
  const bool local = (selector & 4U) != 0;
  const auto base = local ? ldtr.base : gdtr.base;
  const auto limit = local ? ldtr.limit : gdtr.limit;
  const auto offset = selector & 0xfff8U;
  if ((local && !ldtr.valid) || offset + 7 > limit || base > UINT64_MAX - offset - 7 ||
      !canonical(base + offset) || !canonical(base + offset + 7))
    fail("far transfer selector outside descriptor table", FaultCode::ProtectionFault, error);
  const auto address = base + offset;
  SupervisorAccess system(*this);
  const auto raw = read_linear(address, 8);
  const auto access = unsigned((raw >> 40) & 0xffU);
  if ((access & 0x10U) == 0) {
    if (allow_system && (access & 0xfU) == 0xcU)
      fail("IA-32e far transfer through a call gate is not implemented", FaultCode::UnsupportedState);
    fail("invalid system descriptor for a far transfer", FaultCode::ProtectionFault, error);
  }
  const auto segment = decode_descriptor(selector, raw);
  if (segment.long_code && segment.big)
    fail("invalid far code descriptor L/D attributes", FaultCode::ProtectionFault, error);
  return {segment, address + 5, access, stack};
}

inline void Cpu::check_transfer_descriptor_present(const TransferDescriptor& descriptor) const {
  if ((descriptor.access & 0x80U) == 0)
    fail("far transfer segment not present",
         descriptor.stack ? FaultCode::StackFault : FaultCode::SegmentNotPresent,
         descriptor.segment.selector & 0xfffcU);
}

inline void Cpu::commit_transfer_descriptor(const TransferDescriptor& descriptor) {
  if ((descriptor.access & 1U) == 0) {
    SupervisorAccess system(*this);
    write_linear(descriptor.address, 1, descriptor.access | 1U);
  }
}

inline void Cpu::invalidate_outer_data_segments(unsigned target_cpl) noexcept {
  for (unsigned segment : {unsigned(DS), unsigned(ES), unsigned(FS), unsigned(GS)}) {
    auto& value = cache_[segment];
    if ((segments[segment] & 0xfffcU) != 0 &&
        (value.conforming || value.dpl >= target_cpl)) continue;
    segments[segment] = 0;
    value.selector = 0;
    value.valid = false;
  }
}

inline void Cpu::load_segment(unsigned segment, std::uint16_t selector) {
  if (segment >= 6 || segment == CS) fail("invalid segment load", FaultCode::InvalidInstruction);
  if (is_real_mode()) {
    reload_real_segment(segment, selector);
    return;
  }
  if ((selector & 0xfffcU) == 0) {
    if (segment == SS) {
      const auto privilege = cpl();
      if (!is_long_mode() || privilege == 3 || (selector & 3U) != privilege)
        fail("null SS requires 64-bit mode, CPL below 3, and matching RPL", FaultCode::ProtectionFault);
      segments[SS] = selector;
      cache_[SS] = null_stack_cache(selector);
      return;
    }
    segments[segment] = selector; cache_[segment].selector = selector; cache_[segment].valid = false;
    // AMD64 preserves the FS/GS hidden base when loading a null selector.
    return;
  }
  const auto value = descriptor(selector);
  if ((segment == SS && (value.code || !value.writable)) || (value.code && !value.readable))
    fail("segment type is invalid for this data/stack register", FaultCode::ProtectionFault);
  const auto requested = unsigned(selector & 3U), privilege = cpl();
  if (segment == SS) {
    if (requested != privilege || value.dpl != privilege)
      fail("stack selector RPL/DPL must equal CPL", FaultCode::ProtectionFault);
  } else if (!value.conforming && std::max(requested, privilege) > value.dpl) {
    fail("data selector DPL/RPL access denied", FaultCode::ProtectionFault);
  }
  segments[segment] = selector; cache_[segment] = value;
  if (segment == FS) fs_base = value.base;
  if (segment == GS) gs_base = value.base;
}

inline void Cpu::far_transfer(std::uint16_t selector, std::uint64_t target, unsigned bytes) {
  if (is_real_mode()) {
    jump(target, bytes);
    reload_real_segment(CS, selector);
    return;
  }
  const auto value = descriptor(selector);
  if (!value.code) fail("far transfer target is not a code segment", FaultCode::ProtectionFault);
  if ((selector & 3U) > cpl() ||
      (value.conforming ? value.dpl > cpl() : value.dpl != cpl()))
    fail("far control transfer privilege check failed", FaultCode::ProtectionFault);
  segments[CS] = std::uint16_t((selector & ~3U) | cpl()); cache_[CS] = value;
  cache_[CS].selector = segments[CS];
  jump(target, value.long_code ? 8 : bytes);
}

inline void Cpu::far_return(unsigned bytes, std::uint16_t adjustment) {
  if (!(efer & 0x400U)) {
    const auto target = pop(bytes);
    const auto selector = std::uint16_t(pop(bytes));
    far_transfer(selector, target, bytes);
    const auto stack_width = stack_address_width();
    put_reg(ESP, stack_width, get_reg(ESP, stack_width) + adjustment);
    return;
  }

  // RETF's frame is sized by the operand size (not the near RET default).
  // Validate and read it using the original stack, before changing CS or SS.
  const auto stack_width = stack_address_width();
  const auto original_sp = get_reg(ESP, stack_width);
  (void)segment_linear(SS, original_sp, 2 * bytes, Access::Read);
  const auto target = pop(bytes);
  const auto selector = std::uint16_t(pop(bytes));
  const auto code = descriptor_for_transfer(selector);
  const auto new_cpl = unsigned(selector & 3U);
  const auto old_cpl = cpl();
  const auto selector_error = selector & 0xfffcU;
  if (!code.segment.code || new_cpl < old_cpl ||
      (code.segment.conforming ? code.segment.dpl > new_cpl : code.segment.dpl != new_cpl))
    fail("far return code selector type or privilege mismatch", FaultCode::ProtectionFault, selector_error);
  check_transfer_descriptor_present(code);
  if (new_cpl != 0 && new_cpl != 3)
    fail("far return privilege level is not implemented", FaultCode::UnsupportedState);

  put_reg(ESP, stack_width, get_reg(ESP, stack_width) + adjustment);
  const auto check_target = [&] {
    if (code.segment.long_code ? !canonical(target) : target > code.segment.limit)
      fail("far return target outside code segment", FaultCode::ProtectionFault);
  };
  if (new_cpl > old_cpl) {
    (void)segment_linear(SS, original_sp, 4 * bytes + adjustment, Access::Read);
    const auto saved_sp = pop(bytes);
    const auto saved_ss = std::uint16_t(pop(bytes));
    const auto stack = descriptor_for_transfer(saved_ss, true);
    if (stack.segment.code || !stack.segment.writable || stack.segment.dpl != new_cpl ||
        (saved_ss & 3U) != new_cpl)
      fail("far return stack selector type or privilege mismatch", FaultCode::ProtectionFault,
           saved_ss & 0xfffcU);
    check_transfer_descriptor_present(stack);
    check_target();
    commit_transfer_descriptor(code);
    commit_transfer_descriptor(stack);
    segments[SS] = saved_ss;
    cache_[SS] = stack.segment;
    regs[ESP] = saved_sp;
    const auto new_stack_width = code.segment.long_code ? 8U : stack.segment.big ? 4U : 2U;
    put_reg(ESP, new_stack_width, get_reg(ESP, new_stack_width) + adjustment);
    invalidate_outer_data_segments(new_cpl);
  } else {
    check_target();
    commit_transfer_descriptor(code);
  }
  // The high half of RSP is undefined when entering compatibility mode.
  // Use the full original RSP for the frame above, then retain just ESP.
  if (!code.segment.long_code) regs[ESP] = std::uint32_t(regs[ESP]);
  segments[CS] = selector;
  cache_[CS] = code.segment;
  eip = target;
  ip_written_ = true;
}

inline void Cpu::indirect_far_branch(const Operand& source, unsigned bytes, bool call) {
  require_memory(source);
  const auto address = segment_linear(source.segment, operand_offset(source), bytes + 2, Access::Read);
  auto target = read_linear(address, bytes);
  const auto selector = std::uint16_t(read_linear(address + bytes, 2));
  if (!(efer & 0x400)) {
    if (call) {
      push(segments[CS], bytes);
      push(cursor_ & mask(bytes), bytes);
    }
    far_transfer(selector, target, bytes);
    return;
  }

  const auto descriptor = descriptor_for_transfer(selector, false, true);
  const auto& code = descriptor.segment;
  const auto privilege = cpl();
  const bool permitted = code.conforming ? code.dpl <= privilege :
      code.dpl == privilege && (selector & 3U) <= privilege;
  if (!code.code || !permitted)
    fail("far branch target selector type or privilege mismatch",
         FaultCode::ProtectionFault, selector & ~3U);
  check_transfer_descriptor_present(descriptor);

  // A same-level direct far call pushes onto the caller's stack before
  // changing code mode. The pointer width also determines its frame slots.
  if (call) {
    const auto stack_width = stack_address_width();
    const auto sp = get_reg(ESP, stack_width);
    (void)segment_linear(SS, (sp - bytes) & mask(stack_width), bytes, Access::Write);
    (void)segment_linear(SS, (sp - 2 * bytes) & mask(stack_width), bytes, Access::Write);
    if (!code.long_code) target = std::uint32_t(target);
  }
  if (code.long_code ? !canonical(target) : target > code.limit)
    fail("far branch offset outside target code segment", FaultCode::ProtectionFault);
  if (call) {
    push(segments[CS], bytes);
    push(cursor_ & mask(bytes), bytes);
  }
  commit_transfer_descriptor(descriptor);
  segments[CS] = std::uint16_t((selector & ~3U) | privilege);
  cache_[CS] = code;
  cache_[CS].selector = segments[CS];
  jump(target, code.long_code ? 8 : 4);
}

inline void Cpu::write_cr0(std::uint64_t value) {
  constexpr std::uint32_t allowed = 0xe005003fU;
  if (value & ~std::uint64_t(allowed)) fail("reserved CR0 bits", FaultCode::ProtectionFault);
  if ((value & 0x20000000U) && !(value & 0x40000000U))
    fail("CR0.NW requires CR0.CD", FaultCode::ProtectionFault);
  if ((value & 0x80000000U) && !(value & 1))
    fail("CR0.PG requires CR0.PE", FaultCode::ProtectionFault);
  const bool enabling_paging = !(cr0 & 0x80000000U) && (value & 0x80000000U);
  if (enabling_paging) {
    if (efer & 0x100) {
      if (!(cr4 & 0x20)) fail("long-mode paging requires CR4.PAE", FaultCode::ProtectionFault);
      if (cache_[CS].long_code) fail("paging cannot be enabled while CS.L is set", FaultCode::ProtectionFault);
      if (cr3 & 0xfe7U) fail("PML4 CR3 address is misaligned", FaultCode::ProtectionFault);
    } else if (!windows_x64_profile_ || cr3 > UINT32_MAX) {
      fail("unsupported legacy paging configuration", FaultCode::UnsupportedState);
    }
  }
  if ((cr0 & 0x80000000U) && !(value & 0x80000000U) && is_long_mode())
    fail("leave 64-bit code before disabling paging", FaultCode::ProtectionFault);
  // PG, CD and NW transitions reload the four PDPTE registers in PAE mode.
  if (((cr0 ^ value) & 0xe0000000U) && legacy_pae_enabled(std::uint32_t(value), cr4))
    load_legacy_pae_pdpte(cr3);
  if (!(cr0 & 1) && (value & 1)) {
    for (unsigned s = 0; s < 6; ++s) {
      cache_[s].base = real_segment_base(s);
      cache_[s].selector = segments[s];
      cache_[s].inherited_from_real_mode = true;
    }
  }
  // Changing PE does not reload the visible selectors or descriptor caches.
  if ((cr0 ^ value) & 0x80010001U) memory.invalidate_page_tables();
  cr0 = std::uint32_t(value) | 0x10U;
  if (enabling_paging && (efer & 0x100)) efer |= 0x400U;
  else if (!(cr0 & 0x80000000U)) efer &= ~std::uint64_t{0x400};
}

inline void Cpu::write_cr3(std::uint64_t value) {
  // Legacy Windows paging ignores unused CR3 address bits in its 32-bit
  // operand. Bits 11:5 can become significant when switching to PAE.
  const bool legacy_windows = windows_x64_profile_ && !(efer & 0x100U);
  if (!legacy_windows && (value & ~(physical_page_mask_ | 0x18U)))
    fail("unsupported/reserved CR3 address or PCID bits", FaultCode::ProtectionFault);
  if (windows_x64_profile_ && !(efer & 0x400) && value > UINT32_MAX)
    fail("legacy CR3 address exceeds 32 bits", FaultCode::ProtectionFault);
  if (legacy_pae_enabled(cr0, cr4)) load_legacy_pae_pdpte(value);
  cr3 = value;
  memory.invalidate_page_tables();
}

inline void Cpu::write_cr4(std::uint64_t value) {
  if ((efer & 0x400) && !(value & 0x20))
    fail("cannot clear CR4.PAE while long mode is active", FaultCode::ProtectionFault);
  if (!windows_x64_profile_ && !(efer & 0x400) && (cr0 & 0x80000000U) && (value & 0x20))
    fail("legacy PAE paging is not implemented", FaultCode::UnsupportedState);
  // PSE, PAE and PGE. Discard software translations on changes.
  const std::uint32_t supported = (0x000006b0U | kCr4Tsd | (1U << 3)) |
      (windows_x64_profile_ ? 1U << 6 : 0); // CR4.MCE in the Windows profile.
  if (value & ~std::uint64_t(supported))
    fail("CR4 requests an unimplemented feature (e.g. SIMD, PCID, LA57, SMEP or SMAP)", FaultCode::UnsupportedState);
  // In legacy PAE, changing PSE, PAE or PGE reloads the PDPTE registers.
  if (((cr4 ^ value) & 0xb0U) && legacy_pae_enabled(cr0, std::uint32_t(value)))
    load_legacy_pae_pdpte(cr3);
  if (cr4 != value) memory.invalidate_page_tables();
  cr4 = std::uint32_t(value);
}

inline std::uint64_t Cpu::read_msr(std::uint32_t number) {
  if (number == kTscMsr) return timestamp_counter();
  if (number == kTscDeadlineMsr) {
    if (!tsc_deadline_available()) fail("IA32_TSC_DEADLINE is unavailable", FaultCode::ProtectionFault);
    return tsc_deadline_read_hook();
  }
  if (number == 0x1bU) return apic_base_;
  if (number == 0xc0000080U) return efer;
  if (number == 0xc0000081U) return system_call_msrs_.star;
  if (number == 0xc0000082U) return system_call_msrs_.lstar;
  if (number == 0xc0000083U) return system_call_msrs_.cstar;
  if (number == 0xc0000084U) return system_call_msrs_.fmask;
  if (number == 0xc0000100U) return fs_base;
  if (number == 0xc0000101U) return gs_base;
  if (number == 0xc0000102U) return system_call_msrs_.kernel_gs_base;
  if (windows_x64_profile_)
    if (const auto value = read_platform_msr(number)) return *value;
  std::ostringstream reason;
  reason << "RDMSR register is not implemented (ECX=0x" << std::hex << number << ')';
  fail(reason.str(), FaultCode::UnsupportedState);
}

inline void Cpu::write_msr(std::uint32_t number, std::uint64_t value) {
  if (number == kTscMsr) {
    tsc_offset_ += value - timestamp_counter();
    if (after_timestamp_write_hook) after_timestamp_write_hook();
    return;
  }
  if (number == kTscDeadlineMsr) {
    if (!tsc_deadline_available()) fail("IA32_TSC_DEADLINE is unavailable", FaultCode::ProtectionFault);
    tsc_deadline_write_hook(value);
    return;
  }
  if (number == 0x1bU) {
    if (value & ~(physical_page_mask_ | kApicBsp | kApicEnable))
      fail("IA32_APIC_BASE reserved bits or unsupported x2APIC mode", FaultCode::ProtectionFault);
    // The virtual board reserves exactly this local APIC MMIO page.
    if ((value & physical_page_mask_) != kLocalApicAddress)
      fail("the virtual local APIC cannot be relocated", FaultCode::UnsupportedState);
    apic_base_ = value;
    if (topology_.logical_processors() > 1)
      apic_base_ = (apic_base_ & ~kApicBsp) | (apic_id_ == 0 ? kApicBsp : 0);
    return;
  }
  if (number == 0xc0000080U) {
    constexpr std::uint64_t supported = 0xd01U; // SCE, LME, read-only LMA, NXE.
    if (value & ~supported) fail("EFER requests an unimplemented feature or reserved bit", FaultCode::UnsupportedState);
    if ((platform_msrs_.misc_enable & kMiscXdDisable) && (value & 0x800U))
      fail("IA32_MISC_ENABLE disables NX", FaultCode::ProtectionFault);
    if ((cr0 & 0x80000000U) && ((value ^ efer) & 0x100))
      fail("cannot change EFER.LME while paging is enabled", FaultCode::ProtectionFault);
    if ((efer ^ value) & 0x900U) memory.invalidate_page_tables();
    efer = (value & ~std::uint64_t{0x400}) | (efer & 0x400);
    return;
  }
  if (number == 0xc0000081U) {
    if (std::uint32_t(value)) fail("reserved IA32_STAR bits", FaultCode::ProtectionFault);
    system_call_msrs_.star = value;
    return;
  }
  if (number == 0xc0000082U) {
    if (!canonical(value)) fail("noncanonical IA32_LSTAR", FaultCode::ProtectionFault);
    system_call_msrs_.lstar = value;
    return;
  }
  if (number == 0xc0000083U) {
    // Intel provides CSTAR as an R/W MSR but never uses it as a target.
    system_call_msrs_.cstar = value;
    return;
  }
  if (number == 0xc0000084U) {
    if (value >> 32) fail("reserved IA32_FMASK bits", FaultCode::ProtectionFault);
    system_call_msrs_.fmask = std::uint32_t(value);
    return;
  }
  if (number == 0xc0000100U || number == 0xc0000101U) {
    if (!canonical(value)) fail("non-canonical FS/GS base MSR", FaultCode::ProtectionFault);
    if (number == 0xc0000100U) { fs_base = value; cache_[FS].base = value; }
    else { gs_base = value; cache_[GS].base = value; }
    return;
  }
  if (number == 0xc0000102U) {
    if (!canonical(value)) fail("noncanonical IA32_KERNEL_GS_BASE", FaultCode::ProtectionFault);
    system_call_msrs_.kernel_gs_base = value;
    return;
  }
  if (windows_x64_profile_ && write_platform_msr(number, value)) return;
  std::ostringstream reason;
  reason << "WRMSR register is not implemented (ECX=0x" << std::hex << number << ')';
  fail(reason.str(), FaultCode::UnsupportedState);
}

inline void Cpu::system_call_segments(std::uint16_t cs, std::uint16_t ss, bool code64) {
  // Intel64 constructs these caches directly; it never reads the GDT/LDT.
  SegmentCache code, stack;
  code.selector = cs;
  stack.selector = ss;
  code.dpl = stack.dpl = std::uint8_t(cs & 3U);
  code.limit = stack.limit = UINT32_MAX;
  code.code = true;
  code.writable = false;
  code.big = !code64;
  code.long_code = code64;
  stack.big = true;
  segments[CS] = cs;
  segments[SS] = ss;
  cache_[CS] = code;
  cache_[SS] = stack;
}

inline void Cpu::system_call(bool returning) {
  // Intel64 supports entry only from 64-bit code, and exit from 64-bit
  // code either to 64-bit code or to a 32-bit compatibility segment.
  if (!is_long_mode() || !(efer & 1U))
    fail("SYSCALL/SYSRET requires 64-bit mode and EFER.SCE", FaultCode::InvalidInstruction);

  if (!returning) {
    const auto selector = std::uint16_t((system_call_msrs_.star >> 32) & 0xfffcU);
    regs[ECX] = cursor_;
    regs[R11] = eflags;
    eflags &= ~system_call_msrs_.fmask;
    system_call_segments(selector, std::uint16_t(selector + 8U), true);
    jump(system_call_msrs_.lstar, 8);
    return;
  }

  if (cpl() != 0) fail("SYSRET requires CPL0", FaultCode::ProtectionFault);
  const bool code64 = (rex_ & 8U) != 0;
  const auto target = code64 ? regs[ECX] : std::uint64_t(std::uint32_t(regs[ECX]));
  if (!canonical(target)) fail("SYSRET RCX is noncanonical", FaultCode::ProtectionFault);
  const auto selector = std::uint16_t(system_call_msrs_.star >> 48);
  const auto cs = std::uint16_t((selector + (code64 ? 16U : 0U)) | 3U);
  const auto ss = std::uint16_t((selector + 8U) | 3U);
  eflags = (std::uint32_t(regs[R11]) & 0x003cf7d7U) | 2U;
  system_call_segments(cs, ss, code64);
  jump(target, code64 ? 8 : 4);
}

inline void Cpu::page_fault(std::uint64_t address, Access access,
                            bool present, bool reserved, const std::string& reason,
                            bool instruction_fetch_flag) const {
  Trap trap{FaultCode::PageFault, reason};
  trap.address = address;
  trap.error = (present ? 1U : 0U) | (access == Access::Write ? 2U : 0U) |
               ((cpl() == 3 && !supervisor_internal_) ? 4U : 0U) |
               (reserved ? 8U : 0U) | (access == Access::Execute && instruction_fetch_flag ? 16U : 0U);
  throw trap;
}

template <bool Inspect, bool ParallelRead, bool ResidentOnly>
inline std::uint64_t Cpu::translate(std::uint64_t address, Access access, bool* ordinary_page,
                                    bool speculative, unsigned* mapping_bytes_left, RamProbeReject* why) {
  if constexpr (ParallelRead) {
    if (access == Access::Write || !is_long_mode()) return UINT64_MAX;
  }
  if (ordinary_page) *ordinary_page = false;
  if (!(cr0 & 0x80000000U)) return address;
  const BootScalarTiming::Scope sample(ParallelRead ? nullptr : boot_scalar_timing_, BootTimePart::Ram);
  if (windows_x64_profile_ && !(efer & 0x400)) {
    if (cr4 & 0x20U)
      return translate_legacy_pae<Inspect>(address, access, speculative, mapping_bytes_left);
    return translate_legacy<Inspect>(address, access, speculative, mapping_bytes_left);
  }
  if (!(efer & 0x400) || !(cr4 & 0x20))
    fail("only four-level IA-32e paging is implemented", FaultCode::UnsupportedState);
  if (!canonical(address)) fail("non-canonical page-walk address", FaultCode::ProtectionFault);
  const bool user_mode = cpl() == 3 && !supervisor_internal_;
  const bool write_protected = (cr0 & 0x10000U) != 0;
  const bool nxe = (efer & 0x800U) != 0;
  const bool cacheable = !Inspect && can_cache_translations();
  TranslationSet* set = nullptr;
  unsigned policy = 0;
  const auto linear_page = address >> 12;
  if (cacheable) {
    set = &translation_set(linear_page, access);
    policy = paging_policy(access);
    const auto epoch = memory.page_table_epoch();
    for (unsigned probe = 0; probe < set->ways.size(); ++probe) {
      const auto way = set->recent ^ probe;
      const auto& entry = set->ways[way];
      if (!same_translation(entry, linear_page, policy, epoch)) continue;
      set->recent = way;
      const auto physical = entry.physical_page;
      if (ordinary_page) *ordinary_page = bulk_ram_range(physical, 4096);
      if (mapping_bytes_left)
        *mapping_bytes_left = entry.page_offset_mask + 1 - unsigned(address & entry.page_offset_mask);
      ++page_translation_hits;
      return physical | (address & 0xfffU);
    }
  }
  if constexpr (!Inspect) ++page_walks;
  constexpr std::uint64_t physical_field = 0x000ffffffffff000ULL;
  const auto address_mask = physical_page_mask_;
  std::uint64_t table = cr3 & address_mask;
  bool ordinary_entries = true;
  bool writable = true, executable = true, user_access = true;
  std::array<std::uint64_t, 4> table_entries;
  for (unsigned level = 4; level != 0; --level) {
    const unsigned shift = 12 + 9 * (level - 1);
    const auto entry_address = table + (((address >> shift) & 0x1ffU) * 8);
    if (cacheable) table_entries[level - 1] = entry_address;
    if ((Inspect || speculative || ParallelRead) && !bulk_memory_range(entry_address, 8, false, why))
      return UINT64_MAX;
    std::uint64_t entry;
    if constexpr (ResidentOnly) {
      std::array<std::uint8_t, 8> bytes;
      if (!memory.try_read_present_ram_block<true>(bus_address(entry_address), bytes.data(), bytes.size()))
        return UINT64_MAX;
      entry = little_endian_word(bytes.data(), bytes.size());
    } else if constexpr (ParallelRead) {
      entry = read_ram_span<true>(bus_address(entry_address), 8);
    } else {
      entry = read_page_entry(entry_address, ordinary_entries);
    }
    if (!(entry & 1)) page_fault(address, access, false, false, "page-table entry is not present");
    if (entry & (physical_field & ~address_mask))
      page_fault(address, access, true, true, "page-table physical address exceeds CPUID width");
    if ((entry >> 63) && !nxe)
      page_fault(address, access, true, true, "NX bit is reserved while EFER.NXE is clear");
    if (level == 4 && (entry & 0x80))
      page_fault(address, access, true, true, "PML4 page-size bit is reserved");
    const bool large = (level == 2 || level == 3) && (entry & 0x80);
    const unsigned offset_mask = large ? (1U << shift) - 1 : 0xfffU;
    if (large && level == 3 && !windows_x64_profile_)
      page_fault(address, access, true, true, "1-GiB page-size bit is reserved in this CPU profile");
    // Bit 12 is PAT on both large-page formats. The remaining low address bits are reserved.
    if (large && (entry & (offset_mask & ~0x1fffU)))
      page_fault(address, access, true, true, "large page physical base is misaligned");
    writable = writable && (entry & 2);
    user_access = user_access && (entry & 4);
    executable = executable && !(entry >> 63);
    const bool leaf = level == 1 || large;
    if (leaf) {
      if (user_mode && !user_access)
        page_fault(address, access, true, false, "CPL3 access denied by U/S page permissions");
      if (access == Access::Write && !writable && (user_mode || write_protected))
        page_fault(address, access, true, false, "page is read-only for this privilege");
      if (access == Access::Execute && !executable)
        page_fault(address, access, true, false, "instruction fetch denied by NX page permissions");
    }
    const auto marked = entry | 0x20U | (leaf && access == Access::Write ? 0x40U : 0U);
    if constexpr (!Inspect) {
      if ((speculative || ParallelRead) && marked != entry) {
        if (why && access != Access::Write) *why = RamProbeReject::PageAccessedBitClear;
        return UINT64_MAX;
      }
      if constexpr (!ParallelRead)
        if (marked != entry) write64(entry_address, marked);
    }
    if (leaf) {
      const auto physical = (entry & address_mask & ~std::uint64_t(offset_mask)) | (address & offset_mask);
      const bool reusable = (set || ordinary_page) && ordinary_entries &&
          bulk_memory_range(physical & ~std::uint64_t{0xfff}, 4096, false, why);
      if (ordinary_page) *ordinary_page = reusable;
      if ((speculative || ParallelRead) && !reusable) return UINT64_MAX;
      if (!ParallelRead && set && reusable) {
        // Register every level after A/D-bit updates. All subsequent stores
        // through the MemoryFabric can then invalidate the cached result.
        for (unsigned i = level - 1; i < table_entries.size(); ++i)
          memory.watch_page_table(table_entries[i]);
        set->recent ^= 1U;
        set->ways[set->recent] = {linear_page, physical & ~std::uint64_t{0xfff}, cr3,
                                  memory.page_table_epoch(), policy, offset_mask};
      }
      if (mapping_bytes_left) *mapping_bytes_left = offset_mask + 1 - unsigned(address & offset_mask);
      return physical;
    }
    table = entry & address_mask;
  }
  fail("invalid page walker state", FaultCode::HostError);
}

#include "x86_platform_profile.inc"

inline void Cpu::capture_interrupt_origin() noexcept {
  auto& origin = fault->interrupt_origin.emplace();
  origin.rip = fault->eip;
  origin.rsp = regs[ESP];
  origin.last_idt_load = last_idt_load_;
  origin.call_count = near_calls_count_;
  const auto first = (near_calls_written_ + recent_near_calls_.size() - near_calls_count_) %
      recent_near_calls_.size();
  for (unsigned i = 0; i < origin.call_count; ++i)
    origin.recent_calls[i] = recent_near_calls_[(first + i) % recent_near_calls_.size()];
  const auto read = [&](std::uint64_t start, std::uint8_t* bytes, unsigned count, Access access) {
    unsigned done = 0;
    try {
      for (; done < count && start <= UINT64_MAX - done;) {
        const auto address = start + done;
        const auto chunk = std::min(count - done, 4096U - unsigned(address & 0xfffU));
        const auto physical = translate<true>(address, access);
        if (!bulk_ram_range(physical, chunk)) break;
        memory.read_block(bus_address(physical), bytes + done, chunk);
        done += chunk;
      }
    } catch (const std::exception&) {
      // Preserve any readable prefix and the original terminal fault.
    }
    return done;
  };
  origin.code_bytes = read(origin.rip, origin.code.data(), origin.code.size(), Access::Execute);
  origin.stack_bytes = read(origin.rsp, origin.stack.data(), origin.stack.size(), Access::Read);
}

inline unsigned Cpu::try_rep_batch(unsigned budget) {
  last_rep_batch_bytes_ = 0;
  last_rep_direct_page_copy_bytes_ = 0;
  if (budget < 2 || !rep_batch_candidate() || fault || halted || transaction_ ||
      interrupt_shadow_ || (eflags & (TF | 0x20000U)) ||
      (cpl() != 0 && cpl() != 3) || step_trace_hook || irq_trace_hook || lock_prefix_)
    return 0;
  const bool paged = (cr0 & 0x80000000U) != 0;
  if (paged && (!page_translation_cache_enabled_ || !a20_enabled ||
                (mmio_claim_hook && !mmio_range_claim_hook) ||
                !(efer & 0x400U) || !(cr4 & 0x20U))) return 0;

  // Only use decoded state from a matching scalar iteration. The guest can
  // mutate its own instructions, even through an A20 alias.
  const bool long_mode = is_long_mode();
  const bool default32 = long_mode || cache_[CS].big;
  const bool current_addr32 = long_mode ? address_override_ : cache_[CS].big != address_override_;
  if (op32_ != (default32 != operand_override_) || addr32_ != current_addr32 || (rex_ && !long_mode))
    return 0;

  const auto remaining = index(ECX);
  if (remaining < 2) return 0;
  const bool backward = flag(DF);
  const bool copying = (opcode_ & 0xfeU) == 0xa4;
  const bool pio = opcode_ >= 0x6c && opcode_ <= 0x6f;
  const bool input = (opcode_ & 0xfeU) == 0x6c;
  if (pio && (backward || cpl() > ((eflags >> 12) & 3U))) return 0;
  const unsigned width_bytes = opcode_ & 1U ? (pio ? (op32_ ? 4 : 2) : width()) : 1;
  const auto src = index(ESI), dst = index(EDI);
  const auto index_limit = mask(address_width());
  const auto page_bytes = MemoryFabric::kPageSize;
  auto elements = unsigned(std::min<std::uint64_t>(budget, remaining));

  try {
    const auto length = unsigned(decoded_.size());
    const auto linear_code = segment_linear(CS, eip, length, Access::Execute);
    if (!long_mode && length - 1 > UINT32_MAX - linear_code) return 0;
    if (paged && length > page_bytes - linear_code % page_bytes) return 0;
    // A read-only walk can refill a translation discarded by the last A/D
    // update. Missing access bits or invalid mappings use the scalar path.
    const auto physical_code = paged ? translate(linear_code, Access::Execute, nullptr, true) : linear_code;
    if (!bulk_ram_range(physical_code, length)) return 0;
    const auto code = bus_address(physical_code);
    std::array<std::uint8_t, 15> observed;
    memory.read_block(code, observed.data(), length);
    if (!std::equal(decoded_.begin(), decoded_.end(), observed.begin())) return 0;

    const auto limit_from = [&](unsigned seg, std::uint64_t offset, Access access) {
      const auto linear = segment_linear(seg, offset, width_bytes, access);
      const auto within_page = bus_address(linear) % page_bytes;
      if (width_bytes > page_bytes - within_page || width_bytes - 1 > index_limit - offset)
        return std::uint64_t{0};
      const auto by_page = backward ? 1 + within_page / width_bytes :
                                     (page_bytes - within_page) / width_bytes;
      const auto extra_by_index = backward ? offset / width_bytes :
          (index_limit - offset - (width_bytes - 1)) / width_bytes;
      return 1 + std::min<std::uint64_t>(by_page - 1, extra_by_index);
    };
    if(!pio||input)
      elements = unsigned(std::min<std::uint64_t>(elements, limit_from(ES, dst, Access::Write)));
    if(copying||(pio&&!input))
      elements = unsigned(std::min<std::uint64_t>(elements, limit_from(data_segment(), src, Access::Read)));
    const auto port=reg16(EDX);
    if (pio) {
      if (io_breakpoint_mask(port, width_bytes)) return 0;
      elements = std::min(elements, pio_batch_limit_hook(port, width_bytes, input, elements));
    }
    if (elements < 2) return 0;

    const auto bytes = elements * width_bytes;
    const auto back = backward ? bytes - width_bytes : 0;
    const auto target_access=pio&&!input?Access::Read:Access::Write;
    const auto target_segment=pio&&!input?data_segment():ES;
    const auto target_offset=pio&&!input?src:dst;
    const auto dst_linear = segment_linear(target_segment, target_offset - back, bytes, target_access);
    const auto dst_physical = paged ? translate(dst_linear, target_access, nullptr, true) : dst_linear;
    if (!bulk_ram_range(dst_physical, bytes)) return 0;
    const auto target = bus_address(dst_physical);
    if(bytes>page_bytes-target%page_bytes)return 0;
    const auto overlaps = [](std::uint64_t first, unsigned first_bytes,
                             std::uint64_t second, unsigned second_bytes) {
      return first < second + second_bytes && second < first + first_bytes;
    };
    if ((!pio||input)&&overlaps(target, bytes, code, length)) return 0;

    const auto within_page = target % page_bytes;
    const bool completes_page = backward ? within_page == 0 : within_page + bytes == page_bytes;
    if(pio){
      std::array<std::uint8_t,MemoryFabric::kPageSize> buffer;
      if(input){
        if(paged&&memory.may_touch_page_tables(target,bytes))return 0;
        memory.prepare_write(target,bytes);
      }else memory.read_block(target,buffer.data(),bytes);
      if(!pio_batch_transfer_hook(port,width_bytes,input,buffer.data(),elements))return 0;
      if(input)memory.write_block(target,buffer.data(),bytes);
      else put_index(ESI,src+bytes);
    }else if (copying) {
      const auto src_linear = segment_linear(data_segment(), src - back, bytes, Access::Read);
      const auto src_physical = paged ? translate(src_linear, Access::Read, nullptr, true) : src_linear;
      if (!bulk_ram_range(src_physical, bytes)) return 0;
      const auto source = bus_address(src_physical);
      // A snapshot is exact only when stores cannot clobber a later source
      // element. A forward copy may overlap toward lower addresses and a
      // backward copy toward higher ones.
      const bool overlapping = overlaps(target, bytes, source, bytes);
      if (overlapping && (target == source || (backward ? target < source : target > source) ||
          (dr7_ & 0xffU) || memory.intersects_quantum_bytes(source, bytes) ||
          memory.intersects_quantum_bytes(target, bytes))) return 0;
      if (paged && memory.may_touch_page_tables(target, bytes)) return 0;
      if (mundo_x::ether_next::copy_ram_block(memory, source, target, bytes))
        last_rep_direct_page_copy_bytes_ = bytes;
      if (overlapping) overlapping_rep_copy_bytes_ += bytes;
      put_index(ESI, src + (backward ? -std::uint64_t(bytes) : bytes));
    } else {
      if (paged && memory.may_touch_page_tables(target, bytes)) return 0;
      mundo_x::ether_next::repeat_ram_value(memory, target, get_reg(EAX, width_bytes), width_bytes, bytes);
    }
    // Keep sparse deltas for RAM maintenance. At the end of a hot REP
    // span, only compact exact zero or repeating pages.
    if (completes_page && (!pio || input)) memory.compact_exact_repeating_page(target);
    if(!pio||input)put_index(EDI, dst + (backward ? -std::uint64_t(bytes) : bytes));
    put_index(ECX, remaining - elements);
    if (remaining == elements) eip = cursor_ & code_mask();
    eflags |= 2;
    retire_guest_work(elements);
    last_rep_batch_bytes_ = bytes;
    return elements;
  } catch (const std::exception&) {
    // Range checks, or the all-or-nothing preparation of one destination
    // page, can fail before altering any bytes. Let the scalar path commit
    // individually up to the precise failing element.
    return 0;
  }
}

#include "x86_ether_arm64.inc"
#include "x86_shift_loop.inc"
#include "x86_counted_call_loop.inc"
#include "x86_sse_copy_loop.inc"
#include "x86_movntdq_store_batch.inc"
#include "x86_streaming_zero_loop.inc"
#include "x86_bitmap_zero_scan.inc"
#include "x86_byte_range_scan.inc"
#include "x86_wide_multiply_loop.inc"
#include "x86_mulx_adx_chain.inc"
#include "x86_ci_mulsub_loop.inc"
#include "x86_rotate_xor_loop.inc"
#include "x86_affine_ram_rotate_loop.inc"
#include "x86_pe_checksum_loop.inc"
#include "x86_sha256_loop.inc"

inline void Cpu::retire_ether_decoded_block(const ether_arm64::Block& block, const std::uint8_t* code,
                                            std::uint64_t origin, bool taken, unsigned retired) {
  const auto& last = block.instructions[block.count - 1];
  start_cs_ = segments[CS];
  start_ip_ = origin + last.begin;
  cursor_ = origin + last.end;
  ip_written_ = taken;
  eip = taken ? block.target : block.long_mode ? cursor_ : std::uint32_t(cursor_);
  opcode_ = std::uint16_t(last.opcode);
  repeat_ = 0;
  decoded_.assign(code + last.begin, code + last.end);
  retire_guest_work(retired);
  eflags |= 2;
  if (opcode_ == 0x72) observe_pe_checksum_loop_iterations(retired / block.count);
}

inline bool Cpu::supports_decoded_register_loop(const ether_arm64::Block& block) const noexcept {
  using Instruction = ether_arm64::Instruction;
  for (unsigned i = 0; i + 1 < block.count; ++i) {
    const auto& op = block.instructions[i];
    if (op.lhs.memory || op.rhs.memory || op.lhs.high_byte || op.rhs.high_byte ||
        op.lhs.reg >= regs.size() || op.rhs.reg >= regs.size() ||
        (op.width != 1 && op.width != 2 && op.width != 4 && op.width != 8)) return false;
    switch (op.kind) {
      case Instruction::Nop: case Instruction::Move: case Instruction::MoveByte:
      case Instruction::Add: case Instruction::Subtract: case Instruction::Compare:
      case Instruction::And: case Instruction::Or: case Instruction::Xor: case Instruction::Test:
      case Instruction::Increment: case Instruction::Decrement:
        break;
      default: return false;
    }
  }
  return true;
}

inline unsigned Cpu::run_decoded_register_loop(const ether_arm64::Block& block, const std::uint8_t* code,
                                               unsigned budget, EtherLoopWork::Clock::time_point deadline) {
  using Instruction = ether_arm64::Instruction;
  constexpr unsigned kDeadlineInterval = 32;
  const auto& branch = block.instructions[block.count - 1];
  decoded_.reserve(branch.end - branch.begin);
  const auto origin = eip;
  const auto limit = std::min(budget, kMaxDecodedRegisterBatchSteps);
  const bool timed = deadline != EtherLoopWork::Clock::time_point::max();
  unsigned retired = 0, until_check = 0;
  bool taken = true;
  while (taken && limit - retired >= block.count) {
    if (timed && retired >= until_check) {
      if (EtherLoopWork::Clock::now() >= deadline) break;
      until_check = retired + kDeadlineInterval;
    }
    for (unsigned i = 0; i + 1 < block.count; ++i) {
      const auto& op = block.instructions[i];
      if (op.kind == Instruction::Nop) continue;
      auto& destination = regs[op.lhs.reg];
      const auto bits = mask(op.width);
      const auto left = destination & bits;
      const auto right = op.rhs.immediate ? op.rhs.immediate_value : regs[op.rhs.reg];
      std::uint64_t value;
      switch (op.kind) {
        case Instruction::Move: case Instruction::MoveByte: value = right; break;
        case Instruction::Add: value = alu(0, left, right, op.width); break;
        case Instruction::Subtract: value = alu(5, left, right, op.width); break;
        case Instruction::And: value = alu(4, left, right, op.width); break;
        case Instruction::Or: value = alu(1, left, right, op.width); break;
        case Instruction::Xor: value = alu(6, left, right, op.width); break;
        case Instruction::Compare: case Instruction::Test:
          (void)alu(op.kind == Instruction::Compare ? 7 : 4, left, right, op.width);
          continue;
        case Instruction::Increment: case Instruction::Decrement: {
          const auto carry = flag(CF);
          value = alu(op.kind == Instruction::Increment ? 0 : 5, left, 1, op.width);
          set_flag(CF, carry);
          break;
        }
        default: continue;
      }
      // The decoder normalizes register operands and rejects high-byte encodings here.
      destination = (op.width < 4 ? destination & ~bits : 0) | (value & bits);
    }
    taken = branch.kind == Instruction::Jump || condition(branch.opcode & 15);
    retired += block.count;
  }
  if (retired) retire_ether_decoded_block(block, code, origin, taken, retired);
  return retired;
}

inline unsigned Cpu::try_state_vector_batch(unsigned budget, EtherLoopWork::Clock::time_point deadline) {
  constexpr unsigned minimum_rounds = 4;
  if (budget < 2 || !state_vector_batch_candidate() ||
      fault || halted || transaction_ || interrupt_shadow_ ||
      (eflags & (TF | 0x20000U)) || (cpl() != 0 && cpl() != 3) ||
      step_trace_hook || irq_trace_hook ||
      (deadline != EtherLoopWork::Clock::time_point::max() && EtherLoopWork::Clock::now() >= deadline)) return 0;
  const auto long_mode = is_long_mode();
  if (!long_mode && ((cr0 & 0x80000001U) != 1 || (efer & 0x400U) || !cache_[CS].big))
    return 0;

  const auto length = unsigned(cursor_ - eip);
  std::array<std::uint8_t, ether_arm64::Block::kMaxBytes> code;
  try {
    // Validate the current executable bytes, including edits made since the backedge.
    const auto linear = segment_linear(CS, eip, length, Access::Execute);
    if (linear % MemoryFabric::kPageSize > MemoryFabric::kPageSize - length) return 0;
    const auto physical = translate(linear, Access::Execute, nullptr, true);
    if (!bulk_ram_range(physical, length)) return 0;
    memory.read_block(bus_address(physical), code.data(), length);
  } catch (const std::exception&) {
    return 0;
  }

  const auto block = ether_arm64::decode(code.data(), length, eip, long_mode);
  const auto reject_loop = [this] {
    rejected_register_loop_ = RejectedRegisterLoop{eip, cr3, instructions, segments[CS]};
    return 0U;
  };
  if (block.size != length || block.count < 2 || !block.register_only || block.target != eip)
    return reject_loop();
  if (block.count > budget) return 0;
  const auto& branch = block.instructions[block.count - 1];
  if (branch.kind != ether_arm64::Instruction::Conditional &&
      branch.kind != ether_arm64::Instruction::Jump) return reject_loop();
  if (deadline != EtherLoopWork::Clock::time_point::max() && EtherLoopWork::Clock::now() >= deadline)
    return 0;
  using Vector = ether_arm64::RegisterStateVector;
  const auto vector = Vector::build(block);
  const auto limit = budget / block.count;
  unsigned retired = 0, projected = 0, bitwise = 0;
  if (vector.compare_register != Vector::kRegisters) {
    std::uint64_t left, right;
    if (const auto rounds = vector.project_compare(regs.data(), limit, left, right)) {
      decoded_.reserve(branch.end - branch.begin);
      regs[vector.compare_register] = left;
      regs[vector.counter] = right;
      // CMP overwrites the arithmetic flags from SUB and INC.
      alu(7, left, right, block.flag_width);
      retired = rounds * block.count;
      projected = retired - block.count;
      retire_ether_decoded_block(block, code.data(), eip, condition(branch.opcode & 15), retired);
    }
  } else {
    Vector::Registers tail;
    auto rounds = vector.project_tail(block, regs.data(), limit, tail, minimum_rounds);
    if (!rounds) {
      rounds = ether_arm64::project_bitwise_tail(block, regs.data(), limit, tail, minimum_rounds);
      if (rounds) bitwise = (rounds - 1) * block.count;
    }
    if (rounds) {
      const auto before = instructions;
      projected = (rounds - 1) * block.count;
      regs = tail;
      retire_guest_work(projected);
      // Retire the final countdown round with the original flag semantics.
      for (unsigned i = 0; i < block.count; ++i)
        if (step() != StepResult::Executed) break;
      retired = unsigned(instructions - before);
    }
  }
  if (!retired) {
    if (!supports_decoded_register_loop(block)) {
      // A valid affine loop may become projectable with the next register state or a larger grant.
      return vector.counter == Vector::kRegisters ? reject_loop() : 0;
    }
    retired = run_decoded_register_loop(block, code.data(), budget, deadline);
    state_vector_interpreter_stats_.decoded_steps += retired;
    state_vector_interpreter_stats_.largest_decoded_batch_steps =
        std::max(state_vector_interpreter_stats_.largest_decoded_batch_steps, retired);
  }
  state_vector_interpreter_stats_.steps += retired;
  state_vector_interpreter_stats_.projected_steps += projected;
  state_vector_interpreter_stats_.bitwise_projected_steps += bitwise;
  if (retired) ++state_vector_interpreter_stats_.blocks;
  return retired;
}

inline std::uint64_t Cpu::try_counter_loop_batch(std::uint64_t step_budget) {
  if (ci_mulsub32_loop_candidate()) {
    // A foreign loop of the same shape, or a rejected attempt, continues below
    // exactly as if this dispatch did not exist.
    if (const auto steps = try_ci_mulsub32_loop_batch(
            unsigned(std::min<std::uint64_t>(step_budget, std::numeric_limits<unsigned>::max()))))
      return steps;
  }
  if (step_budget < 4 || !generic_counter_loop_batch_candidate() ||
      fault || halted || transaction_ || interrupt_shadow_ ||
      (eflags & (TF | 0x20000U)) || (cpl() != 0 && cpl() != 3) ||
      step_trace_hook || irq_trace_hook) return 0;

  const auto length = unsigned(cursor_ - eip);
  if (length >= 12 && length <= 17 && rotate_xor_loop_batch_candidate())
    return try_rotate_xor_loop_batch(step_budget);
  if (sse_copy_loop_tail(length, unsigned(decoded_.size())))
    return try_sse_copy_loop_batch(step_budget, length);
  if (length == kWideMultiplyLoopBytes && wide_multiply_loop_batch_candidate())
    return try_wide_multiply_loop_batch(step_budget);
  if (length >= 17) return try_counted_call_loop_batch(step_budget);
  const auto body = length - 2;
  const bool has_accumulator = length >= 9;
  const unsigned steps_per_iteration = has_accumulator ? 3 : 2;
  if (step_budget < 2 * steps_per_iteration) return 0;
  std::array<std::uint8_t, 10> code;
  try {
    // Re-read the current bytes as executable RAM. Paged code must already
    // have valid accessed bits and fit in a single translated page.
    const auto linear = segment_linear(CS, eip, length, Access::Execute);
    if (linear % MemoryFabric::kPageSize > MemoryFabric::kPageSize - length) return 0;
    bool ordinary_page = false;
    const auto physical = translate(linear, Access::Execute, &ordinary_page, true);
    if (!bulk_ram_range(physical, length)) return 0;
    memory.read_block(bus_address(physical), code.data(), length);
  } catch (const std::exception&) {
    return 0;
  }
  if (code[body] != 0x75 || code[body + 1] != decoded_[1]) return 0;

  unsigned pos = 0, accumulator = 0, accumulator_operation = 0;
  std::uint64_t operand = 0;
  if (has_accumulator) {
    // REX.W ADD/SUB r64, sign-extended imm8. Both operands of the countdown
    // are verified below, so each iteration adds an independent constant.
    if ((code[0] & 0xfeU) != 0x48U || code[1] != 0x83) return 0;
    const auto form = code[2] & 0xf8U;
    if (form != 0xc0U && form != 0xe8U) return 0;
    accumulator = (code[2] & 7U) + ((code[0] & 1U) ? 8 : 0);
    accumulator_operation = form == 0xc0U ? 0 : 5;
    operand = std::uint64_t(signed_value(code[3], 1));
    pos = 4;
  }
  const bool override_width = code[pos] == 0x66;
  if (override_width) ++pos;
  const bool long_code = is_long_mode();
  std::uint8_t rex = 0;
  if (long_code && pos < body && (code[pos] & 0xf0U) == 0x40U) rex = code[pos++];
  if (pos == body) return 0;
  const auto opcode = code[pos++];
  unsigned reg;
  bool preserves_carry = true;
  if (!long_code && opcode >= 0x48 && opcode <= 0x4f && pos == body) {
    reg = opcode & 7U;
  } else if (opcode == 0xff && body - pos == 1 && (code[pos] & 0xf8U) == 0xc8U) {
    reg = (code[pos] & 7U) + ((rex & 1U) ? 8 : 0);
  } else if (opcode == 0x83 && body - pos == 2 &&
             (code[pos] & 0xf8U) == 0xe8U && code[pos + 1] == 1) {
    reg = (code[pos] & 7U) + ((rex & 1U) ? 8 : 0);
    preserves_carry = false;
  } else {
    return 0;
  }

  const bool dword = (long_code || cache_[CS].big) != override_width;
  const unsigned bytes = (rex & 8U) ? 8 : dword ? 4 : 2;
  if (has_accumulator && (bytes != 8 || accumulator == reg)) return 0;
  const auto remaining = get_reg(reg, bytes);
  const auto iterations = std::min(remaining, step_budget / steps_per_iteration);
  if (iterations < 2) return 0;
  if (has_accumulator) {
    // Unsigned arithmetic gives the exact modulo-2^64 recurrence. The
    // final ADD/SUB also establishes the carry that a following DEC keeps.
    const auto delta = accumulator_operation ? 0U - operand : operand;
    const auto before_last = regs[accumulator] + (iterations - 1) * delta;
    put_reg(accumulator, 8, alu(accumulator_operation, before_last, operand, 8));
  }
  const bool carry = flag(CF);
  // DEC retains carry and writes the other arithmetic flags. SUB writes
  // all arithmetic flags, and JNZ keeps the flags from the countdown.
  put_reg(reg, bytes, alu(5, remaining - iterations + 1, 1, bytes));
  if (preserves_carry) set_flag(CF, carry);
  ip_written_ = remaining != iterations;
  if (!ip_written_) eip = cursor_ & code_mask();
  eflags |= 2;
  const auto steps = iterations * steps_per_iteration;
  retire_guest_work(steps);
  return steps;
}

inline unsigned Cpu::try_zero_loop_batch(unsigned step_budget) {
  constexpr unsigned steps_per_iteration = 4;
  if (step_budget < steps_per_iteration || !zero_loop_batch_candidate() ||
      fault || halted || transaction_ || interrupt_shadow_ ||
      (eflags & (TF | 0x20000U)) ||
      (cpl() != 0 && cpl() != 3) || step_trace_hook || irq_trace_hook)
    return 0;
  if (is_long_mode()) return try_long_mode_fill_loop(step_budget);
  if (cr0 & 0x80000000U) return 0;

  // MOV BYTE [EDX],0; INC EDX; SUB ECX,1; JNZ to MOV.
  static constexpr std::array<std::uint8_t, 9> expected{{
      0xc6, 0x02, 0x00, 0x42, 0x83, 0xe9, 0x01, 0x75, 0xf7}};
  constexpr auto page_bytes = MemoryFabric::kPageSize;
  const auto remaining = std::uint32_t(regs[ECX]);
  const auto dst = std::uint32_t(regs[EDX]);
  if (!remaining) return 0;

  unsigned count = std::min(remaining, step_budget / steps_per_iteration);
  try {
    const auto linear_code = segment_linear(CS, eip, expected.size(), Access::Execute);
    if (expected.size() - 1 > UINT32_MAX - linear_code ||
        !bulk_ram_range(linear_code, expected.size())) return 0;
    const auto code = bus_address(linear_code);
    std::array<std::uint8_t, expected.size()> current;
    memory.read_block(code, current.data(), current.size());
    if (current != expected) return 0;

    const auto linear = segment_linear(DS, dst, 1, Access::Write);
    const auto target = bus_address(linear);
    const auto room = unsigned(page_bytes - target % page_bytes);
    count = std::min(count, room);
    if (count < 2 || count - 1 > UINT32_MAX - dst) return 0;
    (void)segment_linear(DS, dst, count, Access::Write);
    if (!bulk_ram_range(linear, count) ||
        (target < code + current.size() && code < target + count)) return 0;

    // Preflight one page as in the scalar store. If backing fails, the
    // interpreter still reports the exact failing guest instruction.
    mundo_x::ether_next::repeat_ram_value(memory, target, 0, 1, count);
    if (count == room) memory.compact_exact_repeating_page(target);
  } catch (const std::exception&) {
    return 0;
  }

  put_reg(EDX, 4, std::uint64_t(dst) + count);
  // The last SUB replaces every flag affected by INC. Use the scalar ALU.
  put_reg(ECX, 4, alu(5, remaining - count + 1, 1, 4));
  ip_written_ = remaining != count;
  if (!ip_written_) eip = cursor_ & code_mask();
  eflags |= 2;
  const auto steps = count * steps_per_iteration;
  retire_guest_work(steps);
  return steps;
}

inline unsigned Cpu::try_scan_loop_batch(unsigned budget) {
  static constexpr std::array<std::uint8_t, 22> pattern64{
      0x44,0x8d,0x40,0x01,              // LEA R8D,[RAX+1]
      0x48,0xff,0xc2,                   // INC RDX
      0x41,0x8b,0xc0,                   // MOV EAX,R8D
      0x41,0x89,0x81,0xd8,0x2e,0,0,    // MOV [R9+2ED8h],EAX
      0x80,0x3a,0xe8,                   // CMP BYTE [RDX],E8h
      0x75,0xea};                       // JNE to LEA
  static constexpr std::array<std::uint8_t, 17> pattern32{
      0x8d,0x70,0x01,                   // LEA ESI,[EAX+1]
      0x42,                             // INC EDX
      0x8b,0xc6,                        // MOV EAX,ESI
      0x89,0x81,0xc8,0x2e,0,0,         // MOV [ECX+2EC8h],EAX
      0x80,0x3a,0xe8,                   // CMP BYTE [EDX],E8h
      0x75,0xef};                       // JNE to LEA
  constexpr unsigned per_iteration = 6;
  if (budget < 2 * per_iteration || !scan_loop_batch_candidate() ||
      fault || halted || transaction_ || interrupt_shadow_ || stack_segment_shadow_ || !a20_enabled ||
      (eflags & (TF | 0x30000U)) || (dr7_ & 0xffU) || (cpl() != 0 && cpl() != 3) ||
      step_trace_hook || irq_trace_hook)
    return 0;

  const auto long_mode = is_long_mode();
  if (long_mode && opcode_ == 0x72)
    return cursor_ - eip == kByteRangeScanBytes ? try_byte_range_scan(budget) : try_bitmap_zero_scan(budget);
  if (long_mode && cursor_ - eip == kDirectoryEntryScanBytes)
    return try_directory_entry_scan(budget);
  const unsigned length = long_mode ? pattern64.size() : pattern32.size();
  const auto* pattern = long_mode ? pattern64.data() : pattern32.data();
  const std::uint64_t address_limit = long_mode ? UINT64_MAX : UINT32_MAX;
  const auto position = long_mode ? regs[EDX] : std::uint32_t(regs[EDX]);
  const auto object = long_mode ? regs[R9] : std::uint32_t(regs[ECX]);
  const unsigned field = long_mode ? 0x2ed8U : 0x2ec8U;
  if (eip > address_limit - length || position == address_limit || object > address_limit - field - 3)
    return 0;
  const auto input = position + 1;
  const auto output = object + field;
  if (long_mode && (!(cr0 & 0x80000000U) || !(cr4 & 0x20U) || (eip & 0xfffU) > 4096 - length ||
                    (output & 0xfffU) > 4092 || !canonical(output + 3) || !canonical(eip + length - 1)))
    return 0;

  try {
    unsigned mapping_bytes_left = 0;
    const auto code = long_mode ? translate(eip, Access::Execute, nullptr, true) :
                                  segment_linear(CS, eip, length, Access::Execute);
    const auto from = long_mode ? translate(input, Access::Read, nullptr, true, &mapping_bytes_left) :
                                  segment_linear(DS, input, 1, Access::Read);
    const auto to = long_mode ? translate(output, Access::Write, nullptr, true) :
                                segment_linear(DS, output, 4, Access::Write);
    if (!long_mode) {
      if (code > UINT32_MAX - (length - 1) || (to & 0xfffU) > 4092 ||
          !memory.has_writable_ram_representation(to, 4)) return 0;
      const auto& segment = cache_[DS];
      const auto upper = segment.expand_down ? (segment.big ? UINT32_MAX : 0xffffU) : segment.limit;
      mapping_bytes_left = static_cast<unsigned>(std::min<std::uint64_t>(
          {budget / per_iteration, std::uint64_t(upper) - input + 1, UINT32_MAX - from + 1}));
    }
    if (!bulk_ram_range(code, length) ||
        !bulk_ram_range(to, 4) || memory.may_touch_page_tables(to, 4)) return 0;
    const auto overlaps = [](auto left, auto left_bytes, auto right, auto right_bytes) {
      return left < right + right_bytes && right < left + left_bytes;
    };
    if (overlaps(to, 4, code, length)) return 0;
    const auto safe_input = [&](unsigned bytes) {
      return bytes >= 2 && bulk_ram_range(from, bytes) && !overlaps(to, 4, from, bytes);
    };
    // Permissions, accessed bits and physical contiguity hold up to the leaf's
    // end. The caller's IRQ/sampling budget can still require a shorter batch.
    auto maximum = std::min(budget / per_iteration, mapping_bytes_left);
    if (!safe_input(maximum)) {
      // A large mapping can contain a device, an Ether window or a physical
      // alias of the output. Keep the original first-page batch when safe.
      const auto first_page = 4096U - unsigned((long_mode ? input : from) & 0xfffU);
      if (maximum <= first_page || !safe_input(first_page)) return 0;
      maximum = first_page;
    }
    std::array<std::uint8_t, pattern64.size()> actual;
    memory.read_block(code, actual.data(), length);
    if (!std::equal(pattern, pattern + length, actual.begin())) return 0;
    const auto scanned = memory.scan_ram_until_byte(from, maximum, 0xe8);
    const auto count = static_cast<unsigned>(scanned.examined);
    const auto value = std::uint32_t(regs[EAX]) + count;
    std::array<std::uint8_t, 4> saved;
    for (unsigned i = 0; i < saved.size(); ++i) saved[i] = std::uint8_t(value >> (8 * i));
    memory.write_block(to, saved.data(), saved.size());
    if (long_mode) regs[EDX] += count;
    else put_reg(EDX, 4, position + count);
    put_reg(EAX, 4, value);
    put_reg(long_mode ? R8 : ESI, 4, value);
    // The final CMP defines all flags touched by INC.
    (void)alu(7, scanned.last, 0xe8, 1);
    if (scanned.last == 0xe8) {
      eip = cursor_;
      ip_written_ = false;
    }
    retire_guest_work(count * per_iteration);
    scan_loop_iterations_ += count;
    scan_loop_neon_bytes_ += scanned.neon_bytes;
    return count * per_iteration;
  } catch (const std::exception&) {
    return 0; // Faults or A/D updates remain the responsibility of scalar execution.
  }
}

inline unsigned Cpu::try_directory_entry_scan(unsigned budget) {
  // This loop compares a 20-byte key at +30 in each 50-byte record.
  // The final TEST accepts a matching record only if bit zero at +7 is clear.
  static constexpr std::array<std::uint8_t, kDirectoryEntryScanBytes> pattern{
      0x48,0x8b,0x41,0x1e, 0x48,0x3b,0x02, 0x75,0x18,
      0x48,0x8b,0x41,0x26, 0x48,0x3b,0x42,0x08, 0x75,0x0e,
      0x8b,0x41,0x2e, 0x3b,0x42,0x10, 0x75,0x06,
      0xf6,0x41,0x07,0x01, 0x74,0x10,
      0x48,0x8d,0x41,0x32, 0x48,0x3b,0x47,0x38,
      0x48,0x1b,0xc9, 0x48,0x23,0xc8, 0x75,0xcf};
  constexpr unsigned record_bytes = 0x32;
  constexpr unsigned min_steps = 8;
  constexpr auto page_bytes = MemoryFabric::kPageSize;
  if (!can_cache_translations() || !(cr0 & 0x80000000U) || (dr7_ & 0xffU) || !canonical(cursor_))
    return 0;
  auto cursor = regs[ECX];
  const unsigned records = std::min<unsigned>(
      budget / min_steps, (page_bytes - (cursor % page_bytes)) / record_bytes);
  if (!records || cursor > UINT64_MAX - records * record_bytes) return 0;

  std::array<std::uint8_t, page_bytes> records_copy;
  std::array<std::uint8_t, 20> key;
  const std::uint8_t* data;
  const std::uint8_t* basis = nullptr;
  std::uint64_t end;
  try {
    const auto code = counted_loop_ram_address(CS, eip, pattern.size(), Access::Execute);
    if (!code) return 0;
    const auto version = memory.code_page_version(*code);
    // A version describes guest writes. External media or backing may cease
    // to be readable without a guest write; re-read such representations.
    if (!version || directory_code_.physical != *code || directory_code_.version != version ||
        !memory.has_writable_ram_representation(*code, pattern.size())) {
      std::array<std::uint8_t, pattern.size()> actual;
      memory.read_block(*code, actual.data(), actual.size());
      if (actual != pattern) return 0;
      directory_code_ = {*code, memory.watch_code_page(*code)};
    }
    const auto key_address = counted_loop_ram_address(DS, regs[EDX], key.size(), Access::Read);
    const auto end_address = counted_loop_ram_address(DS, regs[EDI] + 0x38, 8, Access::Read);
    const auto source = counted_loop_ram_address(DS, cursor, records * record_bytes, Access::Read);
    if (!key_address || !end_address || !source) return 0;
    memory.read_block(*key_address, key.data(), key.size());
    end = read_ram_span(*end_address, 8);
    // Borrow after all other RAM reads. The scheduler owns the bus (or has
    // joined its workers) through these comparisons, including on APs.
    const auto view = memory.resident_read_view(*source, records * record_bytes);
    data = view.bytes;
    basis = view.xor_base;
    if (!data) {
      memory.read_block(*source, records_copy.data(), records * record_bytes);
      data = records_copy.data();
    }
  } catch (const std::exception&) {
    return 0;
  }

  const auto key_low = little_endian_word(key.data(), 8);
  const auto key_high = little_endian_word(key.data() + 8, 8);
  const auto key_tail = little_endian_word(key.data() + 16, 4);
  unsigned retired = 0, iterations = 0;
  std::uint64_t accumulator = regs[EAX];
  bool matched = false;
  for (unsigned index = 0; index < records; ++index) {
    const auto offset = index * record_bytes;
    const auto field = [&](unsigned at, unsigned bytes) {
      const auto value = little_endian_word(data + offset + at, bytes);
      return basis ? value ^ little_endian_word(basis + offset + at, bytes) : value;
    };
    unsigned comparisons = 3;
    bool accepted = false;
    if (field(0x1e, 8) == key_low) {
      comparisons = 6;
      if (field(0x26, 8) == key_high) {
        comparisons = 9;
        if (field(0x2e, 4) == key_tail) {
          comparisons = 11;
          accepted = (field(7, 1) & 1) == 0;
        }
      }
    }
    const unsigned steps = comparisons + (accepted ? 0 : 5);
    if (steps > budget - retired) break;
    retired += steps;
    ++iterations;
    if (accepted) {
      accumulator = key_tail;
      matched = true;
      break;
    }
    accumulator = cursor + record_bytes;
    cursor = accumulator < end ? accumulator : 0;
    if (!cursor) break;
  }
  if (!retired) return 0;

  regs[EAX] = accumulator;
  regs[ECX] = cursor;
  // Logical operations preserve AF in Mundo X. The preceding successful
  // CMP clears it, while SBB RCX,RCX derives it from the bounds comparison.
  set_flag(AF, !matched && cursor != 0);
  if (matched) (void)alu(4, 0, 1, 1);
  else (void)alu(4, cursor, accumulator, 8);
  ip_written_ = cursor && !matched;
  if (!ip_written_) eip = cursor_;
  retire_guest_work(retired);
  directory_entry_scan_steps_ += retired;
  scan_loop_iterations_ += iterations;
  return retired;
}

inline unsigned Cpu::try_forward_copy_loop_batch(unsigned step_budget) {
  // MOV AL,[ECX]; MOV [EDX+EBX],AL; INC EBX; INC ECX; DEC EDI; TEST EDI,EDI; JG.
  static constexpr std::array<std::uint8_t, 12> pattern{
      0x8a,0x01,0x88,0x04,0x1a,0x43,0x41,0x4f,0x85,0xff,0x7f,0xf4};
  constexpr unsigned steps_per_iteration = 7;
  constexpr auto page_size = MemoryFabric::kPageSize;
  const auto remaining = std::uint32_t(regs[EDI]);
  if (step_budget < 2 * steps_per_iteration || remaining < 2 || remaining > INT32_MAX ||
      !forward_copy_loop_batch_candidate() || fault || halted || transaction_ || interrupt_shadow_ ||
      !a20_enabled || (eflags & (TF | 0x20000U)) || (cpl() != 0 && cpl() != 3) ||
      step_trace_hook || irq_trace_hook) return 0;

  const auto source_offset = std::uint32_t(regs[ECX]);
  const auto target_offset = std::uint32_t(regs[EDX] + regs[EBX]);
  auto count = std::min(remaining, step_budget / steps_per_iteration);
  std::array<std::uint8_t, page_size> bytes;
  try {
    const auto code = segment_linear(CS, eip, pattern.size(), Access::Execute);
    std::array<std::uint8_t, pattern.size()> actual;
    if (pattern.size() - 1 > UINT32_MAX - code || !bulk_ram_range(code, pattern.size()) ||
        !memory.try_read_present_ram_block(code, actual.data(), actual.size()) || actual != pattern)
      return 0;
    const auto source = segment_linear(DS, source_offset, 1, Access::Read);
    const auto target = segment_linear(DS, target_offset, 1, Access::Write);
    count = std::min({count, unsigned(page_size - source % page_size),
                      unsigned(page_size - target % page_size)});
    if (count < 2 || count - 1 > UINT32_MAX - source_offset ||
        count - 1 > UINT32_MAX - target_offset || !bulk_ram_range(source, count) ||
        !bulk_ram_range(target, count) || memory.may_touch_page_tables(target, count) ||
        (target < code + pattern.size() && code < target + count)) return 0;
    (void)segment_linear(DS, source_offset, count, Access::Read);
    (void)segment_linear(DS, target_offset, count, Access::Write);
    if (!memory.has_writable_ram_representation(target, count)) return 0;

    // If a store reaches an upcoming input byte, the scalar loop reads
    // that new value. Repeat the original prefix to reproduce this case.
    const auto seed = target > source && target < source + count
        ? unsigned(target - source) : count;
    if (!memory.try_read_present_ram_block(source, bytes.data(), seed)) return 0;
    for (unsigned copied = seed; copied < count;) {
      const auto chunk = std::min(copied, count - copied);
      std::copy_n(bytes.data(), chunk, bytes.data() + copied);
      copied += chunk;
    }
    memory.write_block(target, bytes.data(), count);
  } catch (const std::exception&) {
    return 0;
  }

  set_reg8(EAX, bytes[count - 1]);
  put_reg(EBX, 4, std::uint32_t(regs[EBX]) + count);
  put_reg(ECX, 4, source_offset + count);
  const auto left = remaining - count;
  put_reg(EDI, 4, left);
  (void)alu(4, left, left, 4);
  ip_written_ = left != 0;
  if (!ip_written_) eip = cursor_ & code_mask();
  eflags |= 2;
  const auto steps = count * steps_per_iteration;
  retire_guest_work(steps);
  return steps;
}

inline void Cpu::string_operation(std::uint8_t op) {
  if (repeat_ && index(ECX) == 0) return;
  const unsigned bytes = (op & 1U) ? (op < 0x70 ? (op32_ ? 4 : 2) : width()) : 1;
  const auto src = index(ESI), dst = index(EDI);
  bool compare = false;
  switch (op & 0xfeU) {
    case 0xa4: {
      const auto value = read_segment(data_segment(), src, bytes);
      write_segment(ES, dst, bytes, value);
      advance_index(ESI, bytes); advance_index(EDI, bytes); break;
    }
    case 0xa6:
      (void)alu(7, read_segment(data_segment(), src, bytes),
                read_segment(ES, dst, bytes), bytes);
      advance_index(ESI, bytes); advance_index(EDI, bytes); compare = true; break;
    case 0xaa:
      write_segment(ES, dst, bytes, get_reg(EAX, bytes));
      advance_index(EDI, bytes); break;
    case 0xac:
      put_reg(EAX, bytes, read_segment(data_segment(), src, bytes));
      advance_index(ESI, bytes); break;
    case 0xae:
      (void)alu(7, get_reg(EAX, bytes), read_segment(ES, dst, bytes), bytes);
      advance_index(EDI, bytes); compare = true; break;
    case 0x6c: {
      const auto address = segment_linear(ES, dst, bytes, Access::Write);
      // Validate and reserve destination backing before consuming port input.
      for (unsigned i = 0; i < bytes; ++i)
        memory.prepare_write(physical_index(translate(address + i, Access::Write)), 1);
      write_linear(address, bytes, port_in(reg16(EDX), bytes));
      advance_index(EDI, bytes); break;
    }
    case 0x6e: {
      const auto value = read_segment(data_segment(), src, bytes);
      port_out(reg16(EDX), bytes, value);
      advance_index(ESI, bytes); break;
    }
    default: fail("unknown string instruction", FaultCode::InvalidInstruction);
  }
  if (repeat_) {
    put_index(ECX, index(ECX) - 1);
    if (index(ECX) != 0 && (!compare || (repeat_ == 0xf3 ? flag(ZF) : !flag(ZF)))) {
      // Decode again on the next bounded step, permitting host cancellation.
      eip = start_ip_; ip_written_ = true;
    }
  }
}

inline std::uint64_t Cpu::shift_register_result(unsigned operation, unsigned bytes, unsigned count,
                                                std::uint64_t original) {
  count &= bytes == 8 ? 63 : 31;
  const auto value_mask = mask(bytes);
  original &= value_mask;
  if (!count) return original;
  const auto sign = sign_bit(bytes);
  const bool left = operation == 4 || operation == 6;
  auto value = left ? (original << count) & value_mask : original >> count;
  if (operation == 7 && (original & sign)) value |= value_mask ^ (value_mask >> count);
  set_flag(CF, (original >> (left ? bytes * 8 - count : count - 1)) & 1);
  szp(value, bytes);
  if (count == 1)
    set_flag(OF, left ? ((value & sign) != 0) != flag(CF) : operation == 5 && (original & sign));
  return value;
}

inline void Cpu::shift(const ModRM& m, unsigned bytes, unsigned count) {
  count &= bytes == 8 ? 63 : 31;
  const auto original = get(m.rm, bytes);
  if (m.rm.is_register && bytes >= 4 && m.group >= 4) {
    put(m.rm, bytes, shift_register_result(m.group, bytes, count, original));
    return;
  }
  // The destination is still written for a zero count. In long mode an r32
  // destination therefore clears its high half, while RFLAGS stay unchanged.
  if (count == 0) { put(m.rm, bytes, original); return; }
  const auto bits = 8U * bytes;
  const auto mask_value = mask(bytes), sign = sign_bit(bytes);
  auto value = original;
  const auto operation = m.group;
  unsigned effective = count;
  if (operation <= 1) effective %= bits;
  if (operation == 2 || operation == 3) effective %= (bits + 1);
  if ((operation == 2 || operation == 3) && effective == 0) { put(m.rm, bytes, original); return; }
  if (operation <= 1 && effective) {
    const auto left = operation == 0 ? effective : bits - effective;
    value = ((value << left) | (value >> (bits - left))) & mask_value;
    effective = 0;
  }
  for (unsigned i = 0; i < effective; ++i) {
    const bool old_cf = flag(CF);
    switch (operation) {
      case 2: set_flag(CF, (value & sign) != 0); value = ((value << 1) | (old_cf ? 1U : 0U)) & mask_value; break;
      case 3: set_flag(CF, (value & 1) != 0); value = (value >> 1) | (old_cf ? sign : 0U); break;
      case 4: case 6: set_flag(CF, (value & sign) != 0); value = (value << 1) & mask_value; break;
      case 5: set_flag(CF, (value & 1) != 0); value >>= 1; break;
      case 7: set_flag(CF, (value & 1) != 0); value = (value >> 1) | (value & sign); break;
    }
  }
  if (operation == 0) set_flag(CF, (value & 1) != 0);
  if (operation == 1) set_flag(CF, (value & sign) != 0);
  if (operation >= 4) szp(value, bytes);
  if (count == 1) {
    if (operation == 0 || operation == 2 || operation == 4 || operation == 6)
      set_flag(OF, ((value & sign) != 0) != flag(CF));
    else if (operation == 1 || operation == 3)
      set_flag(OF, ((value & sign) != 0) != ((value & (sign >> 1)) != 0));
    else if (operation == 5) set_flag(OF, (original & sign) != 0);
    else set_flag(OF, false);
  }
  // OF for a multi-bit shift/rotate, and AF for shifts, are undefined; preserve.
  put(m.rm, bytes, value);
}

inline void Cpu::double_shift(const ModRM& m, unsigned bytes, unsigned count, bool left) {
  // Intel SDM Vol. 2B, SHLD/SHRD: the mask depends on operand size, not on
  // address size. Fetch/decode the entire instruction before resolving RIP.
  // https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html
  count &= bytes == 8 ? 63 : 31;
  const auto original = get(m.rm, bytes);
  // A zero count preserves flags but still writes the destination, including
  // zero-extension of an r32 destination in long mode and memory protection.
  if (count == 0) { put(m.rm, bytes, original); return; }
  const auto source = get_reg(m.reg, bytes);
  const unsigned bits = bytes * 8U;
  std::uint64_t value;
  if (count > bits) {
    // Only the 16-bit form can reach this case after masking. Intel leaves its
    // result and arithmetic flags undefined. Our deterministic policy rotates
    // the concatenated 32-bit pair and preserves those flags; callers must not
    // rely on this policy as an architectural guarantee. Counts are 17..31,
    // so neither expression can invoke an oversized or negative C++ shift.
    const auto pair = std::uint32_t(left ? (original << 16) | source
                                         : (source << 16) | original);
    const auto rotated = left ? std::uint32_t((pair << count) | (pair >> (32U - count)))
                              : std::uint32_t((pair >> count) | (pair << (32U - count)));
    put(m.rm, bytes, left ? rotated >> 16 : rotated & 0xffffU);
    return;
  }
  // A full-width count is possible only for 16-bit operands. Handle it
  // separately so a 64-bit C++ operand is never shifted by 64.
  if (count == bits) value = source;
  else value = left ? (original << count) | (source >> (bits - count))
                    : (original >> count) | (source << (bits - count));
  value &= mask(bytes);
  set_flag(CF, ((original >> (left ? bits - count : count - 1)) & 1U) != 0);
  szp(value, bytes);
  if (count == 1) set_flag(OF, ((original ^ value) & sign_bit(bytes)) != 0);
  // AF is undefined for every nonzero shift; OF is undefined for count > 1.
  // Preserve both wherever the architecture does not define their value.
  put(m.rm, bytes, value);
}

inline void Cpu::multiply_signed(unsigned destination, std::uint64_t a,
                                 std::uint64_t b, unsigned bytes) {
  bool overflow;
  if (bytes == 8) {
    const auto product = wide_integer::multiply_signed(a, b);
    overflow = product.high != (product.low & sign_bit(8) ? UINT64_MAX : 0);
    put_reg(destination, bytes, product.low);
  } else {
    const auto product = signed_value(a, bytes) * signed_value(b, bytes);
    const auto low = std::uint64_t(product);
    overflow = product != signed_value(low, bytes);
    put_reg(destination, bytes, low);
  }
  set_flag(CF, overflow); set_flag(OF, overflow);
}

inline void Cpu::group3_wide(unsigned operation, std::uint64_t operand) {
  const auto low = get_reg(EAX, 8), high = get_reg(EDX, 8);
  const auto sign = sign_bit(8);
  const bool is_signed = (operation & 1U) != 0;
  if (operation < 6) {
    const auto product = is_signed ? wide_integer::multiply_signed(low, operand)
        : wide_integer::multiply(low, operand);
    const bool overflow = product.high != (is_signed && (product.low & sign) ? UINT64_MAX : 0);
    put_reg(EAX, 8, product.low); put_reg(EDX, 8, product.high);
    set_flag(CF, overflow); set_flag(OF, overflow);
    return;
  }
  if (!operand) fail("integer divide by zero", FaultCode::DivideError);
  const bool negative_dividend = is_signed && (high & sign);
  const bool negative_divisor = is_signed && (operand & sign);
  const bool negative_quotient = negative_dividend != negative_divisor;
  const wide_integer::DoubleWord dividend{high, low};
  const auto magnitude = negative_dividend ? wide_integer::negate(dividend) : dividend;
  const auto divisor = negative_divisor ? std::uint64_t{0} - operand : operand;
  if (magnitude.high >= divisor) fail("integer quotient overflow", FaultCode::DivideError);
  const auto result = wide_integer::divide(magnitude, divisor);
  if (is_signed && result.quotient > (negative_quotient ? sign : sign - 1))
    fail("signed integer quotient overflow", FaultCode::DivideError);
  put_reg(EAX, 8, negative_quotient ? std::uint64_t{0} - result.quotient : result.quotient);
  put_reg(EDX, 8, negative_dividend ? std::uint64_t{0} - result.remainder : result.remainder);
}

inline void Cpu::group3(const ModRM& m, unsigned bytes) {
  require_lock_destination(m.rm, m.group == 2 || m.group == 3);
  if (m.group == 2 || m.group == 3) {
    modify_operand(m.rm, bytes, [&](std::uint64_t old) {
      return m.group == 2 ? ~old : alu(5, 0, old, bytes);
    });
    return;
  }
  if (m.group == 0) {
    const auto value = arithmetic_immediate(bytes); // RIP base follows the complete instruction.
    (void)alu(4, get(m.rm, bytes), value, bytes); return;
  }
  const auto operand = get(m.rm, bytes);
  if (bytes == 8 && m.group >= 4) { group3_wide(m.group, operand); return; }
  const auto bits = bytes * 8U;
  const auto maximum = mask(bytes);
  switch (m.group) {
    case 1: fail("reserved group-3 encoding", FaultCode::InvalidInstruction);
    case 4: case 5: {
      std::uint64_t product;
      bool overflow;
      if (m.group == 4) {
        product = std::uint64_t(get_reg(EAX, bytes)) * operand;
        overflow = (product >> bits) != 0;
      } else {
        const auto signed_product = signed_value(get_reg(EAX, bytes), bytes) * signed_value(operand, bytes);
        product = std::uint64_t(signed_product);
        overflow = signed_value(std::uint32_t(product) & maximum, bytes) != signed_product;
      }
      if (bytes == 1) set_reg16(EAX, std::uint16_t(product));
      else { put_reg(EAX, bytes, std::uint32_t(product)); put_reg(EDX, bytes, std::uint32_t(product >> bits)); }
      set_flag(CF, overflow); set_flag(OF, overflow); return;
    }
    case 6: case 7: {
      if (operand == 0) fail("integer divide by zero", FaultCode::DivideError);
      const std::uint64_t dividend = bytes == 1 ? reg16(EAX)
          : (std::uint64_t(get_reg(EDX, bytes)) << bits) | get_reg(EAX, bytes);
      std::uint32_t quotient, remainder;
      if (m.group == 6) {
        const auto q = dividend / operand;
        if (q > maximum) fail("integer quotient overflow", FaultCode::DivideError);
        quotient = std::uint32_t(q); remainder = std::uint32_t(dividend % operand);
      } else {
        std::int64_t signed_dividend;
        if (bytes == 1) signed_dividend = signed_value(std::uint32_t(dividend), 2);
        else if (bytes == 2) signed_dividend = signed_value(std::uint32_t(dividend), 4);
        else {
          // Avoid implementation-defined conversion of unsigned > INT64_MAX.
          signed_dividend = (dividend & (std::uint64_t{1} << 63))
              ? -1 - std::int64_t(~dividend) : std::int64_t(dividend);
        }
        const auto divisor = signed_value(operand, bytes);
        if (signed_dividend == std::numeric_limits<std::int64_t>::min() && divisor == -1)
          fail("signed integer quotient overflow", FaultCode::DivideError);
        const auto q = signed_dividend / divisor;
        const auto min_q = -(std::int64_t{1} << (bits - 1));
        const auto max_q = (std::int64_t{1} << (bits - 1)) - 1;
        if (q < min_q || q > max_q) fail("signed integer quotient overflow", FaultCode::DivideError);
        quotient = std::uint32_t(q); remainder = std::uint32_t(signed_dividend % divisor);
      }
      if (bytes == 1) { set_reg8(0, std::uint8_t(quotient)); set_reg8(4, std::uint8_t(remainder)); }
      else { put_reg(EAX, bytes, quotient); put_reg(EDX, bytes, remainder); }
      // All arithmetic status flags are undefined after DIV/IDIV: preserve.
      return;
    }
  }
}

inline bool Cpu::try_adx(unsigned subopcode) {
  if (subopcode != 0xf6) return false;
  const bool adcx = operand_override_ && !repeat_;
  const bool adox = !operand_override_ && repeat_ == 0xf3;
  if (!adcx && !adox) fail("invalid ADCX/ADOX prefix", FaultCode::InvalidInstruction);

  // 66 and F3 select different carry chains. Both use 32-bit operands
  // unless a long-mode REX.W selects 64 bits.
  const unsigned bytes = (rex_ & 8U) ? 8 : 4;
  const auto operands = modrm();
  const auto lhs = get_reg(operands.reg, bytes);
  const auto rhs = get(operands.rm, bytes);
  const auto carry_flag = adcx ? CF : OF;
  const auto sum = (lhs + rhs) & mask(bytes);
  const auto result = (sum + unsigned(flag(carry_flag))) & mask(bytes);
  put_reg(operands.reg, bytes, result);
  set_flag(carry_flag, sum < lhs || result < sum);
  return true;
}

#include "x86_sha.inc"
#include "x86_aes.inc"

inline void Cpu::extended() {
  const auto op = fetch8(); opcode_ = std::uint16_t(0x0f00U | op);
  const auto bytes = width();
  if (lock_prefix_) {
    switch (op) {
      case 0xab: case 0xb3: case 0xbb: case 0xba:
      case 0xb0: case 0xb1: case 0xc0: case 0xc1: case 0xc7:
        break;
      default: fail("LOCK prefix is invalid for this opcode", FaultCode::InvalidInstruction);
    }
  }
  if (try_sse3(op) || try_mmx(op)) return;
  if (op >= 0x40 && op <= 0x4f) {  // CMOVcc
    const auto m = modrm();
    const auto source = get(m.rm, bytes); // A false condition does not suppress source faults.
    if (condition(op & 15)) put_reg(m.reg, bytes, source);
    else if (bytes == 4 && (efer & 0x400U)) put_reg(m.reg, bytes, get_reg(m.reg, bytes));
    return;
  }
  if (op >= 0x80 && op <= 0x8f) {
    const auto displacement_width = is_long_mode() ? 4 : bytes;
    const auto disp = signed_value(immediate(displacement_width), displacement_width);
    if (condition(op & 15)) relative(disp, bytes);
    return;
  }
  if (op >= 0x90 && op <= 0x9f) { const auto m = modrm(); put(m.rm, 1, condition(op & 15) ? 1 : 0); return; }
  if (op >= 0xc8 && op <= 0xcf) {
    if (bytes == 2) fail("16-bit BSWAP has no defined result", FaultCode::UnsupportedState);
    const unsigned r = (op & 7) + ((rex_ & 1) ? 8 : 0);
    put_reg(r, bytes, reverse_bytes(get_reg(r, bytes), bytes));
    return;
  }
  if(op==0x58||op==0x59||op==0x5c||op==0x5e||
     op==0x51||op==0x5d||op==0x5f) {
    sse_float(op);return;
  }
  if(op==0x2a||op==0x2c||op==0x2d||op==0x2e||op==0x2f) {
    sse2_scalar_misc(op);return;
  }
  if((op==0x10||op==0x11)&&repeat_) { // MOVSS/MOVSD xmm/mem
    if(operand_override_)fail("conflicting scalar MOV prefixes",FaultCode::InvalidInstruction);
    require_sse_state();
    const auto m=modrm();require_xmm(m.reg);
    const unsigned n=repeat_==0xf3?4:8;
    if(op==0x10) {
      if(m.rm.is_register) {
        require_xmm(m.rm.index);
        packed_set(xmm[m.reg],0,n,packed_lane(xmm[m.rm.index],0,n));
      }else {
        const auto bits=get(m.rm,n);
        xmm[m.reg].fill(0);
        packed_set(xmm[m.reg],0,n,bits);
      }
    }else {
      const auto bits=packed_lane(xmm[m.reg],0,n);
      if(m.rm.is_register){require_xmm(m.rm.index);packed_set(xmm[m.rm.index],0,n,bits);}
      else put(m.rm,n,bits);
    }
    return;
  }
  switch (op) {
    case 0x38: {
      const auto subopcode = fetch8();
      if (try_adx(subopcode)) return;
      if (subopcode >= 0xc8 && subopcode <= 0xcd) {
        sha_extension(op, subopcode);
        return;
      }
      if (subopcode >= 0xdb && subopcode <= 0xdf) {
        aes_extension(op, subopcode);
        return;
      }
      if (try_ssse3(subopcode)) return;
      if (subopcode == 0x37) {
        sse42_compare_qwords();
        return;
      }
      if (subopcode != 0xf0 && subopcode != 0xf1)
        fail("0F 38 opcode is not implemented", FaultCode::UnsupportedOpcode);
      // F2 selects CRC32. The unprefixed map uses the same opcodes for MOVBE.
      if (repeat_ == 0xf3) fail("REP is invalid for MOVBE", FaultCode::InvalidInstruction);
      const auto operands = modrm();
      if (!repeat_) {
        require_memory(operands.rm);
        if (subopcode == 0xf0)
          put_reg(operands.reg, bytes, reverse_bytes(get(operands.rm, bytes), bytes));
        else
          put(operands.rm, bytes, reverse_bytes(get_reg(operands.reg, bytes), bytes));
        return;
      }
      const unsigned source_bytes = subopcode == 0xf0 ? 1 : bytes;
      auto source = get(operands.rm, source_bytes);
      auto crc = std::uint32_t(get_reg(operands.reg, 4));
      static constexpr auto table = [] {
        // Reflected Castagnoli polynomial. The accumulator has no initial or final XOR.
        std::array<std::uint32_t, 256> result{};
        for (unsigned byte = 0; byte < result.size(); ++byte) {
          std::uint32_t entry = byte;
          for (unsigned bit = 0; bit < 8; ++bit)
            entry = (entry >> 1) ^ ((entry & 1) ? 0x82f63b78U : 0);
          result[byte] = entry;
        }
        return result;
      }();
      for (unsigned i = 0; i < source_bytes; ++i) {
        crc = (crc >> 8) ^ table[(crc ^ source) & 0xffU];
        source >>= 8;
      }
      // Both destination forms zero the upper dword and preserve EFLAGS.
      put_reg(operands.reg, 4, crc);
      return;
    }
    case 0x3a: {
      const auto subopcode = fetch8();
      if (subopcode == 0x44) { // 66 PCLMULQDQ xmm, xmm/m128, imm8.
        if (!operand_override_ || repeat_)
          fail("PCLMULQDQ requires the 66 mandatory prefix", FaultCode::InvalidInstruction);
        const auto operands = modrm();
        const auto selector = fetch8();
        require_sse_state();
        require_xmm(operands.reg);
        const auto source = read_xmm_operand(operands.rm, true);
        auto& destination = xmm[operands.reg];
        // Multiply polynomials over GF(2). Only immediate bits 0 and 4 select lanes.
        auto multiplicand_low = packed_lane(destination, (selector & 1U) * 8, 8);
        auto multiplier = packed_lane(source, ((selector >> 4) & 1U) * 8, 8);
        std::uint64_t multiplicand_high = 0, product_low = 0, product_high = 0;
        for (; multiplier; multiplier >>= 1) {
          if (multiplier & 1U) {
            product_low ^= multiplicand_low;
            product_high ^= multiplicand_high;
          }
          multiplicand_high = (multiplicand_high << 1) | (multiplicand_low >> 63);
          multiplicand_low <<= 1;
        }
        packed_set(destination, 0, 8, product_low);
        packed_set(destination, 8, 8, product_high);
        return;
      }
      if (subopcode == 0xcc) {
        sha_extension(op, subopcode);
        return;
      }
      if (subopcode == 0xdf) {
        aes_extension(op, subopcode);
        return;
      }
      if (try_ssse3(subopcode, true)) return;
      if (subopcode >= 0x60 && subopcode <= 0x63) {
        sse42_compare_strings(subopcode);
        return;
      }
      fail("0F 3A opcode is not implemented", FaultCode::UnsupportedOpcode);
    }
    case 0x5a: sse2_convert_precision();return;
    case 0x5b: sse2_convert_dword();return;
    case 0x52: case 0x53: sse_approximate(op);return;
    case 0xe6: // CVTDQ2PD, CVTPD2DQ, CVTTPD2DQ
      sse2_convert_packed();return;
    case 0x54: case 0x55: case 0x56: case 0x57: { // AND/ANDN/OR/XOR PS and PD
      if(repeat_)fail("invalid packed logical SSE prefix",FaultCode::InvalidInstruction);
      require_sse_state();
      const auto m=modrm();require_xmm(m.reg);
      const auto source=read_xmm_operand(m.rm,true);
      for(unsigned i=0;i<16;++i){
        const auto lhs=xmm[m.reg][i],rhs=source[i];
        xmm[m.reg][i]=op==0x54?(lhs&rhs):
                       op==0x55?(std::uint8_t(~lhs)&rhs):
                       op==0x56?(lhs|rhs):std::uint8_t(lhs^rhs);
      }
      return;
    }
    case 0x50: { // MOVMSKPS/MOVMSKPD r32, xmm
      if(repeat_)fail("invalid MOVMSK prefix",FaultCode::InvalidInstruction);
      require_sse_state();
      const auto m=modrm();
      if(!m.rm.is_register)fail("MOVMSK source must be XMM",FaultCode::InvalidInstruction);
      require_xmm(m.rm.index);
      const unsigned n=operand_override_?8:4;
      unsigned bits=0;
      for(unsigned i=0;i<16/n;++i)bits|=unsigned(xmm[m.rm.index][(i+1)*n-1]>>7)<<i;
      put_reg(m.reg,4,bits);
      return;
    }
    case 0xc2: { // CMPPS/CMPSS/CMPPD/CMPSD imm8
      sse_cmp_vector();
      return;
    }
    case 0xc6: { // SHUFPS/SHUFPD xmm, xmm/m128, imm8
      if(repeat_)fail("invalid SHUFPS/SHUFPD prefix",FaultCode::InvalidInstruction);
      require_sse_state();
      const auto m=modrm();require_xmm(m.reg);
      const auto order=unsigned(immediate(1));
      const auto src=read_xmm_operand(m.rm,true);
      const auto dst=xmm[m.reg];
      const unsigned n=operand_override_?8:4, bits=operand_override_?1:2;
      for(unsigned i=0;i<16/n;++i) {
        const auto lane=(order>>(bits*i))&((1U<<bits)-1);
        packed_set(xmm[m.reg],i*n,n,packed_lane(i*n<8?dst:src,lane*n,n));
      }
      return;
    }
    case 0x14: case 0x15: { // UNPCKL/UNPCKH PS and PD
      if(repeat_)fail("invalid UNPCK prefix",FaultCode::InvalidInstruction);
      require_sse_state();
      const auto m=modrm();require_xmm(m.reg);
      const auto dst=xmm[m.reg],src=read_xmm_operand(m.rm,true);
      const unsigned n=operand_override_?8:4,start=op==0x15?8:0;
      for(unsigned offset=0;offset<8;offset+=n) {
        packed_set(xmm[m.reg],2*offset,n,packed_lane(dst,start+offset,n));
        packed_set(xmm[m.reg],2*offset+n,n,packed_lane(src,start+offset,n));
      }
      return;
    }
    case 0x12: case 0x13: case 0x16: case 0x17: { // MOVL/MOVH PS and PD
      if(repeat_)fail("unsupported MOVL/MOVH prefix",FaultCode::UnsupportedOpcode);
      require_sse_state();
      const auto m=modrm();require_xmm(m.reg);
      const unsigned at=(op==0x16||op==0x17)?8U:0U;
      if(m.rm.is_register) {
        if(operand_override_||op==0x13||op==0x17)
          fail("MOVL/MOVH requires a memory operand",FaultCode::InvalidInstruction);
        require_xmm(m.rm.index);
        packed_set(xmm[m.reg],at,8,packed_lane(xmm[m.rm.index],8-at,8));
      }else if(op==0x12||op==0x16)
        packed_set(xmm[m.reg],at,8,get(m.rm,8));
      else put(m.rm,8,packed_lane(xmm[m.reg],at,8));
      return;
    }
    case 0xdb: case 0xdf: case 0xeb: // PAND/PANDN/POR
    case 0x60: case 0x61: case 0x62: case 0x6c: // PUNPCKL
    case 0x68: case 0x69: case 0x6a: case 0x6d: // PUNPCKH
    case 0x63: case 0x67: case 0x6b: // PACKSSWB, PACKUSWB, PACKSSDW
    case 0x74: case 0x75: case 0x76: // PCMPEQ
    case 0x64: case 0x65: case 0x66: // PCMPGT
    case 0xfc: case 0xfd: case 0xfe: case 0xd4: // PADD
    case 0xf8: case 0xf9: case 0xfa: case 0xfb: // PSUB
    case 0xd8: case 0xd9: case 0xdc: case 0xdd: // Unsigned saturating PSUB/PADD
    case 0xe8: case 0xe9: case 0xec: case 0xed: // Signed saturating PSUB/PADD
    case 0xd5: case 0xe4: case 0xe5: case 0xf4: case 0xf5: // Packed multiplication
    case 0xda: case 0xde: case 0xea: case 0xee: // PMIN/PMAX
    case 0xe0: case 0xe3: case 0xf6: // PAVG/PSADBW
    case 0xd1: case 0xd2: case 0xd3: // PSRL
    case 0xe1: case 0xe2: // PSRA
    case 0xf1: case 0xf2: case 0xf3: // PSLL
      sse_integer(op); return;
    case 0x71: case 0x72: case 0x73:
      sse_integer_shift_immediate(op);
      return;
    case 0x70: { // PSHUFD, PSHUFLW, PSHUFHW xmm, xmm/m128, imm8.
      if(operand_override_ == (repeat_ != 0))
        fail("packed integer shuffle requires 66, F2 or F3",FaultCode::UnsupportedOpcode);
      require_sse_state();
      const auto m=modrm();require_xmm(m.reg);
      // Consume the immediate BEFORE resolving RIP-relative memory operands.
      const auto order=unsigned(immediate(1));
      const auto source=read_xmm_operand(m.rm,true);
      const unsigned bytes=operand_override_?4U:2U;
      const unsigned start=repeat_==0xf3?8U:0U;
      auto result=source;
      for(unsigned lane=0;lane<4;++lane)
        packed_set(result,start+lane*bytes,bytes,
                   packed_lane(source,start+((order>>(lane*2))&3U)*bytes,bytes));
      xmm[m.reg]=result;
      return;
    }
    case 0xc4: case 0xc5: { // PINSRW / PEXTRW.
      if (!operand_override_ || repeat_)
        fail("PINSRW/PEXTRW XMM form requires 66", FaultCode::UnsupportedOpcode);
      require_sse_state();
      const auto m = modrm();
      const auto lane = unsigned(immediate(1)) & 7U;
      if (op == 0xc4) {
        require_xmm(m.reg);
        packed_set(xmm[m.reg], lane * 2, 2, get(m.rm, 2));
      } else {
        if (!m.rm.is_register)
          fail("PEXTRW source must be an XMM register", FaultCode::InvalidInstruction);
        require_xmm(m.rm.index);
        put_reg(m.reg, 4, packed_lane(xmm[m.rm.index], lane * 2, 2));
      }
      return;
    }
    case 0xe7: { // MOVNTDQ m128, xmm. Cached writes share the same RAM path.
      if (!operand_override_ || repeat_)
        fail("MOVNTDQ requires 66", FaultCode::UnsupportedOpcode);
      require_sse_state();
      const auto m = modrm();
      require_memory(m.rm);
      require_xmm(m.reg);
      write_xmm_operand(m.rm, xmm[m.reg], true);
      last_movntdq_end_ip_ = cursor_;
      return;
    }
    case 0xd7: { // PMOVMSKB r32, xmm
      if(!operand_override_||repeat_)
        fail("PMOVMSKB requires 66 prefix",FaultCode::UnsupportedOpcode);
      require_sse_state();
      const auto m=modrm();
      if(!m.rm.is_register)
        fail("PMOVMSKB source must be XMM register",FaultCode::InvalidInstruction);
      require_xmm(m.rm.index);
      std::uint32_t mask=0;
      for(unsigned i=0;i<16;++i)mask|=std::uint32_t(xmm[m.rm.index][i]>>7)<<i;
      put_reg(m.reg,4,mask);
      return;
    }
    case 0x6e: case 0x7e: { // 66 MOVD/MOVQ, F3 MOVQ xmm load
      if(!operand_override_&&!(op==0x7e&&repeat_==0xf3))
        fail("MOVD/MOVQ mandatory prefix missing",FaultCode::UnsupportedOpcode);
      if(operand_override_&&repeat_)
        fail("conflicting MOVD/MOVQ prefixes",FaultCode::InvalidInstruction);
      require_sse_state();
      const auto m=modrm();require_xmm(m.reg);
      const unsigned n=(is_long_mode()&&(rex_&8))||repeat_==0xf3?8U:4U;
      if(op==0x6e||(op==0x7e&&repeat_==0xf3)) {
        const auto value=(op==0x7e&&repeat_==0xf3&&m.rm.is_register)
          ?(require_xmm(m.rm.index),packed_lane(xmm[m.rm.index],0,8))
          :get(m.rm,n);
        xmm[m.reg].fill(0);
        packed_set(xmm[m.reg],0,n,value);
      }else{
        put(m.rm,n,packed_lane(xmm[m.reg],0,n));
      }
      return;
    }
    case 0xd6: { // 66 MOVQ xmm/m64, xmm low64
      if(!operand_override_||repeat_)
        fail("MOVQ xmm store requires 66 prefix",FaultCode::UnsupportedOpcode);
      require_sse_state();
      const auto m=modrm();require_xmm(m.reg);
      const auto low=packed_lane(xmm[m.reg],0,8);
      if(m.rm.is_register) {
        require_xmm(m.rm.index);
        xmm[m.rm.index].fill(0);
        packed_set(xmm[m.rm.index],0,8,low);
      }else put(m.rm,8,low);
      return;
    }
    case 0x2b: { // MOVNTPS/MOVNTPD xmm to aligned memory
      if(repeat_)fail("invalid MOVNT prefix",FaultCode::InvalidInstruction);
      require_sse_state();
      const auto m=modrm();require_memory(m.rm);require_xmm(m.reg);
      write_xmm_operand(m.rm,xmm[m.reg],true);
      return;
    }
    case 0xc3: { // MOVNTI uses GPRs, without requiring OSFXSR/cleared TS.
      if(operand_override_||repeat_)
        fail("invalid MOVNTI prefix",FaultCode::InvalidInstruction);
      const auto m=modrm();require_memory(m.rm);
      const unsigned amount=is_long_mode()&&(rex_&8U)?8U:4U;
      put(m.rm,amount,get_reg(m.reg,amount));
      return;
    }
    case 0xf7: { // MASKMOVDQU xmm data, xmm mask, implicit DS:(R)DI.
      if(!operand_override_||repeat_)
        fail("MASKMOVDQU requires 66 prefix",FaultCode::UnsupportedOpcode);
      require_sse_state();
      const auto m=modrm();
      if(!m.rm.is_register)fail("MASKMOVDQU mask must be XMM",FaultCode::InvalidInstruction);
      require_xmm(m.reg);require_xmm(m.rm.index);
      masked_store(xmm[m.reg],xmm[m.rm.index],16);
      return;
    }
    case 0x10: case 0x11: case 0x28: case 0x29: { // MOVU/MOVA PS and PD
      if(repeat_)fail("invalid packed MOV prefix",FaultCode::InvalidInstruction);
      require_sse_state();
      const auto m=modrm();require_xmm(m.reg);
      const bool aligned=op==0x28||op==0x29;
      if(op==0x10||op==0x28)xmm[m.reg]=read_xmm_operand(m.rm,aligned);
      else write_xmm_operand(m.rm,xmm[m.reg],aligned);
      if(op==0x28 && decoded_.size()==3 && decoded_[2]==0xc4) last_xmm_copy_end_ip_=cursor_;
      return;
    }
    case 0x6f: case 0x7f: { // 66 MOVDQA / F3 MOVDQU
      if(!operand_override_&&repeat_!=0xf3)
        fail("SSE2 MOVDQA/MOVDQU requires 66/F3 prefix",FaultCode::UnsupportedOpcode);
      if(operand_override_&&repeat_)
        fail("conflicting SSE2 mandatory prefixes",FaultCode::InvalidInstruction);
      require_sse_state();
      const auto m=modrm();require_xmm(m.reg);
#if defined(MUNDO_X_PC_ETHER_NEXT)
      if (try_ether_next(m)) return;
#endif
      const bool aligned=operand_override_;
      if(op==0x6f)xmm[m.reg]=read_xmm_operand(m.rm,aligned);
      else write_xmm_operand(m.rm,xmm[m.reg],aligned);
      return;
    }
    case 0xef: { // 66 PXOR xmm, xmm/m128
      if(!operand_override_||repeat_)
        fail("PXOR xmm requires 66 prefix",FaultCode::UnsupportedOpcode);
      require_sse_state();
      const auto m=modrm();require_xmm(m.reg);
#if defined(MUNDO_X_PC_ETHER_NEXT)
      if (try_ether_next(m)) return;
#endif
      const auto rhs=read_xmm_operand(m.rm,true);
      for(unsigned i=0;i<16;++i)xmm[m.reg][i]^=rhs[i];
      return;
    }
    case 0xae: { // FX state, MXCSR, fences and CLFLUSH
      if(operand_override_||repeat_)
        fail("unsupported 0F AE mandatory prefix",FaultCode::InvalidInstruction);
      const auto m=modrm();
      if(m.rm.is_register&&m.group>=5)
        return; // The single-vCPU memory bus executes accesses in order.
      if(!m.rm.is_register&&m.group==7) {
        const auto linear_address=segment_linear(m.rm.segment,operand_offset(m.rm),1,Access::Read);
        // CLFLUSH checks read permissions even though this CPU has no caches to flush.
        (void)translate(linear_address,Access::Read);
        return;
      }
      require_memory(m.rm);
      if(m.group==0||m.group==1){fxstate(m.rm,m.group==1);return;}
      if(m.group!=2&&m.group!=3)
        fail("0F AE operation not implemented",FaultCode::UnsupportedOpcode);
      require_sse_state();
      const auto address=segment_linear(m.rm.segment,operand_offset(m.rm),4,
                                       m.group==2?Access::Read:Access::Write);
      if(m.group==2){
        const auto candidate=std::uint32_t(read_linear(address,4));
        if(candidate&~kMxcsrMask)
          fail("LDMXCSR reserved bits",FaultCode::ProtectionFault);
        mxcsr=candidate;
      }else write_linear(address,4,mxcsr);
      return;
    }
    case 0x1f: { // Multi-byte NOP (0F 1F /0).
      if (modrm().group != 0)
        fail("reserved multi-byte NOP encoding", FaultCode::InvalidInstruction);
      return; // Decode the full operand without accessing its address.
    }
    case 0x18: { // PREFETCHNTA/T0/T1/T2, advisory memory hints.
      const auto m=modrm();require_memory(m.rm);
      if(m.group>3)fail("unsupported PREFETCH encoding",FaultCode::UnsupportedOpcode);
      return;
    }
    case 0x0d: { // AMD PREFETCH/PREFETCHW advisory hints.
      const auto m=modrm();
      require_memory(m.rm);
      if(m.group!=1)
        fail("only PREFETCHW /1 is modeled", FaultCode::UnsupportedOpcode);
      // PREFETCHW is a non-faulting hint. Decode the effective address but
      // do NOT read or materialize any RAM, page tables, QSSD or MMIO.
      (void)operand_offset(m.rm);
      return;
    }
    case 0xa3: case 0xab: case 0xb3: case 0xbb: case 0xba: { // BT, BTS, BTR, BTC.
      auto m = modrm();
      const unsigned operation = op == 0xba ? m.group : 4U + ((op - 0xa3U) >> 3);
      if (operation < 4) fail("reserved bit-test encoding", FaultCode::InvalidInstruction);
      const auto index = op == 0xba ? immediate(1) : get_reg(m.reg, bytes);
      const unsigned bits = 8U * bytes, bit = unsigned(index & (bits - 1));
      require_lock_destination(m.rm, operation != 4);
      if (op != 0xba && !m.rm.is_register) {
        // Register indices name a signed bit position in a memory bit string.
        const auto element = (signed_value(index, bytes) - bit) / bits;
        m.rm.offset += std::uint64_t(element) * bytes;
      }
      const auto bit_mask = std::uint64_t{1} << bit;
      if (operation == 4) set_flag(CF, (get(m.rm, bytes) & bit_mask) != 0);
      else modify_operand(m.rm, bytes, [&](std::uint64_t old) {
        set_flag(CF, (old & bit_mask) != 0);
        if (operation == 5) return old | bit_mask;
        if (operation == 6) return old & ~bit_mask;
        return old ^ bit_mask;
      });
      return;
    }
    case 0xb8: { // F3 POPCNT r, r/m.
      if (repeat_ != 0xf3) fail("POPCNT requires the F3 prefix", FaultCode::InvalidInstruction);
      const auto m = modrm();
      const auto source = get(m.rm, bytes);
      unsigned count = 0;
      for (auto bits = source; bits != 0; bits &= bits - 1) ++count;
      put_reg(m.reg, bytes, count);
      eflags &= ~(CF | PF | AF | ZF | SF | OF);
      set_flag(ZF, source == 0);
      return;
    }
    case 0xbc: case 0xbd: { // BSF, BSR.
      // Without BMI1 or ABM, an F3 prefix also decodes as BSF or BSR.
      const auto m = modrm();
      auto source = get(m.rm, bytes);
      set_flag(ZF, source == 0);
      // The architecture leaves the zero-input destination undefined.
      if (source == 0) return;
      unsigned index = 0;
      if (op == 0xbc) {
        while ((source & 1) == 0) {
          source >>= 1;
          ++index;
        }
      } else {
        while (source > 1) {
          source >>= 1;
          ++index;
        }
      }
      put_reg(m.reg, bytes, index);
      return;
    }
    case 0xb0: case 0xb1: { // CMPXCHG r/m, reg.
      const auto m = modrm();
      const unsigned amount = op == 0xb0 ? 1 : bytes;
      require_lock_destination(m.rm);
      const auto accumulator = get_reg(EAX, amount);
      const auto source = get_reg(m.reg, amount);
      if (m.rm.is_register) {
        const auto old = get(m.rm, amount);
        (void)alu(7, accumulator, old, amount);
        if (flag(ZF)) put(m.rm, amount, source);
        else put_reg(EAX, amount, old);
      } else {
        modify_operand(m.rm, amount, [&](std::uint64_t old) {
          (void)alu(7, accumulator, old, amount);
          if (flag(ZF)) return source;
          put_reg(EAX, amount, old);
          return old;
        }, true); // A failed comparison still requires a write-capable operand.
      }
      return;
    }
    case 0xc0: case 0xc1: { // XADD r/m, reg.
      const auto m = modrm();
      const unsigned amount = op == 0xc0 ? 1 : bytes;
      require_lock_destination(m.rm);
      const auto source = get_reg(m.reg, amount);
      modify_operand(m.rm, amount, [&](std::uint64_t old) {
        put_reg(m.reg, amount, old);
        return alu(0, old, source, amount);
      });
      return;
    }
    case 0xc7: { // CMPXCHG8B / CMPXCHG16B, /1 memory only.
      const auto m=modrm();
      if(m.group!=1 || m.rm.is_register)
        fail("0F C7 requires /1 memory operand", FaultCode::InvalidInstruction);
      const bool large=is_long_mode() && (rex_&8);
      const unsigned amount=large?16U:8U;
      const auto address=segment_linear(m.rm.segment,operand_offset(m.rm),
                                        amount,Access::Write);
      if(large && (address&15U))
        fail("CMPXCHG16B requires 16-byte aligned address",
             FaultCode::ProtectionFault);
      const auto indices=atomic_ram(address,amount);
      const unsigned half=amount/2;
      const auto low=read_atomic_ram(indices,0,half);
      const auto high=read_atomic_ram(indices,half,half);
      const auto rax=get_reg(EAX,half);
      const auto rdx=get_reg(EDX,half);
      const bool equal=low==rax && high==rdx;
      if(equal) {
        write_atomic_ram(indices,0,half,get_reg(EBX,half));
        write_atomic_ram(indices,half,half,get_reg(ECX,half));
      }else{
        put_reg(EAX,half,low);
        put_reg(EDX,half,high);
      }
      set_flag(ZF,equal);
      return;
    }
    case 0x03: { // LSL: inspect a segment limit without loading the segment.
      if (is_real_mode() || flag(1U << 17))
        fail("LSL requires protected mode outside virtual-8086 mode", FaultCode::InvalidInstruction);
      const auto m = modrm();
      const auto selector = std::uint16_t(get(m.rm, 2));
      set_flag(ZF, false);
      if ((selector & 0xfffcU) == 0) return;

      const bool local = (selector & 4U) != 0;
      if (local && !ldtr.valid) return;
      const auto table_base = local ? ldtr.base : gdtr.base;
      const auto table_limit = local ? ldtr.limit : std::uint32_t(gdtr.limit);
      const auto offset = std::uint32_t(selector & 0xfff8U);
      if (offset + 7 > table_limit || table_base > UINT64_MAX - offset - 7) return;

      SupervisorAccess system(*this);
      const auto raw = read_linear(table_base + offset, 8);
      const unsigned access = (raw >> 40) & 0xffU;
      const unsigned type = access & 15U;
      const bool code_or_data = (access & 0x10U) != 0;
      const bool wide_system = !code_or_data && (efer & 0x400U);
      if (!code_or_data && type != 2 && type != 9 && type != 11 &&
          (wide_system || (type != 1 && type != 3))) return;

      const auto segment = decode_descriptor(selector, raw);
      if (!(code_or_data && segment.conforming) &&
          segment.dpl < std::max(cpl(), unsigned(selector & 3U))) return;
      if (wide_system) {
        if (offset + 15 > table_limit || table_base > UINT64_MAX - offset - 15) return;
        const auto high = read_linear(table_base + offset + 8, 8);
        if (high & (0x1fULL << 40)) return;
      }
      put_reg(m.reg, bytes, segment.limit);
      set_flag(ZF, true);
      return;
    }
    case 0x00: { // Group 6: SLDT, STR, LLDT, LTR, VERR, VERW
      const auto m = modrm(); // Always decode ModRM before any unsupported fault.
      if (is_real_mode())
        fail("0F 00 group-6 requires protected mode", FaultCode::InvalidInstruction);
      if (m.group >= 6)
        fail("0F 00 group-6 reserved /6 or /7", FaultCode::InvalidInstruction);
      if (m.group <= 1) {
        // SLDT/STR write a 16-bit selector to memory; for register forms,
        // the operand-size attribute controls 16/32/64-bit zero-extension.
        const auto selector = m.group == 0 ? ldtr.selector : tr.selector;
        put(m.rm, m.rm.is_register ? bytes : 2, selector);
        return;
      }

      const auto selector = std::uint16_t(get(m.rm, 2));
      if (m.group >= 4) {
        // VERR/VERW never fault merely because a selector is invalid; only
        // invalid memory addressing of the *operand* may fault.
        bool permitted = false;
        if ((selector & 0xfffcu) != 0) {
          const bool local = (selector & 4u) != 0;
          const auto table_base = local ? ldtr.base : gdtr.base;
          const auto table_limit = local ? ldtr.limit : std::uint32_t(gdtr.limit);
          const auto offset = std::uint32_t(selector & 0xfff8u);
          if ((!local || ldtr.valid) &&
              offset <= table_limit && table_limit - offset >= 7u &&
              table_base <= UINT64_MAX - offset - 7u) {
            const auto descriptor_value = read_linear(table_base + offset, 8);
            const unsigned access = unsigned(descriptor_value >> 40) & 0xffu;
            const bool segment = (access & 0x10u) != 0;
            const bool present = (access & 0x80u) != 0;
            const bool code = (access & 8u) != 0;
            const bool conforming = code && (access & 4u);
            const bool accessible = ((access >> 5) & 3u) >= std::max<unsigned>(cpl(),selector & 3u);
            const bool privilege_ok = conforming || accessible;
            const bool read_ok = !code || (access & 2u);
            const bool write_ok = !code && (access & 2u);
            permitted = segment && present && privilege_ok &&
                        (m.group == 4 ? read_ok : write_ok);
          }
        }
        set_flag(ZF, permitted);
        return;
      }

      // LLDT/LTR require CPL0. The current CPU has no ring3 execution,
      // so the guard remains explicit rather than promising task switching.
      if (segments[CS] & 3u)
        fail("LLDT/LTR privileged instruction requires CPL0", FaultCode::ProtectionFault);
      if (m.group == 2 && (selector & 0xfffcu) == 0) {
        ldtr = {};  // Architectural null LLDT invalidates the descriptor cache.
        return;
      }
      if ((selector & 0xfffcu) == 0)
        fail("LTR null task selector", FaultCode::ProtectionFault);
      if (selector & 4u)
        fail("LLDT/LTR selector must reference global descriptor table",
             FaultCode::ProtectionFault);
      if (selector & 3u)
        fail("LLDT/LTR nonzero selector RPL not modeled in ring0",
             FaultCode::UnsupportedState);

      const auto offset = std::uint32_t(selector & 0xfff8u);
      if (offset > gdtr.limit || unsigned(gdtr.limit) - offset < 7u ||
          gdtr.base > UINT64_MAX - offset - 7u)
        fail("LLDT/LTR selector exceeds GDT limit", FaultCode::ProtectionFault);
      const auto descriptor_address = gdtr.base + offset;
      const auto raw = read_linear(descriptor_address, 8);
      const auto access = unsigned(raw >> 40) & 0xffu;
      const auto type = access & 0xfu;
      if (access & 0x10u)
        fail("LLDT/LTR requires a system descriptor, not code/data",
             FaultCode::ProtectionFault);
      if (!(access & 0x80u))
        fail("LLDT/LTR descriptor is not present", FaultCode::ProtectionFault);
      if (m.group == 2 && type != 2u)
        fail("LLDT requires an LDT descriptor (type 2)",
             FaultCode::ProtectionFault);
      if (m.group == 3 && type != 1u && type != 9u)
        fail("LTR requires an available TSS descriptor (type 1 or 9)",
             FaultCode::ProtectionFault);
      if (m.group == 3 && (efer & 0x400U) && type == 1u)
        fail("IA-32e LTR requires a 64-bit TSS descriptor", FaultCode::ProtectionFault);

      std::uint64_t base = ((raw >> 16) & 0xffffffu) |
                           ((raw >> 32) & 0xff000000u);
      std::uint64_t limit = (raw & 0xffffu) | ((raw >> 32) & 0xf0000u);
      if (raw & (std::uint64_t{1} << 55)) limit = (limit << 12) | 0xfffu;
      if (m.group == 3 && limit < (type == 1u ? 0x2bu : 0x67u))
        fail("TSS limit below architectural minimum", FaultCode::ProtectionFault);
      if (efer & 0x400u) {
        // In IA-32e, TSS and LDT descriptors occupy two GDT slots.
        if (offset > gdtr.limit || unsigned(gdtr.limit) - offset < 15u ||
            gdtr.base > UINT64_MAX - offset - 15u)
          fail("IA-32e system descriptor requires 16 GDT bytes",
               FaultCode::ProtectionFault);
        const auto upper = read_linear(descriptor_address + 8, 8);
        if (upper >> 32)
          fail("reserved upper half of 64-bit system descriptor set",
               FaultCode::ProtectionFault);
        base |= (upper & 0xffffffffu) << 32;
        if (!canonical(base))
          fail("noncanonical 64-bit system descriptor base",
               FaultCode::ProtectionFault);
      }
      if (limit > UINT32_MAX)
        fail("system descriptor limit outside representable size",
             FaultCode::ProtectionFault);
      const SystemRegister next{selector, base, std::uint32_t(limit), true, type == 1u};
      if (m.group == 2) {
        ldtr = next;
      } else {
        // LTR marks an AVAILABLE TSS busy without actually switching tasks.
        // GDT writes follow normal guest paging and transactional rollback.
        write_linear(descriptor_address + 5, 1, access | 2u);
        tr = next;
      }
      return;
    }
    case 0x01: {
      const auto m = modrm();
      if (m.group == 7) { // INVLPG m, SWAPGS, RDTSCP
        if (m.rm.is_register && (m.rm.index & 7U) == EAX) { // SWAPGS
          if (!is_long_mode()) fail("SWAPGS requires 64-bit mode", FaultCode::InvalidInstruction);
          if (cpl() != 0) fail("SWAPGS requires CPL0", FaultCode::ProtectionFault);
          std::swap(gs_base, system_call_msrs_.kernel_gs_base);
          cache_[GS].base = gs_base;
          return;
        }
        if (windows_x64_profile_ && m.rm.is_register && (m.rm.index & 7U) == ECX) {
          if ((cr4 & kCr4Tsd) && cpl() != 0)
            fail("CR4.TSD restricts RDTSCP to CPL0", FaultCode::ProtectionFault);
          const auto ticks = timestamp_counter();
          put_reg(EAX, 4, ticks);
          put_reg(EDX, 4, ticks >> 32);
          put_reg(ECX, 4, platform_msrs_.tsc_aux);
          return;
        }
        require_memory(m.rm);
        if (cpl() != 0) fail("INVLPG requires CPL0", FaultCode::ProtectionFault);
        // Drop cached translations conservatively. INVLPG never reads the
        // operand's memory, and a noncanonical 64-bit operand is a no-op.
        const auto base = m.rm.segment == FS ? fs_base : m.rm.segment == GS ? gs_base : 0;
        if (!is_long_mode() || canonical(base + operand_offset(m.rm)))
          memory.invalidate_page_tables();
        return;
      }
      if (m.group == 4) { put(m.rm, m.rm.is_register ? bytes : 2, cr0); return; }
      if (m.group == 6) {
        if (cpl() != 0) fail("LMSW requires CPL0", FaultCode::ProtectionFault);
        const auto value = get(m.rm, 2) & 15;
        write_cr0((cr0 & ~15U) | value | (cr0 & 1)); return;
      }
      if (m.group > 3) fail("system group-7 instruction not implemented", FaultCode::UnsupportedOpcode);
      if (cpl() != 0 && m.group >= 2)
        fail("LGDT/LIDT require CPL0", FaultCode::ProtectionFault);
      require_memory(m.rm);
      const unsigned base_bytes = is_long_mode() ? 8 : 4;
      const auto address = segment_linear(m.rm.segment, operand_offset(m.rm), base_bytes + 2,
                                           m.group < 2 ? Access::Write : Access::Read);
      auto& table = (m.group & 1U) ? idtr : gdtr;
      if (m.group < 2) {
        write_linear(address, 2, table.limit);
        write_linear(address + 2, base_bytes,
                     table.base & (is_long_mode() ? UINT64_MAX : op32_ ? 0xffffffffULL : 0x00ffffffULL));
      }
      else {
        const auto limit = std::uint16_t(read_linear(address, 2));
        const auto base = read_linear(address + 2, base_bytes) &
            (is_long_mode() ? UINT64_MAX : op32_ ? 0xffffffffULL : 0x00ffffffULL);
        if (is_long_mode() && !canonical(base)) fail("non-canonical descriptor-table base", FaultCode::ProtectionFault);
        table = {limit, base};
        if (m.group == 3) last_idt_load_ = IdtLoad{start_ip_, address, base, cr3, limit};
      }
      return;
    }
    case 0x06:
      if (cpl() != 0) fail("CLTS requires CPL0", FaultCode::ProtectionFault);
      cr0 &= ~8U; return;  // no floating-point execution is claimed.
    case 0x09: // WBINVD
      if (cpl() != 0) fail("WBINVD requires CPL0", FaultCode::ProtectionFault);
      // Guest stores reach shared RAM at each retired instruction. This
      // serializing instruction completes on the coherent emulated bus.
      ++wbinvd_retired;
      return;
    case 0x20: case 0x22: {
      // The MOD bits do not encode a memory operand for MOV CR. REX.R
      // selects the extended control register and REX.B selects a GPR.
      const auto encoded = fetch8();
      const auto control = unsigned((encoded >> 3) & 7U) + ((rex_ & 4) ? 8U : 0U);
      const auto general = unsigned(encoded & 7U) + ((rex_ & 1) ? 8U : 0U);
      if (control != 0 && control != 2 && control != 3 && control != 4 && control != 8)
        fail("reserved control register encoding", FaultCode::InvalidInstruction);
      if (cpl() != 0) fail("MOV CR requires CPL0", FaultCode::ProtectionFault);
      if (control == 8) {
        if (op == 0x20) put_reg(general, 8, apic_task_priority() >> 4);
        else {
          const auto value = get_reg(general, 8);
          if (value & ~std::uint64_t{15}) fail("reserved CR8 bits", FaultCode::ProtectionFault);
          set_apic_task_priority(std::uint8_t(value << 4));
        }
        return;
      }
      const unsigned n = is_long_mode() ? 8 : 4;
      if (op == 0x20) put_reg(general, n, control == 0 ? cr0 : control == 2 ? cr2 : control == 3 ? cr3 : cr4);
      else {
        const auto value = get_reg(general, n);
        if (control == 0) write_cr0(value);
        else if (control == 2) cr2 = value;
        else if (control == 3) write_cr3(value);
        else write_cr4(value);
      }
      return;
    }
    case 0x21: case 0x23: {
      const auto encoded = fetch8();
      auto debug = unsigned((encoded >> 3) & 7U);
      const auto general = unsigned(encoded & 7U) + ((rex_ & 1U) ? 8U : 0U);
      if (rex_ & 4U) fail("REX.R is invalid for MOV DR", FaultCode::InvalidInstruction);
      if (debug == 4 || debug == 5) {
        if (cr4 & 8U) fail("DR4/DR5 are reserved with CR4.DE set", FaultCode::InvalidInstruction);
        debug += 2;
      }
      if (cpl() != 0) fail("MOV DR requires CPL0", FaultCode::ProtectionFault);
      if (dr7_ & 0x2000U) {
        dr7_ &= ~0x2000U;
        dr6_ |= 0x2000U;
        fail("DR7.GD detected debug-register access", FaultCode::DebugException);
      }
      const auto width = is_long_mode() ? 8U : 4U;
      if (op == 0x21) {
        put_reg(general, width, debug < 4 ? debug_address_[debug] : debug == 6 ? dr6_ : dr7_);
      } else {
        const auto value = get_reg(general, width);
        if (debug < 4) debug_address_[debug] = value;
        else {
          if (value >> 32) fail("reserved upper MOV DR6/DR7 bits", FaultCode::ProtectionFault);
          if (debug == 6) dr6_ = std::uint32_t(value & 0xe00fU) | 0xffff0ff0U;
          else dr7_ = std::uint32_t(value & 0xffff23ffU) | 0x400U;
        }
      }
      return;
    }
    case 0x30:
      if (cpl() != 0) fail("WRMSR requires CPL0", FaultCode::ProtectionFault);
      write_msr(std::uint32_t(regs[ECX]), (std::uint64_t(std::uint32_t(regs[EDX])) << 32) | std::uint32_t(regs[EAX])); return;
    case 0x05: case 0x07: system_call(op == 0x07); return;
    case 0x32: {
      if (cpl() != 0) fail("RDMSR requires CPL0", FaultCode::ProtectionFault);
      const auto value = read_msr(std::uint32_t(regs[ECX]));
      put_reg(EAX, 4, value); put_reg(EDX, 4, value >> 32); return;
    }
    case 0x31: {
      if ((cr4 & kCr4Tsd) && cpl() != 0)
        fail("CR4.TSD restricts RDTSC to CPL0", FaultCode::ProtectionFault);
      const auto ticks = timestamp_counter();
      put_reg(EAX, 4, ticks); put_reg(EDX, 4, ticks >> 32);
      return;
    }
    case 0xa2: {  // CPUID: a truthful, deliberately conservative emulated CPU.
      const auto requested_leaf = std::uint32_t(regs[EAX]);
      const auto subleaf = std::uint32_t(regs[ECX]);
      std::uint32_t eax=0,ebx=0,ecx=0,edx=0;
      const auto logical = topology_.logical_processors();
      const auto max_basic = windows_x64_profile_ ? 0x1fU : (logical > 1 ? 0x0bU : 7U);
      constexpr std::uint32_t max_extended = 0x80000008U;
      constexpr std::uint32_t line_bytes = 64, cache_ways = 8, l1_sets = 64, l2_sets = 512;
      const bool software_leaf = requested_leaf >= 0x40000000U && requested_leaf <= 0x4fffffffU;
      const bool out_of_range = requested_leaf < 0x80000000U
          ? requested_leaf > max_basic : requested_leaf > max_extended;
      // The Intel-compatible profile aliases out-of-range inputs to its highest
      // basic leaf. The software range is reserved and has no interfaces here.
      const auto leaf = windows_x64_profile_ && out_of_range && !software_leaf ? max_basic : requested_leaf;
      const auto word=[](const char* text) {
        return std::uint32_t(std::uint8_t(text[0])) |
            (std::uint32_t(std::uint8_t(text[1])) << 8) |
            (std::uint32_t(std::uint8_t(text[2])) << 16) |
            (std::uint32_t(std::uint8_t(text[3])) << 24);
      };
      if(leaf==0) {
        eax=max_basic;
        const auto* vendor=cpuid_vendor();
        ebx=word(vendor);edx=word(vendor+4);ecx=word(vendor+8);
      }else if(leaf==1){
        eax=windows_x64_profile_ ? 0x0001067aU : 0x00000663U;
        ebx=(std::uint32_t(apic_id_) << 24) | (std::uint32_t(logical) << 16);
        // TSC, MSR, PAE, CX8, CMOV, MMX, FXSR, SSE and SSE2.
        edx=(1U<<4)|(1U<<5)|(1U<<6)|(1U<<8)|(1U<<15)|(1U<<23)|(1U<<24)|(1U<<25)|(1U<<26);
        if (windows_x64_profile_) {
          ebx |= (line_bytes / 8) << 8; // CLFLUSH line size in units of eight bytes.
          // x87, DE, PSE, MCE, MTRR, PGE, MCA, PAT and CLFLUSH.
          edx |= (1U<<0)|(1U<<2)|(1U<<3)|(1U<<7)|(1U<<12)|(1U<<13)|
                 (1U<<14)|(1U<<16)|(1U<<19);
        }
        if (local_apic_present() && apic_global_enabled()) edx |= 1U << 9;
        if (logical > 1) edx |= 1U << 28; // Logical processors share the package.
        ecx=(1U<<13); // CMPXCHG16B guest primitive
        if (tsc_deadline_available()) ecx |= 1U << 24;
        if (windows_x64_profile_) {
          ecx |= (1U << 0) | (1U << 9) | (1U << 20); // SSE3, SSSE3 and SSE4.2.
          ecx |= (1U << 22) | (1U << 23); // MOVBE and POPCNT.
          ecx |= (1U << 1) | (1U << 25); // PCLMULQDQ and AES-NI.
        }

      }else if(windows_x64_profile_ && leaf==2) {
        // One descriptor response. 0xff directs the guest to deterministic cache leaf 4.
        eax = 0x0000ff01U;
      }else if(windows_x64_profile_ && leaf==4 && subleaf<3) {
        // Per-core virtual caches: 32 KiB L1 data, 32 KiB L1 instruction, 256 KiB unified L2.
        // Sibling threads share all three. The 64-byte line agrees with leaf 1 CLFLUSH.
        constexpr std::uint32_t type_and_level[] = {0x21, 0x22, 0x43};
        eax = type_and_level[subleaf] | (1U << 8) |
              ((topology_.threads_per_core - 1U) << 14) | ((topology_.cores - 1U) << 26);
        ebx = ((cache_ways - 1) << 22) | (line_bytes - 1); // One partition.
        ecx = (subleaf == 2 ? l2_sets : l1_sets) - 1;
      }else if((leaf==0x0bU && logical > 1) ||
               (windows_x64_profile_ && (leaf==0x0bU || leaf==0x1fU))) {
        // Both topology leaves describe the same single-package SMT/core hierarchy.
        // The ID is valid irrespective of whether the guest can enable x2APIC mode.
        edx=apic_id_;
        ecx=subleaf & 255U;
        if (subleaf < 2) {
          ebx = subleaf == 0 ? topology_.threads_per_core : logical;
          eax = CpuTopology::id_shift(ebx);
          ecx |= (subleaf + 1) << 8;
        }
      }else if(leaf==7 && subleaf==0){
        if (windows_x64_profile_) ebx = (1U << 8) | (1U << 19) | (1U << 29); // BMI2, ADX, SHA.
      }else if(leaf==0x80000000U){
        eax=max_extended;
      }else if(leaf==0x80000001U){
        edx=(1U<<20)|(1U<<29); // NX and modeled IA-32e long mode
        if (windows_x64_profile_) {
          edx |= (1U << 11) | (1U << 26) | (1U << 27); // SYSCALL/SYSRET, 1-GiB pages and RDTSCP.
          if (platform_msrs_.misc_enable & kMiscXdDisable) edx &= ~(1U<<20);
        }
        ecx=(1U<<0)|(1U<<8); // tested LAHF/SAHF and non-faulting PREFETCHW
      }else if(windows_x64_profile_ && leaf>=0x80000002U && leaf<=0x80000004U){
        static constexpr char brand[48]="Mundo X Virtual x86-64";
        const auto* part=brand+16*(leaf-0x80000002U);
        eax=word(part);ebx=word(part+4);ecx=word(part+8);edx=word(part+12);
      }else if(windows_x64_profile_ && leaf==0x80000006U){
        constexpr auto l2_kib = line_bytes * cache_ways * l2_sets / 1024;
        ecx = (l2_kib << 16) | (6U << 12) | line_bytes; // 6 denotes eight-way L2.
      }else if(leaf==0x80000008U){
        eax=physical_address_bits_|(48U<<8);
      }
      put_reg(EAX, 4, eax);put_reg(EBX, 4, ebx);
      put_reg(ECX, 4, ecx);put_reg(EDX, 4, edx);
      if (cpuid_trace_hook) {
        try {
          cpuid_trace_hook({apic_id_,cpl(),start_cs_,start_ip_,instructions + 1,
                            requested_leaf,subleaf,eax,ebx,ecx,edx});
        } catch (...) {
          // Observers cannot change CPUID results or fail the guest.
        }
      }
      return;
    }
    case 0xa0: push(segments[FS], stack_operand_width()); return;
    case 0xa1: load_segment(FS, std::uint16_t(pop(stack_operand_width()))); return;
    case 0xa4: case 0xa5: case 0xac: case 0xad: {
      const auto m = modrm();
      const unsigned count = (op & 1U) ? reg8(ECX) : fetch8();
      double_shift(m, bytes, count, (op & 8U) == 0); return;
    }
    case 0xa8: push(segments[GS], stack_operand_width()); return;
    case 0xa9: load_segment(GS, std::uint16_t(pop(stack_operand_width()))); return;
    case 0xaf: {
      const auto m = modrm(); multiply_signed(m.reg, get_reg(m.reg, bytes), get(m.rm, bytes), bytes); return;
    }
    case 0xb2: case 0xb4: case 0xb5: {
      const auto m = modrm(); require_memory(m.rm);
      const auto address = segment_linear(m.rm.segment, operand_offset(m.rm), bytes + 2, Access::Read);
      const auto value = read_linear(address, bytes);
      const auto segment = std::uint16_t(read_linear(address + bytes, 2));
      load_segment(op == 0xb2 ? SS : op == 0xb4 ? FS : GS, segment);
      put_reg(m.reg, bytes, value);
      return;
    }
    case 0xb6: case 0xb7: case 0xbe: case 0xbf: {
      const auto m = modrm(); const unsigned source_width = (op & 1U) ? 2 : 1;
      const auto value = get(m.rm, source_width);
      put_reg(m.reg, bytes, (op & 8U) ? std::uint64_t(signed_value(value, source_width)) : value); return;
    }
    case 0x0b: fail("UD2 invalid opcode", FaultCode::InvalidInstruction);
    default: fail("two-byte opcode is not implemented", FaultCode::UnsupportedOpcode);
  }
}

#include "x86_bmi2.inc"

inline void Cpu::execute(std::uint8_t op) {
  if (lock_prefix_ && !(op <= 0x31 && (op & 7U) <= 1)) {
    switch (op) {
      case 0x0f: case 0x80: case 0x81: case 0x83: case 0x86: case 0x87:
      case 0xf6: case 0xf7: case 0xfe: case 0xff:
        break;
      default: fail("LOCK prefix is invalid for this opcode", FaultCode::InvalidInstruction);
    }
  }
  const unsigned bytes = width();
  const unsigned stack_bytes = stack_operand_width();
  const unsigned encoded_register = (op & 7U) + ((rex_ & 1) ? 8 : 0);
  if (is_long_mode()) {
    switch (op) {
      case 0x06: case 0x07: case 0x0e: case 0x16: case 0x17: case 0x1e: case 0x1f:
      case 0x60: case 0x61: case 0x9a: case 0xce: case 0xea:
        fail("instruction encoding is invalid in 64-bit mode", FaultCode::InvalidInstruction);
      default: break;
    }
  }
  if (op <= 0x3d && (op & 7U) <= 5) {
    const unsigned operation = op >> 3, form = op & 7U;
    const unsigned w = (op & 1U) ? bytes : 1;
    if (form >= 4) {
      const auto result = alu(operation, get_reg(EAX, w), arithmetic_immediate(w), w);
      if (operation != 7) put_reg(EAX, w, result);
    } else {
      const auto m = modrm();
      require_lock_destination(m.rm);
      if (form & 2U) {
        const auto result = alu(operation, get_reg(m.reg, w), get(m.rm, w), w);
        if (operation != 7) put_reg(m.reg, w, result);
      } else if (operation == 7) {
        (void)alu(operation, get(m.rm, w), get_reg(m.reg, w), w);
      } else {
        modify_operand(m.rm, w, [&](std::uint64_t old) {
          return alu(operation, old, get_reg(m.reg, w), w);
        });
      }
    }
    return;
  }
  if (op >= 0x40 && op <= 0x4f) {
    const bool old_cf = flag(CF);
    put_reg(op & 7, bytes, alu((op & 8) ? 5 : 0, get_reg(op & 7, bytes), 1, bytes));
    set_flag(CF, old_cf); return;
  }
  if (op >= 0x50 && op <= 0x57) { push(get_reg(encoded_register, stack_bytes), stack_bytes); return; }
  if (op >= 0x58 && op <= 0x5f) { const auto value = pop(stack_bytes); put_reg(encoded_register, stack_bytes, value); return; }
  if (op >= 0x70 && op <= 0x7f) {
    const auto disp = signed_value(immediate(1), 1);
    if (condition(op & 15)) relative(disp, bytes);
    return;
  }
  if (op >= 0x90 && op <= 0x97) {
    if (encoded_register == 0) return; // NOP/PAUSE preserves the entire RAX.
    const auto value = get_reg(EAX, bytes);
    put_reg(EAX, bytes, get_reg(encoded_register, bytes)); put_reg(encoded_register, bytes, value); return;
  }
  if (op >= 0xb0 && op <= 0xb7) { put_reg(encoded_register, 1, immediate(1)); return; }
  if (op >= 0xb8 && op <= 0xbf) { put_reg(encoded_register, bytes, immediate(bytes)); return; }
  if ((op >= 0xa4 && op <= 0xa7) || (op >= 0xaa && op <= 0xaf) || (op >= 0x6c && op <= 0x6f)) {
    string_operation(op); return;
  }
  switch (op) {
    case 0x06: push(segments[ES], bytes); return;
    case 0x07: load_segment(ES, std::uint16_t(pop(bytes))); return;
    case 0x0e: push(segments[CS], bytes); return;
    case 0x0f: extended(); return;
    case 0x16: push(segments[SS], bytes); return;
    case 0x17:
      load_segment(SS, std::uint16_t(pop(bytes)));
      interrupt_shadow_=true;
      stack_segment_shadow_ = true;
      return;
    case 0x1e: push(segments[DS], bytes); return;
    case 0x1f: load_segment(DS, std::uint16_t(pop(bytes))); return;
    case 0x60: {
      const auto old_sp = get_reg(ESP, bytes);
      for (unsigned r = 0; r < 8; ++r) push(r == ESP ? old_sp : get_reg(r, bytes), bytes);
      return;
    }
    case 0x61:
      for (int r = 7; r >= 0; --r) { const auto value = pop(bytes); if (r != ESP) put_reg(unsigned(r), bytes, value); }
      return;
    case 0x63: {
      if (!is_long_mode() || bytes != 8)
        fail("only REX.W MOVSXD form is implemented (ARPL is not implemented)", FaultCode::UnsupportedOpcode);
      const auto m = modrm(); put_reg(m.reg, 8, std::uint64_t(signed_value(get(m.rm, 4), 4))); return;
    }
    case 0x68: push(arithmetic_immediate(stack_bytes), stack_bytes); return;
    case 0x6a: push(std::uint64_t(signed_value(immediate(1), 1)), stack_bytes); return;
    case 0x69: case 0x6b: {
      const auto m = modrm();
      const auto value = op == 0x6b ? std::uint64_t(signed_value(immediate(1), 1)) : arithmetic_immediate(bytes);
      multiply_signed(m.reg, get(m.rm, bytes), value, bytes); return;
    }
    case 0x80: case 0x81: case 0x83: {
      const auto m = modrm(); const unsigned w = op == 0x80 ? 1 : bytes;
      const auto value = op == 0x83 ? std::uint64_t(signed_value(immediate(1), 1)) : arithmetic_immediate(w);
      require_lock_destination(m.rm, m.group != 7);
      if (m.group == 7) (void)alu(m.group, get(m.rm, w), value, w);
      else modify_operand(m.rm, w, [&](std::uint64_t old) { return alu(m.group, old, value, w); });
      return;
    }
    case 0x84: case 0x85: {
      const auto m = modrm(); const unsigned w = op == 0x84 ? 1 : bytes;
      (void)alu(4, get(m.rm, w), get_reg(m.reg, w), w); return;
    }
    case 0x86: case 0x87: {
      const auto m = modrm(); const unsigned w = op == 0x86 ? 1 : bytes;
      require_lock_destination(m.rm);
      const auto source = get_reg(m.reg, w);
      std::uint64_t old = 0;
      modify_operand(m.rm, w, [&](std::uint64_t value) { old = value; return source; }, true);
      put_reg(m.reg, w, old);
      return;
    }
    case 0x88: case 0x89: case 0x8a: case 0x8b: {
      const auto m = modrm(); const unsigned w = (op & 1U) ? bytes : 1;
      if (op & 2U) put_reg(m.reg, w, get(m.rm, w)); else put(m.rm, w, get_reg(m.reg, w));
      return;
    }
    case 0x8c: case 0x8e: {
      const auto m = modrm();
      if (m.group > GS || (op == 0x8e && m.group == CS))
        fail("invalid segment register encoding", FaultCode::InvalidInstruction);
      if (op == 0x8c) put(m.rm, m.rm.is_register ? bytes : 2, segments[m.group]);
      else {
        load_segment(m.group, std::uint16_t(get(m.rm, 2)));
        if(m.group==SS) {
          interrupt_shadow_ = true;
          stack_segment_shadow_ = true;
        }
      }
      return;
    }
    case 0x8d: { const auto m = modrm(); require_memory(m.rm); put_reg(m.reg, bytes, operand_offset(m.rm)); return; }
    case 0x8f: {
      auto m = modrm();
      if (m.group != 0) fail("reserved POP encoding", FaultCode::InvalidInstruction);
      const auto old_esp = regs[ESP]; const auto value = pop(stack_bytes);
      if (!m.rm.is_register && m.rm.uses_esp) m.rm.offset += regs[ESP] - old_esp;
      put(m.rm, stack_bytes, value); return;
    }
    case 0x90: return;  // NOP / F3 90 PAUSE (no timing guarantee).
    case 0x98:
      put_reg(EAX, bytes, std::uint64_t(signed_value(get_reg(EAX, bytes / 2), bytes / 2))); return;
    case 0x99: put_reg(EDX, bytes, (get_reg(EAX, bytes) & sign_bit(bytes)) ? mask(bytes) : 0); return;
    case 0x9b: { // FWAIT: x87 deferred unmasked exceptions.
      if((cr0&0x8U)&&(cr0&0x2U))
        fail("FWAIT with TS and MP",FaultCode::DeviceNotAvailable);
      require_no_pending_x87();
      return;
    }
    case 0x9a: {
      const auto target = immediate(bytes); const auto cs = std::uint16_t(immediate(2));
      push(segments[CS], bytes); push(cursor_ & mask(bytes), bytes); far_transfer(cs, target, bytes); return;
    }
    case 0x9c: push(eflags & ~0x30000U, stack_bytes); return;
    case 0x9d: { const auto value = pop(stack_bytes); restore_flags(std::uint32_t(value), stack_bytes); return; }
    case 0x9e:
      eflags = (eflags & ~0xd5U) | (reg8(4) & 0xd5U) | 2; return;
    case 0x9f: set_reg8(4, std::uint8_t((eflags & 0xd5U) | 2)); return;
    case 0xa0: case 0xa1: case 0xa2: case 0xa3: {
      const auto address = immediate(address_width()); const unsigned w = (op & 1U) ? bytes : 1;
      if (op & 2U) write_segment(data_segment(), address, w, get_reg(EAX, w));
      else put_reg(EAX, w, read_segment(data_segment(), address, w));
      return;
    }
    case 0xa8: case 0xa9: {
      const unsigned w = (op & 1U) ? bytes : 1; (void)alu(4, get_reg(EAX, w), arithmetic_immediate(w), w); return;
    }
    case 0xc0: case 0xc1: case 0xd0: case 0xd1: case 0xd2: case 0xd3: {
      const auto m = modrm(); const unsigned w = (op & 1U) ? bytes : 1;
      const unsigned count = op < 0xd0 ? immediate(1) : op < 0xd2 ? 1 : reg8(ECX);
      shift(m, w, count);
      if (w == 8 && m.group < 2 && m.rm.is_register && (op == 0xc1 || op == 0xd1) && (count & 63U))
        last_immediate_rotate_ip_ = start_ip_;
      if (w == 8 && m.group < 2 && m.rm.is_register && op == 0xd3)
        last_variable_rotate_ip_ = start_ip_;
      return;
    }
    case 0xc2: case 0xc3: {
      const auto adjustment = op == 0xc2 ? immediate(2) : 0;
      const unsigned n = is_long_mode() ? 8 : bytes;
      if (is_long_mode() && operand_override_)
        fail("operand-size override on a 64-bit near return is not implemented", FaultCode::UnsupportedState);
      const auto target = pop(n); jump(target, n);
      put_reg(ESP, stack_address_width(), get_reg(ESP, stack_address_width()) + adjustment); return;
    }
    case 0xc4: case 0xc5: {
      const auto second = fetch8();
      // Outside 64-bit mode VEX is distinguished from LES/LDS by the
      // apparent ModRM register form, which those legacy opcodes forbid.
      if (is_long_mode() || (second & 0xc0U) == 0xc0U) {
        execute_bmi2(op, second);
        return;
      }
      const auto m = modrm(second); require_memory(m.rm);
      const auto address = segment_linear(m.rm.segment, operand_offset(m.rm), bytes + 2, Access::Read);
      const auto value = read_linear(address, bytes); const auto segment = std::uint16_t(read_linear(address + bytes, 2));
      load_segment(op == 0xc4 ? ES : DS, segment); put_reg(m.reg, bytes, value); return;
    }
    case 0xc6: case 0xc7: {
      const auto m = modrm();
      if (m.group != 0) fail("reserved MOV immediate encoding", FaultCode::InvalidInstruction);
      const unsigned w = (op & 1U) ? bytes : 1; put(m.rm, w, arithmetic_immediate(w)); return;
    }
    case 0xc8: {
      const auto allocation = std::uint16_t(immediate(2));
      const auto nesting = unsigned(immediate(1)) & 31U;
      enter_frame(allocation, nesting, stack_bytes); return;
    }
    case 0xc9:
      put_reg(ESP, stack_address_width(), get_reg(EBP, stack_address_width()));
      put_reg(EBP, stack_bytes, pop(stack_bytes)); return;
    case 0xca: case 0xcb: {
      const auto adjustment = op == 0xca ? std::uint16_t(immediate(2)) : std::uint16_t{0};
      far_return(bytes, adjustment); return;
    }
    case 0xcc: interrupt(3); return;
    case 0xcd: { const auto vector = fetch8(); interrupt(vector); return; }
    case 0xce: if (flag(OF)) interrupt(4); return;
    case 0xcf: {
      // IRET unblocks NMI even if returning to the saved context faults.
      nmi_blocked_ = false;
      if (is_real_mode()) {
        const auto target = pop(bytes); const auto cs = std::uint16_t(pop(bytes)); const auto flags = pop(bytes);
        if (flags & 0x20000U) fail("IRET virtual-8086 transition is not implemented", FaultCode::UnsupportedState);
        far_transfer(cs, target, bytes); restore_flags(std::uint32_t(flags), bytes); return;
      }
      const bool long_return = is_long_mode();
      const auto n = bytes;
      if (eflags & 0x4000U) {
        if (efer & 0x400U) fail("IRET with NT set in IA-32e mode", FaultCode::ProtectionFault);
        fail("nested-task IRET is not implemented", FaultCode::UnsupportedState);
      }
      const auto original_cpl = cpl();
      const auto target = pop(n);
      const auto selector = std::uint16_t(pop(n));
      const auto flags = pop(n);
      if ((flags & 0x20000U) && !(efer & 0x400U) && original_cpl == 0)
        fail("IRET virtual-8086 transition is not implemented", FaultCode::UnsupportedState);
      const auto target_cpl = unsigned(selector & 3U);
      const auto selector_error = selector & 0xfffcU;
      if (target_cpl < original_cpl || (target_cpl != 0 && target_cpl != 3))
        fail("IRET cannot elevate privilege or return to an unmodeled ring",
             FaultCode::ProtectionFault, selector_error);
      const auto code_desc = descriptor_for_transfer(selector);
      const auto& code = code_desc.segment;
      if (!code.code || (code.conforming ? code.dpl > target_cpl : code.dpl != target_cpl))
        fail("IRET code selector DPL/RPL/type mismatch", FaultCode::ProtectionFault, selector_error);
      check_transfer_descriptor_present(code_desc);
      const bool outer = target_cpl > original_cpl;
      std::uint64_t saved_rsp = 0;
      std::uint16_t saved_ss = 0;
      SegmentCache saved_stack{};
      if (long_return || outer) {
        saved_rsp = pop(n);
        saved_ss = std::uint16_t(pop(n));
        if (saved_ss == 0 && long_return && target_cpl == 0 && code.long_code) {
          saved_stack = null_stack_cache(saved_ss);
        } else {
          if ((saved_ss & 3U) != target_cpl)
            fail("IRET SS selector RPL differs from return CPL", FaultCode::ProtectionFault, saved_ss & 0xfffcU);
          const auto stack_desc = descriptor_for_transfer(saved_ss, true);
          saved_stack = stack_desc.segment;
          if (saved_stack.code || !saved_stack.writable || saved_stack.dpl != target_cpl)
            fail("IRET stack selector DPL/type mismatch", FaultCode::ProtectionFault, saved_ss & 0xfffcU);
          check_transfer_descriptor_present(stack_desc);
          commit_transfer_descriptor(stack_desc);
        }
      }
      // The IRET instruction is still executing at its originating CPL.
      // Restore privileged IF/IOPL before switching the CS CPL to ring3.
      restore_flags(std::uint32_t(flags), n);
      if (n >= 4) {
        const auto extra_flags = original_cpl == 0 ? 0x190000U : 0x10000U;
        eflags = (eflags & ~extra_flags) | (std::uint32_t(flags) & extra_flags);
      }
      commit_transfer_descriptor(code_desc);
      segments[CS] = selector;
      cache_[CS] = code;
      if (long_return || outer) {
        segments[SS] = saved_ss;
        cache_[SS] = saved_stack;
        put_reg(ESP, n == 8 ? 8U : 4U, saved_rsp);
      }
      if (outer) invalidate_outer_data_segments(target_cpl);
      jump(target, n);
      return;
    }
    case 0xd8: case 0xd9: case 0xda: case 0xdb:
    case 0xdc: case 0xdd: case 0xde: case 0xdf:
      execute_x87(op);
      return;
    case 0xd7: {
      const auto address = (index(EBX) + reg8(EAX)) & mask(address_width());
      set_reg8(EAX, std::uint8_t(read_segment(data_segment(), address, 1))); return;
    }
    case 0xe0: case 0xe1: case 0xe2: case 0xe3: {
      const auto disp = signed_value(immediate(1), 1);
      bool take;
      if (op == 0xe3) take = index(ECX) == 0;
      else {
        put_index(ECX, index(ECX) - 1);
        take = index(ECX) != 0 && (op == 0xe2 || (op == 0xe1 ? flag(ZF) : !flag(ZF)));
      }
      if (take) relative(disp, bytes);
      return;
    }
    case 0xe4: case 0xe5: case 0xec: case 0xed: {
      const auto port = std::uint16_t(op < 0xec ? immediate(1) : reg16(EDX));
      const unsigned w = (op & 1U) ? (op32_ ? 4 : 2) : 1; put_reg(EAX, w, port_in(port, w)); return;
    }
    case 0xe6: case 0xe7: case 0xee: case 0xef: {
      const auto port = std::uint16_t(op < 0xee ? immediate(1) : reg16(EDX));
      const unsigned w = (op & 1U) ? (op32_ ? 4 : 2) : 1; port_out(port, w, get_reg(EAX, w)); return;
    }
    case 0xe8: {
      if (is_long_mode() && operand_override_)
        fail("operand-size override on a 64-bit near call is not implemented", FaultCode::UnsupportedState);
      const unsigned n = is_long_mode() ? 4 : bytes, target_bytes = is_long_mode() ? 8 : bytes;
      const auto disp = signed_value(immediate(n), n);
      near_call(cursor_ + std::uint64_t(disp), target_bytes);
      return;
    }
    case 0xe9: { const unsigned n = is_long_mode() ? 4 : bytes; const auto disp = signed_value(immediate(n), n); relative(disp, bytes); return; }
    case 0xea: {
      const auto target = immediate(bytes); const auto cs = std::uint16_t(immediate(2));
      far_transfer(cs, target, bytes); return;
    }
    case 0xeb: { const auto disp = signed_value(immediate(1), 1); relative(disp, bytes); return; }
    case 0xf4:
      if (cpl() != 0) fail("HLT requires CPL0", FaultCode::ProtectionFault);
      halted = true; return;
    case 0xf5: set_flag(CF, !flag(CF)); return;
    case 0xf6: case 0xf7: { const auto m = modrm(); group3(m, (op & 1U) ? bytes : 1); return; }
    case 0xf8: set_flag(CF, false); return;
    case 0xf9: set_flag(CF, true); return;
    case 0xfa:
      if (cpl() > ((eflags >> 12) & 3U)) fail("CLI requires IOPL", FaultCode::ProtectionFault);
      set_flag(IF, false); return;
    case 0xfb:
      if (cpl() > ((eflags >> 12) & 3U)) fail("STI requires IOPL", FaultCode::ProtectionFault);
      interrupt_shadow_=!flag(IF);
      set_flag(IF, true); return;
    case 0xfc: set_flag(DF, false); return;
    case 0xfd: set_flag(DF, true); return;
    case 0xfe: case 0xff: {
      const auto m = modrm(); const unsigned w = op == 0xfe ? 1 : bytes;
      require_lock_destination(m.rm, m.group < 2);
      if (m.group < 2) {
        const bool old_cf = flag(CF);
        modify_operand(m.rm, w, [&](std::uint64_t old) { return alu(m.group == 0 ? 0 : 5, old, 1, w); });
        set_flag(CF, old_cf);
        return;
      }
      if (op == 0xfe || m.group == 7) fail("reserved group-4/group-5 encoding", FaultCode::InvalidInstruction);
      if (m.group == 6) { const auto value = get(m.rm, stack_bytes); push(value, stack_bytes); return; }
      if (m.group == 2 || m.group == 4) {
        if (is_long_mode() && operand_override_)
          fail("operand-size override on a 64-bit indirect branch is not implemented", FaultCode::UnsupportedState);
        const unsigned n = is_long_mode() ? 8 : bytes;
        const auto target = get(m.rm, n);
        if (m.group == 2) near_call(target, n);
        else jump(target, n);
        return;
      }
      indirect_far_branch(m.rm, bytes, m.group == 3);
      return;
    }
    default: fail("opcode is not implemented", FaultCode::UnsupportedOpcode);
  }
}

}  // namespace cosmic_pc
