#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

#if defined(__aarch64__) && defined(__linux__) && \
    defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define MUNDO_X_ETHER_ARM64_BLOCKS 1
#include <sys/mman.h>
#include <unistd.h>
#include <cstring>
#include <exception>
#include <memory>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>
#endif

namespace cosmic_pc::ether_arm64 {

// The execution budget counts retired guest steps, one active cycle per step
// in Cpu::clock_cycles(). It is independent of the x86 timestamp counter.
inline constexpr std::uint64_t kExecutionTargetHz = 4'500'000'000'000ULL;

// 32,768 translated blocks. Sets, admission probes and native mappings stay
// allocated on demand; increasing this ceiling does not preallocate every entry.
inline constexpr unsigned kTranslationCacheSets = 8192;
inline constexpr unsigned kTranslationCacheWays = 4;

inline constexpr std::size_t translation_cache_set_index(
    std::uint64_t rip, std::uint64_t logical_bytes) noexcept {
  // Fold in the rest of a canonical guest address before mixing instruction
  // offsets. Otherwise two code regions 32 MiB apart occupy the same sets.
  const auto offset = rip & (logical_bytes - 1);
  const auto folded = offset ^ (offset >> 25) ^ (offset >> 38);
  return (folded ^ (folded >> 5) ^ (folded >> 12)) & (kTranslationCacheSets - 1);
}

inline constexpr unsigned kStackAccess = 16; // Packed alongside the RAM callback's width.
inline constexpr unsigned kMemoryAluAccess = 32;
inline constexpr unsigned kSubtractAccess = 64;

// Decode only the register and ordinary-memory forms the ARM64 backend
// implements. The interpreter owns all other prefixes, operands and opcodes.
struct Operand {
  static constexpr unsigned kNoIndex = 16, kRipBase = 17;
  unsigned reg = 0;
  std::uint32_t displacement = 0;
  std::uint64_t immediate_value = 0;
  unsigned index = kNoIndex, scale_shift = 0;
  bool memory = false, immediate = false, stack = false, high_byte = false;

  std::uint8_t segment_prefix = 0;

  static Operand literal(std::uint64_t value) noexcept {
    Operand operand;
    operand.immediate = true;
    operand.immediate_value = value;
    return operand;
  }
};

struct Instruction {
  enum Kind {
    Unsupported, Move, MoveByte, MoveZeroExtend, MoveSignExtend, Lea, Nop, Compare, Test, Increment, Decrement,
    Add, Subtract, And, Or, Xor, ShiftLeft, ShiftRight, ShiftArithmetic,
    RotateLeft, RotateRight, SignedMultiply, ConditionalMove, Conditional, Jump
  };
  Kind kind = Move;
  Operand lhs, rhs;
  std::uint64_t multiplier = 0;
  unsigned width = 0, begin = 0, end = 0, opcode = 0, condition = 0;

  static bool logical(Kind kind) noexcept {
    return kind == Test || kind == And || kind == Or || kind == Xor;
  }
  static bool shift(Kind kind) noexcept {
    return kind == ShiftLeft || kind == ShiftRight || kind == ShiftArithmetic;
  }
  static bool rotate(Kind kind) noexcept {
    return kind == RotateLeft || kind == RotateRight;
  }
  static bool sets_auxiliary(Kind kind) noexcept {
    return kind == Add || kind == Subtract || kind == Compare ||
        kind == Increment || kind == Decrement;
  }
  bool writes_ram() const noexcept {
    return lhs.memory && (kind == Move || kind == MoveByte || kind == Add || kind == Subtract);
  }
  bool writes_esp_dword() const noexcept {
    return opcode == 0x89 && width == 4 && lhs.memory && lhs.stack &&
        lhs.reg == 4 && lhs.index == Operand::kNoIndex;
  }
  bool writes_register() const noexcept {
    return !lhs.memory && kind != Nop && kind != Compare && kind != Test &&
        kind != Conditional && kind != Jump;
  }
};

struct Block {
  static constexpr unsigned kMaxBytes = 64, kMaxInstructions = 16;
  static constexpr unsigned kMaxWrites = 4;
  static constexpr unsigned kNoFlagSource = kMaxInstructions;
  std::array<Instruction, kMaxInstructions> instructions{};
  unsigned count = 0, size = 0, flag_width = 0, flag_index = 0, writes = 0, ram_adds = 0;
  unsigned auxiliary_index = kNoFlagSource, rotate_carry_index = kNoFlagSource;
  unsigned decrement_carry_index = kNoFlagSource;
  unsigned rotate_overflow_index = kNoFlagSource, rotates = 0;
  unsigned variable_rotates = 0;
  unsigned last_wide_rotate_offset = kMaxBytes, last_variable_rotate_offset = kMaxBytes;
  Instruction::Kind flag_op = Instruction::Move;
  std::uint64_t target = 0;
  bool long_mode = true, repeats = false, register_only = true, reads_segment = false;
  bool rejected = false;

  enum class BranchFusion { None, TestZero, CompareImmediate };

  BranchFusion branch_fusion() const noexcept {
    if (count < 2 || flag_index != count - 2 ||
        rotate_carry_index != kNoFlagSource) return BranchFusion::None;
    const auto& producer = instructions[count - 2];
    const auto& branch = instructions[count - 1];
    if (branch.kind != Instruction::Conditional || producer.end != branch.begin ||
        producer.lhs.memory || producer.lhs.immediate || producer.lhs.high_byte ||
        producer.rhs.memory || producer.rhs.high_byte) return BranchFusion::None;
    if (producer.kind == Instruction::Test && !producer.rhs.immediate &&
        producer.lhs.reg == producer.rhs.reg && (branch.opcode & 14U) == 4U)
      return BranchFusion::TestZero;
    if (producer.kind == Instruction::Compare && producer.rhs.immediate && branch.condition < 16)
      return BranchFusion::CompareImmediate;
    return BranchFusion::None;
  }

  bool chainable() const noexcept {
    if (!can_translate() || !register_only || repeats) return false;
    const auto kind = instructions[count - 1].kind;
    if (kind == Instruction::Conditional || kind == Instruction::Jump) return true;
    // A limit on the translator can cut straight-line code without a guest
    // control transfer. Keep explicit exits on their existing paths.
    return (count == kMaxInstructions || size == kMaxBytes) &&
        kind != Instruction::ConditionalMove && kind != Instruction::SignedMultiply;
  }

  // A single interpreted instruction costs less than replacing a warm block
  // and setting up an executable mapping for the same amount of guest work.
  bool can_translate() const noexcept { return !rejected && count > 1; }

  bool stages_ram() const noexcept {
    return writes && (writes > 1 || !instructions[count - 1].writes_ram());
  }

  bool uses_add_rotate_zero_condition() const noexcept {
    if (flag_op != Instruction::Add || !long_mode || writes || register_only || !count ||
        flag_width != 8 || rotate_carry_index == kNoFlagSource) return false;
    const auto& last = instructions[count - 1];
    // ROL/ROR leave ZF unchanged, so equality tests still observe the ADD.
    return last.kind == Instruction::Conditional && (last.opcode & 0x0eU) == 4;
  }

  bool uses_arm_condition() const noexcept {
    if (!count || !flag_width) return false;
    if (rotate_carry_index != kNoFlagSource) return uses_add_rotate_zero_condition();
    const auto& last = instructions[count - 1];
    if (last.kind != Instruction::Conditional || last.condition >= 16) return false;
    const auto condition = last.opcode & 15;
    if (Instruction::logical(flag_op)) return condition == 4 || condition == 5;
    return flag_op == Instruction::Compare || (flag_width >= 4 &&
        (flag_op == Instruction::Subtract || (flag_op == Instruction::Decrement && condition == 5)));
  }
};

inline bool fixed_loop_addresses(const Block& block) noexcept {
  unsigned fixed = 0xffffU;
  for (unsigned i = 0; i < block.count; ++i) {
    const auto& op = block.instructions[i];
    if (op.writes_register()) fixed &= ~(1U << op.lhs.reg);
  }
  const auto fixed_register = [&](unsigned reg) {
    return reg >= Operand::kNoIndex || (fixed & (1U << reg)) != 0;
  };
  const auto fixed_address = [&](const Operand& operand) {
    return !operand.memory || (fixed_register(operand.reg) && fixed_register(operand.index));
  };
  for (unsigned i = 0; i < block.count; ++i) {
    const auto& op = block.instructions[i];
    if (!fixed_address(op.lhs) || (op.kind != Instruction::Lea && !fixed_address(op.rhs)))
      return false;
    if (op.writes_register()) {
      const auto bit = 1U << op.lhs.reg;
      // A full-width move from an invariant input overwrites any
      // loop-carried value. A partial move still depends on the old register.
      if (op.kind == Instruction::Move && op.width >= 4 && !op.rhs.memory &&
          (op.rhs.immediate || fixed_register(op.rhs.reg)))
        fixed |= bit;
      else
        fixed &= ~bit;
    }
  }
  return true;
}

// x86 carry on subtraction is ARM's inverse carry. Parity conditions use
// the original interpreter, which also owns the final x86 flag calculation.
inline constexpr std::array<unsigned, 16> kArmCondition{
    6, 7, 3, 2, 0, 1, 9, 8, 4, 5, 16, 16, 11, 10, 13, 12};
inline constexpr std::array<Instruction::Kind, 8> kGroupOne{
    Instruction::Add, Instruction::Or, Instruction::Unsupported, Instruction::Unsupported,
    Instruction::And, Instruction::Subtract, Instruction::Xor, Instruction::Compare};

inline Block decode(const std::uint8_t* bytes, unsigned size, std::uint64_t rip, bool long_mode = true,
                    bool allow_segment_loads = false) {
  Block block;
  block.long_mode = long_mode;
  unsigned carry_boundary = 0;
  const auto sign_extend = [](std::uint32_t value, unsigned width) {
    return width == 1 && (value & 0x80) ? value | 0xffffff00U : value;
  };
  const auto signed_offset = [](std::uint32_t value) -> std::uint64_t {
    return (value >> 31) ? (0xffffffff00000000ULL | value) : value;
  };
  const auto canonical = [](std::uint64_t address) {
    return address >> 47 == 0 || address >> 47 == 0x1ffff;
  };
  bool fixed_stack_base = true;
  while (block.count < Block::kMaxInstructions && block.size < size) {
    unsigned pos = block.size;
    const unsigned begin = pos;
    unsigned opcode = bytes[pos++], rex = 0;
    // PAUSE, atomic instructions and fence/FX-state encodings are scalar
    // boundaries. Native work before the boundary is retired first.
    if (opcode == 0xf3 || opcode == 0xf0) break;
    unsigned segment = 0;
    if (allow_segment_loads && long_mode && (opcode == 0x64 || opcode == 0x65)) {
      if (pos == size) break;
      segment = opcode;
      opcode = bytes[pos++];
    }
    const bool word = opcode == 0x66;
    if (word) {
      if (pos == size) break;
      opcode = bytes[pos++];
    }
    if (long_mode && opcode >= 0x40 && opcode <= 0x4f) {
      if (pos == size) break;
      rex = opcode;
      opcode = bytes[pos++];
    }
    if (segment && opcode != 0x8b && opcode != 0x8a) break;
    if (opcode == 0xf0 || (opcode == 0x0f && pos < size && bytes[pos] == 0xae)) break;
    if (opcode == 0x0f && pos < size &&
        ((bytes[pos] & 0xfeU) == 0xb6U || (bytes[pos] & 0xfeU) == 0xbeU ||
         (bytes[pos] & 0xf0U) == 0x40U || bytes[pos] == 0xaf))
      opcode = 0x0f00U | bytes[pos++];
    const auto form = opcode & 7;
    const auto direct_alu = opcode <= 0x3d && form <= 5
        ? kGroupOne[opcode >> 3] : Instruction::Unsupported;
    const bool binary_alu = direct_alu != Instruction::Unsupported && form < 4;
    const bool zero_extend = opcode == 0x0fb6 || opcode == 0x0fb7;
    const bool sign_extend_move = opcode == 0x0fbe || opcode == 0x0fbf ||
        (long_mode && opcode == 0x63 && (rex & 8));
    const bool move_byte = opcode == 0x88 || opcode == 0x8a;
    const bool conditional_move = (opcode & 0xfff0U) == 0x0f40U;
    const bool group_immediate = opcode == 0x80 || opcode == 0x81 || opcode == 0x83;
    const bool move_immediate = opcode == 0xc6 || opcode == 0xc7;
    const bool test_immediate = opcode == 0xf6 || opcode == 0xf7;
    const bool multiply_immediate = opcode == 0x69 || opcode == 0x6b;
    const bool multiply = opcode == 0x0faf || multiply_immediate;
    const bool shift = opcode == 0xc1 || opcode == 0xd0 || opcode == 0xd1 || opcode == 0xd3;
    const bool carry_preserved = block.rotate_carry_index == Block::kNoFlagSource &&
        (!block.flag_width || block.flag_op == Instruction::Increment || block.flag_op == Instruction::Decrement);
    const auto immediate = [&](unsigned width, bool sign) {
      std::uint64_t value = 0;
      for (unsigned i = 0; i < width; ++i) value |= std::uint64_t(bytes[pos++]) << (8 * i);
      if (sign && width < 8 && (value >> (8 * width - 1))) value |= UINT64_MAX << (8 * width);
      return Operand::literal(value);
    };
    Instruction op;
    op.begin = begin;
    op.opcode = opcode;
    op.width = (rex & 8) ? 8 : word ? 2 : 4;
    if (!long_mode && opcode >= 0x40 && opcode <= 0x4f) {
      op.lhs.reg = opcode & 7;
      op.kind = opcode < 0x48 ? Instruction::Increment : Instruction::Decrement;
    } else if (opcode >= 0xb0 && opcode <= 0xbf) {
      op.lhs.reg = (opcode & 7U) + ((rex & 1) ? 8 : 0);
      if (opcode < 0xb8) {
        if (!rex && op.lhs.reg >= 4) break;
        op.width = 1;
        op.kind = Instruction::MoveByte;
      }
      if (op.width > size - pos) break;
      op.rhs = immediate(op.width, false);
    } else if ((direct_alu != Instruction::Unsupported && form >= 4) || opcode == 0xa8 || opcode == 0xa9) {
      if (!(opcode & 1)) op.width = 1;
      const unsigned literal_width = op.width == 8 ? 4 : op.width;
      if (literal_width > size - pos) break;
      op.kind = direct_alu != Instruction::Unsupported ? direct_alu : Instruction::Test;
      op.rhs = immediate(literal_width, op.width == 8);
    } else if (opcode == 0x90 && !(rex & 1)) {
      op.kind = Instruction::Nop;
    } else if (opcode == 0x8b || opcode == 0x89 || opcode == 0x8d || opcode == 0x84 ||
        opcode == 0x85 || opcode == 0xff || zero_extend || sign_extend_move || move_byte || binary_alu ||
        group_immediate || move_immediate || test_immediate || shift || multiply || conditional_move) {
      if (pos == size) break;
      const auto modrm = bytes[pos++];
      const auto mod = modrm >> 6;
      const auto rm = modrm & 7U, group = (modrm >> 3) & 7U;
      const Operand reg{group + ((rex & 4) ? 8U : 0U)};
      Operand other{rm + ((rex & 1) ? 8U : 0U)};
      other.memory = mod != 3;
      if (segment && !other.memory) break;
      other.segment_prefix = static_cast<std::uint8_t>(segment);
      if (other.memory) {
        unsigned base = rm;
        if (rm == 4) {
          if (pos == size) break;
          const auto sib = bytes[pos++];
          base = sib & 7U;
          const auto index = (sib >> 3) & 7U;
          if (index != 4 || (rex & 2)) {
            other.index = index + ((rex & 2) ? 8U : 0U);
            other.scale_shift = sib >> 6;
          }
        }
        const bool no_base = mod == 0 && base == 5;
        if (no_base) other.reg = long_mode && rm == 5 ? Operand::kRipBase : Operand::kNoIndex;
        else other.reg = base + ((rex & 1) ? 8U : 0U);
        other.stack = !long_mode && !no_base && (base == 4 || base == 5);
        const unsigned disp_bytes = mod == 1 ? 1 : (mod == 2 || no_base ? 4 : 0);
        if (disp_bytes > size - pos) break;
        for (unsigned i = 0; i < disp_bytes; ++i)
          other.displacement |= std::uint32_t(bytes[pos++]) << (8 * i);
        other.displacement = sign_extend(other.displacement, disp_bytes);
      }
      const bool reg_first = opcode == 0x8b || opcode == 0x8d ||
          zero_extend || sign_extend_move || opcode == 0x8a || multiply || conditional_move ||
          (binary_alu && (opcode & 2));
      op.lhs = reg_first ? reg : other;
      op.rhs = reg_first ? other : reg;
      if (zero_extend || move_byte) {
        if (word && zero_extend) break;
        op.width = opcode == 0x0fb7 ? 2 : 1;
        // Without REX, byte register encodings 4 through 7 use the high byte.
        if (op.width == 1 && !rex && ((move_byte && reg.reg >= 4) ||
            (!other.memory && other.reg >= 4))) break;
        op.kind = move_byte ? Instruction::MoveByte : Instruction::MoveZeroExtend;
      } else if (sign_extend_move) {
        if (op.width < 4) break;
        if (opcode == 0x0fbe && !rex && !other.memory && other.reg >= 4) {
          op.rhs.reg -= 4;
          op.rhs.high_byte = true;
        }
        op.kind = Instruction::MoveSignExtend;
      } else if (conditional_move) {
        // Memory sources must be evaluated even when the condition is false.
        if (other.memory || op.width < 4) break;
        op.kind = Instruction::ConditionalMove;
      } else if (opcode == 0x8d) {
        if (!other.memory) break;
        op.kind = Instruction::Lea;
      } else if (opcode == 0xff) {
        if (other.memory || group > 1) break;
        op.kind = group == 0 ? Instruction::Increment : Instruction::Decrement;
      } else if (group_immediate || move_immediate || test_immediate) {
        if (group_immediate) {
          op.kind = kGroupOne[group];
          if (op.kind == Instruction::Unsupported || (other.memory && op.kind != Instruction::Compare)) break;
        } else {
          if (group != 0) break;
          op.kind = test_immediate ? Instruction::Test
              : opcode == 0xc6 ? Instruction::MoveByte : Instruction::Move;
        }
        if (opcode == 0x80 || opcode == 0xc6 || opcode == 0xf6) {
          op.width = 1;
          if (!rex && !other.memory && other.reg >= 4) break;
        }
        const unsigned literal_width = opcode == 0x83 ? 1 : (op.width == 8 ? 4 : op.width);
        if (literal_width > size - pos) break;
        op.rhs = immediate(literal_width, opcode == 0x83 || op.width == 8);
      } else if (multiply) {
        // IMUL changes CF and OF while preserving the other arithmetic flags.
        if (op.width < 4 || block.flag_width) break;
        op.kind = Instruction::SignedMultiply;
        if (multiply_immediate) {
          const unsigned literal_width = opcode == 0x6b ? 1 : 4;
          if (literal_width > size - pos) break;
          op.multiplier = immediate(literal_width, true).immediate_value;
        }
      } else if (shift) {
        // D0 /5 shifts one low byte, preserves its register's upper bits,
        // and consumes the same incoming AF as the scalar SHR implementation.
        const bool byte_shr = opcode == 0xd0;
        if (byte_shr) {
          if (!long_mode || group != 5 || (!rex && other.reg >= 4)) break;
          op.width = 1;
        }
        if (other.memory || (!byte_shr && op.width < 4)) break;
        if (opcode == 0xc1 && pos == size) break;
        if (group <= 1) {
          // A runtime zero count inherits CF and OF. Keep any earlier
          // outstanding rotate flags in the preceding block.
          if (opcode == 0xd3 && block.rotate_carry_index != Block::kNoFlagSource) break;
          op.kind = group == 0 ? Instruction::RotateLeft : Instruction::RotateRight;
          if (opcode == 0xd3) op.rhs = Operand{1}; // CL
          else {
            const auto count = opcode == 0xd1 ? 1U : unsigned(bytes[pos++]);
            op.rhs = Operand::literal(count & (op.width * 8 - 1));
          }
        } else {
          // Shifts can keep incoming OF, and variable zero counts can keep all flags.
          if (group < 4 || block.flag_width || block.rotate_carry_index != Block::kNoFlagSource) break;
          op.kind = group == 5 ? Instruction::ShiftRight
              : group == 7 ? Instruction::ShiftArithmetic : Instruction::ShiftLeft;
          op.rhs = opcode == 0xd3 ? Operand{1} : Operand::literal(opcode == 0xd1 || byte_shr ? 1 : bytes[pos++]);
        }
      } else if (opcode == 0x84 || opcode == 0x85) {
        if (opcode == 0x84) {
          // Without REX, encodings 4 through 7 refer to AH, CH, DH and BH.
          if (!rex && (reg.reg >= 4 || (!other.memory && other.reg >= 4))) break;
          op.width = 1;
        }
        op.kind = Instruction::Test;
      } else if (binary_alu) {
        // Read-modify-write uses the guarded RAM callback, never LOCK forms.
        const bool subtract_memory = opcode == 0x29 && op.width == 8;
        const bool add_memory = long_mode && opcode == 0x01 && op.width >= 4;
        if (op.lhs.memory && direct_alu != Instruction::Compare && !subtract_memory && !add_memory) break;
        if (!(opcode & 1)) {
          op.width = 1;
          if (!rex && (reg.reg >= 4 || (!other.memory && other.reg >= 4))) break;
        }
        op.kind = direct_alu;
      }
    } else {
      if (rex || word) break;
      unsigned disp_bytes = 1;
      if (opcode == 0x0f && pos < size && bytes[pos] >= 0x80 && bytes[pos] < 0x90) {
        opcode = 0x0f00U | bytes[pos++];
        op.opcode = opcode;
        disp_bytes = 4;
      }
      const bool conditional = (opcode >= 0x70 && opcode <= 0x7f) ||
          (opcode >= 0x0f80 && opcode <= 0x0f8f);
      if (conditional) {
        op.condition = kArmCondition[opcode & 15];
        op.kind = Instruction::Conditional;
      } else if (opcode == 0xeb || opcode == 0xe9) {
        if (opcode == 0xe9) disp_bytes = 4;
        op.kind = Instruction::Jump;
      } else {
        break;
      }
      if (disp_bytes > size - pos) break;
      std::uint32_t displacement = 0;
      for (unsigned i = 0; i < disp_bytes; ++i)
        displacement |= std::uint32_t(bytes[pos++]) << (8 * i);
      const auto target = rip + pos + signed_offset(sign_extend(displacement, disp_bytes));
      if (long_mode && !canonical(target)) break;
      block.target = long_mode ? target : std::uint32_t(target);
    }
    if (long_mode && word && opcode != 0x89 && opcode != 0x8b &&
        op.kind != Instruction::Compare && op.kind != Instruction::Test) break;
    // Keep legacy stores terminal except for ordinary DWORD MOVs to a fixed
    // ESP offset. Never extend their staged chain through a stack-base change
    // or another kind of write.
    const bool changes_stack_base = !long_mode && op.writes_register() && op.lhs.reg == 4;
    const bool legacy_store = !long_mode && op.writes_ram();
    const bool chain_stack_store = legacy_store && fixed_stack_base && op.writes_esp_dword();
    if (!long_mode && block.writes && (changes_stack_base || (legacy_store && !chain_stack_store))) break;
    fixed_stack_base &= !changes_stack_base;
    // A guarded RAM arithmetic operation uses the primary flag slots in its callback.
    // Commit it before a subsequent logical operation that inherits its AF.
    if (Instruction::logical(op.kind) && block.auxiliary_index != Block::kNoFlagSource &&
        block.instructions[block.auxiliary_index].writes_ram()) break;
    const bool inc_dec = op.kind == Instruction::Increment || op.kind == Instruction::Decrement;
    if (op.kind == Instruction::Compare || Instruction::logical(op.kind) || Instruction::shift(op.kind) || inc_dec ||
        op.kind == Instruction::Add || op.kind == Instruction::Subtract ||
        op.kind == Instruction::SignedMultiply) {
      // INC/DEC can stay with an earlier carry producer if a later
      // operation in this block replaces the carry before it is observed.
      if (!inc_dec) carry_boundary = 0;
      else if (!carry_preserved) {
        // DEC sets ZF for JNZ but preserves the body's carry. Capture that
        // carry in the final native round so the caller can observe it on exit.
        const bool jnz = (size - pos >= 2 && bytes[pos] == 0x75) ||
            (size - pos >= 6 && bytes[pos] == 0x0f && bytes[pos + 1] == 0x85);
        const bool from_rotate = block.rotate_carry_index != Block::kNoFlagSource;
        const bool can_capture = from_rotate ? block.instructions[block.rotate_carry_index].rhs.immediate
            : Instruction::logical(block.flag_op) || block.flag_op == Instruction::Add ||
              block.flag_op == Instruction::Subtract || block.flag_op == Instruction::Compare;
        // A register ADD with a RAM source uses the same saved carry operands
        // as its register form. A later MOV to RAM cannot change those flags.
        const auto& producer = block.instructions[block.flag_index];
        const bool saved_carry = block.register_only ||
            (producer.kind == Instruction::Add && !producer.lhs.memory && producer.rhs.memory && !from_rotate);
        if (op.kind == Instruction::Decrement && op.width >= 4 && jnz &&
            saved_carry && !carry_boundary && can_capture) {
          block.decrement_carry_index = from_rotate ? block.rotate_carry_index : block.flag_index;
        } else if (!long_mode) {
          break;
        } else if (!carry_boundary) {
          carry_boundary = begin;
        }
      }
      block.flag_width = op.width;
      block.flag_op = op.kind;
      block.flag_index = block.count;
      block.rotate_carry_index = block.rotate_overflow_index = Block::kNoFlagSource;
      if (Instruction::sets_auxiliary(op.kind)) block.auxiliary_index = block.count;
    } else if (Instruction::rotate(op.kind)) {
      ++block.rotates;
      const auto count = op.rhs.immediate_value;
      if (!op.rhs.immediate) {
        ++block.variable_rotates;
        block.rotate_carry_index = block.rotate_overflow_index = block.count;
        if (op.width == 8) block.last_variable_rotate_offset = op.begin;
      } else {
        if (count) block.rotate_carry_index = block.count;
        if (count && op.width == 8) block.last_wide_rotate_offset = op.begin;
        // Match the interpreter's retained OF for counts greater than one.
        if (count == 1) block.rotate_overflow_index = block.count;
      }
    }
    if (op.lhs.memory && op.lhs.reg == Operand::kRipBase)
      op.lhs.immediate_value = rip + pos + signed_offset(op.lhs.displacement);
    if (op.rhs.memory && op.rhs.reg == Operand::kRipBase)
      op.rhs.immediate_value = rip + pos + signed_offset(op.rhs.displacement);
    op.end = pos;
    block.instructions[block.count++] = op;
    block.reads_segment |= op.rhs.segment_prefix != 0;
    block.register_only = block.register_only && !op.lhs.memory &&
        (!op.rhs.memory || op.kind == Instruction::Lea);
    block.size = pos;
    if (op.writes_ram()) {
      block.ram_adds += op.kind == Instruction::Add;
      if (++block.writes == Block::kMaxWrites || (legacy_store && !chain_stack_store)) break;
    }
    if (op.kind == Instruction::Conditional || op.kind == Instruction::Jump ||
        op.kind == Instruction::SignedMultiply || op.kind == Instruction::ConditionalMove) break;
  }
  if (carry_boundary) return decode(bytes, carry_boundary, rip, long_mode, allow_segment_loads);
  // A read-only round can validate a new address with the guarded loader.
  // Repeated stores still require fixed addresses for the pending writes.
  // Legacy execution can repeat only when no segment or memory is accessed.
  block.repeats = (long_mode || block.register_only) && block.target == rip && block.uses_arm_condition() &&
      (!block.writes || fixed_loop_addresses(block));
  return block;
}

// A translation failure never guesses the effects of the undecoded suffix.
// Known architectural exits may retire the preceding, fully decoded prefix;
// an unfamiliar opcode/operand rejects the whole candidate before execution.
// Keep decode() available to the interpreter's independently guarded batches.
inline Block decode_jit(const std::uint8_t* bytes, unsigned size, std::uint64_t rip,
                        bool long_mode = true, bool allow_segment_loads = false) {
  auto block = decode(bytes, size, rip, long_mode, allow_segment_loads);
  if (block.size == size || block.count == Block::kMaxInstructions) return block;
  if (block.count) {
    const auto& last = block.instructions[block.count - 1];
    if (last.kind == Instruction::Conditional || last.kind == Instruction::Jump ||
        last.kind == Instruction::ConditionalMove || last.kind == Instruction::SignedMultiply ||
        block.writes == Block::kMaxWrites ||
        (!long_mode && last.writes_ram() && !last.writes_esp_dword())) return block;
  }
  const auto next = bytes[block.size];
  // These are explicit dispatch/flag/IRQ boundaries, not translated opcodes.
  if (next == 0xf4 || next == 0xfa || next == 0xfb || next == 0x9c || next == 0x9d ||
      next == 0x9e || next == 0x9f || next == 0xc3 || next == 0xc2 || next == 0xe8 ||
      next == 0xcf || next == 0xcc || next == 0xcd) return block;
  if (next == 0x0f && size - block.size >= 2) {
    const auto second = bytes[block.size + 1];
    if (second == 0x31 || second == 0xa2 || second == 0x32 || second == 0x30 ||
        second == 0x20 || second == 0x22 || second == 0x05 || second == 0x07) return block;
  }
  block.rejected = true;
  return block;
}

// An affine register transition F has linear differences modulo its register width.
// If its third difference is zero for the current state, every subsequent
// difference of that order is zero too. Run the final round normally so its
// branch and all x86 flags can be retired by either execution path.
struct RegisterStateVector {
  static constexpr unsigned kMinRounds = 32;
  static constexpr unsigned kRegisters = 16;
  using Registers = std::array<std::uint64_t, kRegisters>;

  unsigned counter = kRegisters;
  unsigned written_registers = 0;
  unsigned rotate_left = 0, rotate_right = 0;
  unsigned compare_register = kRegisters;

  static RegisterStateVector build(const Block& block) noexcept {
    if (!block.repeats || !block.register_only || block.count < 2) return {};
    const auto& branch = block.instructions[block.count - 1];
    const auto& last = block.instructions[block.count - 2];
    if (block.long_mode && block.count == 4 && branch.kind == Instruction::Conditional &&
        (branch.opcode & 15) == 15 && block.flag_index == 2) { // x86 JG
      const auto& difference = block.instructions[0];
      const auto& increment = block.instructions[1];
      if (difference.kind == Instruction::Subtract && difference.width == 8 &&
          !difference.rhs.immediate && difference.lhs.reg < kRegisters &&
          difference.rhs.reg < kRegisters && difference.lhs.reg != difference.rhs.reg &&
          increment.kind == Instruction::Increment && increment.width == 8 &&
          increment.lhs.reg == difference.rhs.reg &&
          last.kind == Instruction::Compare && last.width == 8 && !last.rhs.immediate &&
          last.lhs.reg == difference.lhs.reg && last.rhs.reg == difference.rhs.reg)
        return {difference.rhs.reg, 0, 0, 0, difference.lhs.reg};
      return {};
    }
    const bool countdown = last.kind == Instruction::Decrement || (last.kind == Instruction::Subtract &&
        last.rhs.immediate && last.rhs.immediate_value == 1);
    if (branch.kind != Instruction::Conditional || (branch.opcode & 15) != 5 || // x86 JNZ
        block.flag_index != block.count - 2 || !countdown ||
        (last.width != 4 && (!block.long_mode || last.width != 8)) ||
        last.lhs.reg >= kRegisters)
      return {};

    // A single dword ADD/SUB has a closed form modulo 2^32 in either mode.
    // Mixed-width bodies still need every individual x86 write to zero-extend.
    const bool dword_sum = single_add_sub(block) && block.instructions[0].width == 4;
    const unsigned body_width = block.long_mode && !dword_sum ? 8 : 4;
    unsigned written = 0, read = 0, left = 0, right = 0;
    for (unsigned i = 0; i + 2 < block.count; ++i) {
      const auto& op = block.instructions[i];
      if (op.kind == Instruction::Nop) continue;
      if (op.width != body_width || op.lhs.reg >= kRegisters || op.lhs.reg == last.lhs.reg ||
          op.rhs.memory) return {};
      const auto destination = 1U << op.lhs.reg;
      if (Instruction::rotate(op.kind)) {
        // CL may change only through the loop's final DEC-equivalent SUB.
        constexpr unsigned rcx = 1;
        if (!block.long_mode || last.lhs.reg != rcx || op.rhs.immediate ||
            op.rhs.reg != rcx || ((left | right) & destination)) return {};
        (op.kind == Instruction::RotateLeft ? left : right) |= destination;
        continue;
      }
      written |= destination;
      if (op.kind == Instruction::Increment || op.kind == Instruction::Decrement) continue;
      if (op.kind != Instruction::Move && op.kind != Instruction::Add &&
          op.kind != Instruction::Subtract) return {};
      if (!op.rhs.immediate) {
        if (op.rhs.reg >= kRegisters || (op.rhs.reg == last.lhs.reg && op.width != last.width)) return {};
        read |= 1U << op.rhs.reg;
      }
    }
    // A rotated value must not participate in the affine register recurrence.
    if ((left | right) & (read | written)) return {};
    return {last.lhs.reg, written, left, right};
  }

  unsigned project_tail(const Block& block, const std::uint64_t* initial,
                        unsigned limit, Registers& tail,
                        unsigned minimum_rounds = kMinRounds) const noexcept {
    if (counter == kRegisters || limit < minimum_rounds) return 0;
    const bool narrow = block.instructions[block.count - 2].width == 4;
    const auto before = narrow ? std::uint64_t(std::uint32_t(initial[counter])) : initial[counter];
    // A zero counter wraps; its next zero is beyond an unsigned run budget.
    const auto rounds = before && before < limit ? unsigned(before) : limit;
    if (rounds < minimum_rounds) return 0;

    const auto skipped = std::uint64_t(rounds - 1);
    const auto pairs = skipped * (skipped - 1) / 2;
    const auto& first_op = block.instructions[0];
    if (single_add_sub(block)) {
      const std::uint64_t mask = first_op.width == 4 ? UINT32_MAX : UINT64_MAX;
      std::copy_n(initial, kRegisters, tail.begin());
      auto& result = tail[first_op.lhs.reg];
      if (!first_op.rhs.immediate && first_op.rhs.reg == first_op.lhs.reg) {
        // Self-add doubles modulo the x86 width. Self-subtract clears it.
        result = first_op.kind == Instruction::Add && skipped < first_op.width * 8
            ? (result << skipped) & mask : 0;
      } else {
        const auto& source = first_op.rhs;
        const auto sum = !source.immediate && source.reg == counter
            ? skipped * before - pairs
            : skipped * (source.immediate ? source.immediate_value : initial[source.reg]);
        result = (first_op.kind == Instruction::Add ? result + sum : result - sum) & mask;
      }
      tail[counter] = (before - skipped) & (narrow ? UINT32_MAX : UINT64_MAX);
      return rounds;
    }
    const std::uint64_t mask = block.long_mode ? UINT64_MAX : UINT32_MAX;
    Registers once;
    std::copy_n(initial, kRegisters, once.begin());
    body(block, once);
    auto twice = once;
    body(block, twice);
    auto thrice = twice;
    body(block, thrice);

    for (unsigned i = 0; i < kRegisters; ++i) {
      if (!(written_registers & (1U << i))) {
        tail[i] = initial[i];
        continue;
      }
      const auto first = once[i] - initial[i];
      const auto second = twice[i] - once[i];
      const auto delta = second - first;
      if (((thrice[i] - twice[i] - second - delta) & mask) != 0) return 0;
      tail[i] = (initial[i] + skipped * first + pairs * delta) & mask;
    }
    if (rotate_left || rotate_right) {
      // The skipped CL counts form a descending sequence. Reducing the sum
      // modulo 64 also handles wrap in ECX/RCX and masking CL to six bits.
      const auto amount = unsigned((skipped * before - pairs) & 63U);
      if (amount) {
        for (unsigned i = 0; i < kRegisters; ++i) {
          const auto bit = 1U << i;
          const auto value = initial[i];
          if (rotate_left & bit) tail[i] = (value << amount) | (value >> (64 - amount));
          if (rotate_right & bit) tail[i] = (value >> amount) | (value << (64 - amount));
        }
      }
    }
    tail[counter] = before - skipped;
    if (narrow) tail[counter] = std::uint32_t(tail[counter]);
    return rounds;
  }

  unsigned project_compare(const std::uint64_t* initial, unsigned limit,
                           std::uint64_t& lhs, std::uint64_t& rhs) const noexcept {
    // This four-instruction loop can project within the 32-step SMP quantum.
    constexpr unsigned min_rounds = 4;
    if (limit < min_rounds) return 0;
    const auto value = initial[compare_register], start = initial[counter];
    if (value > INT64_MAX || start > INT64_MAX) return 0;
    limit = unsigned(std::min<std::uint64_t>(limit, INT64_MAX - start));
    if (limit < min_rounds) return 0;

    // After n rounds, JG is taken iff value > (n+1)*start + n*(n+1)/2.
    // Compare before multiplying by start so even large signed values fit.
    const auto continues = [&](std::uint64_t n) {
      const auto sum = n * (n + 1) / 2;
      return sum < value && start <= (value - sum - 1) / (n + 1);
    };
    unsigned rounds = limit;
    if (!continues(limit)) {
      if (!continues(min_rounds - 1)) return 0;
      unsigned first = min_rounds;
      while (first < rounds) {
        const auto middle = first + (rounds - first) / 2;
        if (continues(middle)) first = middle + 1;
        else rounds = middle;
      }
    }
    const auto n = std::uint64_t(rounds);
    // The previous comparison was true. The final subtraction cannot
    // underflow, so both operands of the final signed CMP are nonnegative.
    lhs = value - n * start - n * (n - 1) / 2;
    rhs = start + n;
    return rounds;
  }

 private:
  static bool single_add_sub(const Block& block) noexcept {
    const auto kind = block.instructions[0].kind;
    return block.count == 3 && (kind == Instruction::Add || kind == Instruction::Subtract);
  }

  static void body(const Block& block, Registers& registers) noexcept {
    for (unsigned i = 0; i + 2 < block.count; ++i) {
      const auto& op = block.instructions[i];
      if (op.kind == Instruction::Nop || Instruction::rotate(op.kind)) continue;
      auto& left = registers[op.lhs.reg];
      if (op.kind == Instruction::Increment) {
        ++left;
        continue;
      }
      if (op.kind == Instruction::Decrement) {
        --left;
        continue;
      }
      const auto right = op.rhs.immediate ? op.rhs.immediate_value : registers[op.rhs.reg];
      switch (op.kind) {
        case Instruction::Move: left = right; break;
        case Instruction::Add: left += right; break;
        case Instruction::Subtract: left -= right; break;
        default: break;
      }
    }
    const auto& countdown = block.instructions[block.count - 2];
    auto& count = registers[countdown.lhs.reg];
    --count;
    if (countdown.width == 4) count = std::uint32_t(count);
  }
};

// Fixed operands turn each bit of an independent register into an identity,
// a negation or a constant. Compose the body once and use parity to project
// the skipped rounds. The caller executes the last round to recover flags.
inline unsigned project_bitwise_tail(const Block& block, const std::uint64_t* initial,
                                    unsigned limit, RegisterStateVector::Registers& tail,
                                    unsigned minimum_rounds) noexcept {
  if (!block.repeats || !block.register_only || block.count < 3) return 0;
  const auto& branch = block.instructions[block.count - 1];
  const auto& countdown = block.instructions[block.count - 2];
  const auto end_of_body = block.count - 2;
  const auto counter = countdown.lhs.reg;
  if (branch.kind != Instruction::Conditional || (branch.opcode & 15) != 5 ||
      block.flag_index != end_of_body || counter >= RegisterStateVector::kRegisters ||
      (countdown.width != 4 && countdown.width != 8) ||
      (countdown.kind != Instruction::Decrement &&
       !(countdown.kind == Instruction::Subtract && countdown.rhs.immediate &&
         countdown.rhs.immediate_value == 1)))
    return 0;

  unsigned written = 1U << counter;
  for (unsigned i = 0; i < end_of_body; ++i) {
    const auto& op = block.instructions[i];
    if (op.kind == Instruction::Nop) continue;
    if (op.lhs.reg >= RegisterStateVector::kRegisters || op.lhs.reg == counter ||
        (op.width != 4 && op.width != 8) ||
        (op.kind != Instruction::Move && op.kind != Instruction::And &&
         op.kind != Instruction::Or && op.kind != Instruction::Xor))
      return 0;
    written |= 1U << op.lhs.reg;
  }
  if (written == (1U << counter)) return 0;

  const auto counter_mask = countdown.width == 4 ? std::uint64_t(UINT32_MAX) : UINT64_MAX;
  const auto count = initial[counter] & counter_mask;
  const auto rounds = count && count < limit ? unsigned(count) : limit;
  if (rounds < minimum_rounds) return 0;
  RegisterStateVector::Registers passthrough, flip{};
  passthrough.fill(UINT64_MAX);
  for (unsigned i = 0; i < end_of_body; ++i) {
    const auto& op = block.instructions[i];
    if (op.kind == Instruction::Nop) continue;
    if (!op.rhs.immediate &&
        (op.rhs.reg >= RegisterStateVector::kRegisters || (written & (1U << op.rhs.reg))))
      return 0;

    const auto width_mask = op.width == 4 ? std::uint64_t(UINT32_MAX) : UINT64_MAX;
    const auto source = (op.rhs.immediate ? op.rhs.immediate_value : initial[op.rhs.reg]) & width_mask;
    auto keep = width_mask;
    auto invert = source;
    switch (op.kind) {
      case Instruction::Move: keep = 0; break;
      case Instruction::And: keep = source; invert = 0; break;
      case Instruction::Or: keep ^= source; break;
      case Instruction::Xor: break;
      default: return 0;
    }
    passthrough[op.lhs.reg] &= keep;
    flip[op.lhs.reg] = (flip[op.lhs.reg] & keep) ^ invert;
  }

  const auto skipped = rounds - 1;
  for (unsigned i = 0; i < RegisterStateVector::kRegisters; ++i) {
    const auto changed = (skipped & 1U) ? flip[i] : flip[i] & ~passthrough[i];
    tail[i] = (initial[i] & passthrough[i]) ^ changed;
  }
  tail[counter] = (count - skipped) & counter_mask;
  return rounds;
}

// A worker keeps a bounded view of the ordinary bytes used by one x86 loop.
// Distinct words in the same guest page are independent. Publication runs
// under the board bus and rechecks every original input at byte precision.
struct RamView {
  struct Word {
    std::uint64_t linear, physical, original;
    unsigned spec, width;
    bool input;
  };
  std::array<Word, Block::kMaxInstructions * 2> words;
  unsigned count = 0;

  const Word* find(std::uint64_t linear, unsigned spec) const noexcept {
    for (unsigned i = 0; i < count; ++i)
      if (words[i].linear == linear && words[i].spec == spec) return &words[i];
    return nullptr;
  }
  const Word* add(Word word) noexcept {
    if (count == words.size()) return nullptr;
    words[count] = word;
    return &words[count++];
  }
  template <class Read> bool inputs_unchanged(Read read) const {
    for (unsigned i = 0; i < count; ++i) {
      const auto& word = words[i];
      if (word.input && read(word.physical, word.width) != word.original) return false;
    }
    return true;
  }
};

#if defined(MUNDO_X_ETHER_ARM64_BLOCKS)
struct PendingRamWrites {
  struct Store {
    std::uint64_t physical, value;
    unsigned width;
  };
  std::array<Store, Block::kMaxWrites> stores;
  std::uint64_t code_first, code_end;
  unsigned count;

  bool stage(std::uint64_t physical, unsigned width, std::uint64_t value) noexcept {
    // A store to the executing bytes would change a later x86 fetch.
    if (physical < code_end && code_first < physical + width) return false;
    for (unsigned i = count; i > 0; --i) {
      const auto& store = stores[i - 1];
      if (store.physical != physical || store.width != width) continue;
      // The new store covers the older store completely. Place it after
      // intermediate partial aliases so loads still read the newest bytes.
      if (i < count) std::move(stores.begin() + i, stores.begin() + count, stores.begin() + i - 1);
      stores[count - 1] = {physical, value, width};
      return true;
    }
    if (count == stores.size()) return false;
    stores[count++] = {physical, value, width};
    return true;
  }

  template <class Read>
  std::uint64_t load(std::uint64_t address, unsigned width, Read&& read) const {
    const auto end = address + width;
    for (unsigned i = count; i > 0; --i) {
      const auto& store = stores[i - 1];
      const auto store_end = store.physical + store.width;
      if (store_end <= address || end <= store.physical) continue;
      if (address >= store.physical && end <= store_end)
        return (store.value >> (8 * (address - store.physical))) & mask(width);
      break;
    }
    auto result = read();
    for (unsigned i = 0; i < count; ++i) {
      const auto& store = stores[i];
      const auto first = std::max(address, store.physical);
      const auto last = std::min(end, store.physical + store.width);
      if (first >= last) continue;
      const auto bits = mask(static_cast<unsigned>(last - first));
      const auto shift = 8 * (first - address);
      const auto value = store.value >> (8 * (first - store.physical));
      result = (result & ~(bits << shift)) | ((value & bits) << shift);
    }
    return result;
  }

 private:
  static std::uint64_t mask(unsigned width) noexcept {
    return width == 8 ? UINT64_MAX : (std::uint64_t{1} << (width * 8)) - 1;
  }
};

inline constexpr unsigned kResidentReadPageBytes = 4096;

struct ResidentReadPage {
  const std::uint8_t* bytes = nullptr;
  std::uint64_t linear = 0;
  const std::uint8_t* xor_base = nullptr;
};

struct ResidentReadPages {
  ResidentReadPage recent, previous;
};

struct Frame {
  using Read = unsigned (*)(Frame*, std::uint64_t, unsigned) noexcept;
  using Write = unsigned (*)(Frame*, std::uint64_t, unsigned, std::uint64_t) noexcept;
  using ChainNext = const void* (*)(Frame*, unsigned) noexcept;
  std::array<std::uint64_t, 16> regs;
  std::uint64_t left = 0, right = 0, loaded = 0;
  std::uint64_t carry_left, carry_right;
  std::uint64_t auxiliary_left, auxiliary_right, rotate_carry_result, rotate_overflow_result;
  std::uint64_t conditional_source;
  Read read;
  Write write;
  void* cpu;
  PendingRamWrites* pending = nullptr;
  unsigned loop_remaining = 1;
  unsigned rotate_count;
  std::uint64_t* guest_regs;
  ResidentReadPages resident;
  unsigned resident_read_hits = 0, resident_read_misses = 0, ram_read_callbacks = 0;
  unsigned state_vector_rounds = 0;
  bool reuse_resident_reads = false;
  bool resident_ram_unavailable = false;
  std::uint64_t fs_base, gs_base;
  ChainNext chain_next = nullptr;
  void* chain_current = nullptr;
  unsigned chain_remaining = 0, chain_retired = 0, chain_blocks = 0;
  bool chain_serial = false;
  std::uint64_t chain_page_epoch = 0;
};

class CodeArenaError : public std::exception {
 public:
  explicit CodeArenaError(const char* operation) noexcept : operation_(operation) {}
  const char* what() const noexcept override { return operation_; }

 private:
  const char* operation_;
};

// The emitter is bounded by decoded instructions. Guest bytes are never
// mapped as host instructions. Only the guarded RAM accessor can supply
// a resident page, and generated loads check the address stays inside it.
class Emitter {
 public:
  struct Words {
    const std::uint32_t* start;
    std::size_t count;
    const std::uint32_t* data() const noexcept { return start; }
    std::size_t size() const noexcept { return count; }
    const std::uint32_t* begin() const noexcept { return start; }
    const std::uint32_t* end() const noexcept { return start + count; }
  };

  explicit Emitter(const Block& block, bool use_resident_reads = true)
      : long_mode_(block.long_mode), register_only_(block.register_only),
        inline_ram_reads_(use_resident_reads && block.long_mode && !block.writes && !block.register_only) {
    emit(0xd50324df); // BTI jc: both the C++ call and a guarded native tail jump.
    if (register_only_) {
      // Leaf blocks never call a memory helper. X12 holds the frame and X13
      // holds the guest register file without saving any host registers.
      emit(0xaa0003ec); // MOV X12,X0
      load(13, offsetof(Frame, guest_regs));
    } else {
      emit(0xa9bf7bf3); // STP X19,X30,[SP,#-16]!
      emit(0xaa0003f3); // MOV X19,X0
    }
    const auto loop_start = static_cast<std::int32_t>(word_count_);
    const auto fusion = block.branch_fusion();
    const Instruction* result_in_x9 = nullptr;
    for (unsigned i = 0; i < block.count; ++i) {
      const auto& op = block.instructions[i];
      const auto* previous_result = std::exchange(result_in_x9, nullptr);
      const auto* next = i + 1 < block.count ? &block.instructions[i + 1] : nullptr;
      const bool capture_flags = block.flag_width && i == block.flag_index;
      const unsigned flag_slot = capture_flags ? offsetof(Frame, left)
          : i == block.auxiliary_index ? offsetof(Frame, auxiliary_left)
          : i == block.decrement_carry_index && !Instruction::logical(op.kind) ? offsetof(Frame, carry_left) : 0;
      if (op.writes_ram()) {
        const auto access = op.kind == Instruction::Subtract ? kMemoryAluAccess | kSubtractAccess
            : op.kind == Instruction::Add ? kMemoryAluAccess : 0;
        prepare_access(op.lhs, op.width, access);
        if (op.rhs.immediate) literal(3, op.rhs.immediate_value, op.width);
        else load(3, op.rhs.reg * 8, op.width);
        call(offsetof(Frame, write));
      } else if (op.kind == Instruction::Move || op.kind == Instruction::MoveByte ||
                 op.kind == Instruction::MoveZeroExtend) {
        read(op.rhs, op.width, previous_result);
        const auto width = op.kind == Instruction::MoveZeroExtend || op.width >= 4 ? 8 : op.width;
        store_result(op, width, next);
        if (register_only_ && op.width >= 4) result_in_x9 = &op;
      } else if (op.kind == Instruction::MoveSignExtend) {
        const auto source = op.opcode == 0x63 ? 4U : (op.opcode & 1U) ? 2U : 1U;
        read(op.rhs, source);
        const auto wide = op.width == 8 ? 0x80400000U : 0; // sf and N for SBFM X.
        emit(0x13000129U | wide | ((source * 8U - 1U) << 10)); // SXTB/SXTH/SXTW W/X9,W/X9
        store(9, op.lhs.reg * 8);
      } else if (op.kind == Instruction::Lea) {
        address(op.rhs, 9);
        if (op.width == 4) emit(0x2a0903e9); // MOV W9,W9 clears the upper half.
        store(9, op.lhs.reg * 8, op.width == 2 ? 2 : 8);
      } else if (op.kind == Instruction::ConditionalMove) {
        // The condition is evaluated after the x86 flags have been committed.
        read(op.rhs, op.width);
        store(9, offsetof(Frame, conditional_source));
      } else if (op.kind == Instruction::SignedMultiply) {
        // The last operation commits through the CPU's exact signed
        // multiplication, including its partial flag update.
        const bool immediate = op.opcode != 0x0faf;
        read(immediate ? op.rhs : op.lhs, op.width);
        store(9, offsetof(Frame, left));
        if (immediate) literal(9, op.multiplier, op.width);
        else read(op.rhs, op.width);
        store(9, offsetof(Frame, right));
      } else if (Instruction::rotate(op.kind)) {
        read(op.lhs, op.width);
        const auto count = unsigned(op.rhs.immediate_value);
        if (!op.rhs.immediate) {
          load(10, op.rhs.reg * 8, 4);
          if (i == block.rotate_carry_index || i == block.rotate_overflow_index)
            store(10, offsetof(Frame, rotate_count), 4);
          if (op.kind == Instruction::RotateLeft) emit(0x4b0a03eaU); // NEG W10,W10
          const auto rorv = op.width == 8 ? 0x9ac02c00U : 0x1ac02c00U;
          emit(rorv | (10U << 16) | (9U << 5) | 9U); // RORV X/W9,X/W9,X/W10
        } else if (count) {
          const auto right = op.kind == Instruction::RotateLeft ? op.width * 8 - count : count;
          const auto extr = op.width == 8 ? 0x93c00000U : 0x13800000U;
          emit(extr | (9U << 16) | (right << 10) | (9U << 5) | 9U); // ROR X/W9,X/W9,#right
        }
        store(9, op.lhs.reg * 8);
        if (i == block.decrement_carry_index) store(9, offsetof(Frame, carry_left));
        else if (i == block.rotate_carry_index) store(9, offsetof(Frame, rotate_carry_result));
        else if (i == block.rotate_overflow_index) store(9, offsetof(Frame, rotate_overflow_result));
      } else if (is_register_alu(op.kind)) {
        register_alu(op, flag_slot, previous_result, next);
        if (register_only_ && op.width >= 4) result_in_x9 = &op;
      } else if (i == block.count - 2 && fusion != Block::BranchFusion::None) {
        // Keep the exact x86 flag producer for deferred architectural reads.
        // X9 stays live until the immediately adjacent branch.
        read(op.lhs, op.width, previous_result);
        if (fusion == Block::BranchFusion::TestZero) {
          store_flag_operands(9, 9, offsetof(Frame, left));
        } else {
          literal(10, op.rhs.immediate_value, op.width);
          store_flag_operands(9, 10, offsetof(Frame, left));
        }
      } else if (op.kind == Instruction::Compare || op.kind == Instruction::Test) {
        // Preserve guarded reads even if later instructions overwrite these flags.
        if (flag_slot || op.lhs.memory) {
          read(op.lhs, op.width, previous_result);
          if (flag_slot) store(9, flag_slot);
        }
        if (flag_slot || op.rhs.memory) {
          read(op.rhs, op.width);
          if (flag_slot) store(9, flag_slot + sizeof(std::uint64_t));
        }
      }
    }
    const auto& last = block.instructions[block.count - 1];
    if (block.uses_arm_condition()) {
      if (fusion != Block::BranchFusion::None) {
        if (fusion == Block::BranchFusion::CompareImmediate) {
          const auto& compare = block.instructions[block.count - 2];
          const auto wide = compare.width == 8 ? 0x80000000U : 0U;
          const auto immediate = compare.rhs.immediate_value;
          if (compare.width >= 4 && immediate <= 4095) {
            emit(0x7100013fU | wide | (std::uint32_t(immediate) << 10)); // CMP W/X9,#imm
          } else {
            const auto shift = compare.width < 4 ? 32U - 8U * compare.width : 0U;
            if (shift) emit(0x53000129U | ((32U - shift) << 16) | ((31U - shift) << 10));
            emit(0x6b0a013fU | wide | (shift << 10)); // CMP W/X9,W/X10,LSL #shift
          }
        }
        emit(0x52800000); // MOV W0,#0: condition false.
        if (fusion == Block::BranchFusion::TestZero) {
          const auto wide = block.flag_width == 8 ? 0x80000000U : 0U;
          // Invert the guest condition: skip setting W0 when it is false.
          const auto nonzero = (last.opcode & 1U) ? 0U : 0x01000000U;
          emit(0x34000049U | wide | nonzero); // CBZ/CBNZ W/X9,+8 (no NZCV write).
        } else {
          emit(0x54000040U | (last.condition ^ 1U)); // B.!cc +8
        }
        emit(0x52800020); // MOV W0,#1: condition true.
      } else {
        branch_flags(block);
        emit(0x1a9f07e0U | ((last.condition ^ 1U) << 12)); // CSET W0,cc
      }
      if (block.repeats) {
        load(11, offsetof(Frame, loop_remaining), 4);
        emit(0x5100056b); // SUB W11,W11,#1
        store(11, offsetof(Frame, loop_remaining), 4);
        emit(0x34000040); // CBZ W0,+8 (guest branch fell through)
        const auto back = loop_start - static_cast<std::int32_t>(word_count_);
        emit(0x3500000bU | ((static_cast<std::uint32_t>(back) & 0x7ffffU) << 5)); // CBNZ W11,loop_start
      }
      emit(0x11000400); // ADD W0,W0,#1
    } else {
      emit(last.kind == Instruction::Jump ? 0x52800040 : 0x52800020); // MOV W0,#2/#1
    }
    const auto epilogue = word_count_;
    if (!register_only_) emit(0xa8c17bf3); // LDP X19,X30,[SP],#16
    if (block.chainable()) {
      // The optional edge guard retires this block and returns only a verified,
      // already-published destination. The next block is entered by BR, never
      // by the central dispatcher. Keep the original return address on every hop.
      load(16, offsetof(Frame, chain_next));
      const auto no_chain = word_count_;
      emit(0); // CBZ X16,RET patched below.
      emit(0xa9bf7bec); // STP X12,X30,[SP,#-16]!
      emit(0x2a0003e1); // MOV W1,W0 (outcome)
      emit(0xaa0c03e0); // MOV X0,X12 (frame)
      emit(0xd63f0200); // BLR X16 (edge guard)
      emit(0xa8c17bec); // LDP X12,X30,[SP],#16
      emit(0xaa0003f0); // MOV X16,X0 (published target)
      emit(0xb4000070); // CBZ X16,+12 (chain completed)
      emit(0xaa0c03e0); // MOV X0,X12
      emit(0xd61f0200); // BR X16 (native tail chain)
      emit(0x52800020); // MOV W0,#1; retired count is in Frame.
      code_[no_chain] = 0xb4000010U | (std::uint32_t(word_count_ - no_chain) << 5);
    }
    emit(0xd65f03c0); // RET
    for (unsigned i = 0; i < exits_; ++i) {
      const auto pos = failed_access_[i];
      code_[pos] = 0x34000000U | (std::uint32_t(epilogue - pos) << 5); // CBZ W0
    }
  }

  Words words() const noexcept { return {code_.data(), word_count_}; }

 private:
  // The largest recipe emits two guarded memory operands, their flag
  // operands and a result. Leave room for 64 ARM words per guest op and
  // 64 more for entry, branching, the chain callback and exit.
  static constexpr std::size_t kMaxWords = 64 * (Block::kMaxInstructions + 1);
  std::array<std::uint32_t, kMaxWords> code_;
  std::size_t word_count_ = 0;
  std::array<std::size_t, Block::kMaxInstructions> failed_access_{};
  unsigned exits_ = 0;
  bool long_mode_, register_only_, inline_ram_reads_;

  void branch_flags(const Block& block) {
    const auto width = block.flag_width;
    const auto wide = width == 8 ? 0x80000000U : 0;
    load(9, offsetof(Frame, left), width);
    if (block.flag_op == Instruction::Decrement) {
      emit(0x7100053fU | wide); // CMP W/X9,#1 before DEC.
      return;
    }
    load(10, offsetof(Frame, right), width);
    switch (block.flag_op) {
      case Instruction::Add: emit(0x2b0a013fU | wide); return; // CMN W/X9,W/X10
      case Instruction::Test:
      case Instruction::And: emit(0x6a0a013fU | wide); return; // TST W/X9,W/X10
      case Instruction::Or:
        emit(0x2a0a0129U | wide); // ORR W/X9,W/X9,W/X10
        emit(0x7100013fU | wide); // CMP W/X9,#0
        return;
      case Instruction::Xor: emit(0x6b0a013fU | wide); return; // a ^ b is zero iff a == b.
      default: break;
    }
    // Align 8- and 16-bit CMP operands with ARM's sign bit. This also
    // preserves unsigned order and the overflow of the narrow subtraction.
    const unsigned shift = width < 4 ? 32U - 8U * width : 0;
    if (shift) emit(0x53000129U | ((32U - shift) << 16) | ((31U - shift) << 10)); // LSL W9,W9,#shift
    emit(0x6b0a013fU | wide | (shift << 10)); // CMP W/X9,W/X10,LSL #shift
  }

  static bool is_register_alu(Instruction::Kind kind) {
    return kind == Instruction::Increment || kind == Instruction::Decrement ||
        kind == Instruction::Add || kind == Instruction::Subtract || kind == Instruction::Xor ||
        kind == Instruction::And || kind == Instruction::Or || Instruction::shift(kind);
  }
  static bool can_read_result(const Instruction& producer, const Operand& operand, unsigned width) {
    return !operand.memory && !operand.immediate && !operand.high_byte && operand.reg == producer.lhs.reg &&
        (width == 8 || (width == 4 && producer.width == 4));
  }
  void store_result(const Instruction& op, unsigned width, const Instruction* next) {
    // In a leaf block the next ALU operation can read and overwrite this
    // register through X9. Publish the slot first if its other operand aliases it.
    if (register_only_ && op.width >= 4 && next && is_register_alu(next->kind) &&
        can_read_result(op, next->lhs, next->width) && (next->rhs.immediate || next->rhs.reg != op.lhs.reg))
      return;
    store(9, op.lhs.reg * 8, width);
  }

  void register_alu(const Instruction& op, unsigned flag_slot, const Instruction* previous_result,
                    const Instruction* next) {
    read(op.lhs, op.width, previous_result);
    const auto wide = op.width == 8 ? 0x80000000U : 0;
    const auto dest_width = op.width < 4 ? op.width : 8;
    const bool inc_dec = op.kind == Instruction::Increment || op.kind == Instruction::Decrement;
    const bool add_sub = op.kind == Instruction::Add || op.kind == Instruction::Subtract;
    const bool negative = op.rhs.immediate_value > INT64_MAX;
    const auto amount = inc_dec ? 1 : negative ? 0U - op.rhs.immediate_value : op.rhs.immediate_value;
    if (inc_dec || (add_sub && op.rhs.immediate && amount <= 4095)) {
      if (flag_slot) {
        if (inc_dec) {
          store(9, flag_slot);
        } else {
          literal(10, op.rhs.immediate_value, op.width);
          store_flag_operands(9, 10, flag_slot);
        }
      }
      const bool subtract = (op.kind == Instruction::Decrement || op.kind == Instruction::Subtract) != negative;
      emit(0x11000129U | (subtract ? 0x40000000U : 0) | wide | (std::uint32_t(amount) << 10));
      store_result(op, dest_width, next);
      return;
    }
    const unsigned left = op.rhs.memory ? 10 : 9;
    const unsigned right = op.rhs.memory ? 9 : 10;
    if (op.rhs.memory) {
      // An ordinary-memory callback may clobber both scratch registers.
      const unsigned left_slot = flag_slot ? flag_slot : offsetof(Frame, left);
      store(9, left_slot);
      read(op.rhs, op.width);
      if (flag_slot) store(9, flag_slot + sizeof(std::uint64_t));
      load(10, left_slot, op.width);
    } else {
      read_value(10, op.rhs, op.width);
      if (flag_slot) store_flag_operands(9, 10, flag_slot);
    }
    std::uint32_t alu;
    switch (op.kind) {
      case Instruction::Subtract: alu = 0x4b000000U; break;
      case Instruction::And: alu = 0x0a000000U; break;
      case Instruction::Or: alu = 0x2a000000U; break;
      case Instruction::Xor: alu = 0x4a000000U; break;
      case Instruction::ShiftLeft: alu = 0x1ac02000U; break;
      case Instruction::ShiftRight: alu = 0x1ac02400U; break;
      case Instruction::ShiftArithmetic: alu = 0x1ac02800U; break;
      default: alu = 0x0b000000U; break; // ADD
    }
    emit(alu | wide | (right << 16) | (left << 5) | 9U);
    store_result(op, dest_width, next);
  }

  void emit(std::uint32_t word) {
    if (word_count_ == code_.size()) throw CodeArenaError("ARM64 JIT emitter capacity exceeded");
    code_[word_count_++] = word;
  }
  unsigned base_register(unsigned offset) const noexcept {
    if (!register_only_) return 19;
    return offset < offsetof(Frame, left) ? 13 : 12;
  }
  void load(unsigned reg, unsigned offset, unsigned width = 8) {
    std::uint32_t load_op = 0x39400000U; // LDRB
    if (width == 8) load_op = 0xf9400000U;
    else if (width == 4) load_op = 0xb9400000U;
    else if (width == 2) load_op = 0x79400000U;
    emit(load_op | ((offset / width) << 10) | (base_register(offset) << 5) | reg);
  }
  void store(unsigned reg, unsigned offset, unsigned width = 8) {
    const auto store_op = width == 1 ? 0x39000000U
        : width == 2 ? 0x79000000U : width == 4 ? 0xb9000000U : 0xf9000000U;
    emit(store_op | ((offset / width) << 10) | (base_register(offset) << 5) | reg);
  }
  void store_flag_operands(unsigned left, unsigned right, unsigned offset) {
    static_assert(offsetof(Frame, right) == offsetof(Frame, left) + 8);
    static_assert(offsetof(Frame, carry_right) == offsetof(Frame, carry_left) + 8);
    static_assert(offsetof(Frame, auxiliary_right) == offsetof(Frame, auxiliary_left) + 8);
    static_assert(offsetof(Frame, auxiliary_left) % 8 == 0 && offsetof(Frame, auxiliary_left) / 8 <= 63);
    emit(0xa9000000U | ((offset / 8) << 15) | (right << 10) | (base_register(offset) << 5) | left);
  }
  void address(const Operand& operand, unsigned reg) {
    if (operand.reg == Operand::kRipBase) {
      literal(reg, operand.immediate_value, 8);
      return;
    }
    if (operand.reg == Operand::kNoIndex) emit(0x52800000U | reg); // MOV Wd,#0
    else load(reg, operand.reg * 8);
    const auto regs = (reg << 5) | reg;
    const auto disp = operand.displacement;
    if (disp && disp <= 4095) {
      emit(0x91000000U | (disp << 10) | regs); // ADD Xd,Xd,#disp
    } else if (disp >= 0xfffff001U) {
      emit(0xd1000000U | ((0U - disp) << 10) | regs); // SUB Xd,Xd,#-disp
    } else if (disp) {
      emit(0x5280000aU | ((disp & 0xffff) << 5)); // MOVZ W10,low
      emit(0x72a0000aU | ((disp >> 16) << 5)); // MOVK W10,high,LSL #16
      emit(0x8b2ac000U | regs); // ADD Xd,Xd,W10,SXTW
    }
    if (operand.index != Operand::kNoIndex) {
      load(10, operand.index * 8);
      emit(0x8b0a0000U | (operand.scale_shift << 10) | regs); // ADD Xd,Xd,X10,LSL #shift
    }
    if (!long_mode_) emit(0x2a0003e0U | (reg << 16) | reg); // MOV Wd,Wd wraps the 32-bit offset.
  }
  void prepare_access(const Operand& operand, unsigned width, unsigned access = 0) {
    address(operand, 1);
    prepare_callback(width | access | (operand.stack ? kStackAccess : 0));
  }
  void prepare_callback(unsigned spec) {
    emit(0xaa1303e0); // MOV X0,X19
    emit(0x52800002U | (spec << 5)); // MOV W2,#access
  }
  void call(unsigned offset) {
    load(9, offset);
    emit(0xd63f0120); // BLR X9
    failed_access_[exits_++] = word_count_;
    emit(0); // Patched to CBZ W0 on failure.
  }
  void literal(unsigned reg, std::uint64_t value, unsigned width) {
    const auto wide = width == 8 ? 0x80000000U : 0;
    if (width == 1) value = std::uint8_t(value);
    else if (width == 2) value = std::uint16_t(value);
    else if (width == 4) value = std::uint32_t(value);
    if ((value | 0xffffU) == (width == 8 ? UINT64_MAX : UINT32_MAX)) {
      emit(0x12800000U | wide | (std::uint32_t(~value & 0xffffU) << 5) | reg); // MOVN
      return;
    }
    emit(0x52800000U | wide | (std::uint32_t(value & 0xffffU) << 5) | reg); // MOVZ
    for (unsigned part = 1; part * 2 < width; ++part) {
      const auto half = std::uint32_t(value >> (part * 16)) & 0xffffU;
      if (half) emit(0x72800000U | wide | (part << 21) | (half << 5) | reg); // MOVK
    }
  }
  void read_value(unsigned reg, const Operand& operand, unsigned width) {
    if (operand.immediate) literal(reg, operand.immediate_value, width);
    else load(reg, operand.reg * 8 + unsigned(operand.high_byte), width);
  }
  void read(const Operand& operand, unsigned width, const Instruction* previous_result = nullptr) {
    if (!operand.memory) {
      // A 32-bit register read must clear the upper bits if the retained
      // result came from a 64-bit write. Narrow reads still use the slot.
      if (previous_result && can_read_result(*previous_result, operand, width)) return;
      read_value(9, operand, width);
      return;
    }
    address(operand, 1);
    // Both the resident-page tag and the guarded callback use the final
    // linear address. A later WRMSR or SWAPGS can reuse the same native code.
    if (operand.segment_prefix) {
      load(10, operand.segment_prefix == 0x64 ? offsetof(Frame, fs_base) : offsetof(Frame, gs_base));
      emit(0x8b0a0021U); // ADD X1,X1,X10
    }
    if (inline_ram_reads_) {
      read_resident_or_callback(width, operand.stack);
      return;
    }
    prepare_callback(width | (operand.stack ? kStackAccess : 0));
    call(offsetof(Frame, read));
    load(9, offsetof(Frame, loaded), width);
  }

  void read_resident_or_callback(unsigned width, bool stack) {
    const auto guard_page = [&](unsigned slot) {
      const auto page = offsetof(Frame, resident) + slot;
      load(9, page + offsetof(ResidentReadPage, bytes));
      const auto no_page = word_count_;
      emit(0); // CBZ X9,miss
      load(10, page + offsetof(ResidentReadPage, linear));
      emit(0xcb0a002b); // SUB X11,X1,X10
      emit(0xf100017fU | ((kResidentReadPageBytes - width) << 10)); // CMP X11,#last
      const auto outside = word_count_;
      emit(0); // B.HI miss
      load(10, page + offsetof(ResidentReadPage, xor_base));
      return std::array{no_page, outside};
    };
    const auto set_miss_target = [&](const auto& checks, std::size_t target) {
      code_[checks[0]] = 0xb4000009U | (std::uint32_t(target - checks[0]) << 5);
      code_[checks[1]] = 0x54000008U | (std::uint32_t(target - checks[1]) << 5);
    };
    const auto recent_checks = guard_page(offsetof(ResidentReadPages, recent));
    const auto direct = word_count_;
    const auto load_op = width == 1 ? 0x38606800U : width == 2 ? 0x78606800U :
                         width == 4 ? 0xb8606800U : 0xf8606800U;
    emit(load_op | (11U << 16) | (9U << 5) | 9U); // LDR{B/H/W/X} 9,[X9,X11]
    // A packed Éter page and its per-offset basis both stay resident for
    // this read-only grant. Plain pages have no basis and skip the decode.
    emit(0xb400006a); // CBZ X10,+3 instructions
    emit(load_op | (11U << 16) | (10U << 5) | 10U); // LDR{B/H/W/X} 10,[X10,X11]
    emit(0xca0a0129); // EOR X9,X9,X10
    constexpr auto hits = offsetof(Frame, resident_read_hits);
    load(10, hits, 4);
    emit(0x1100054a); // ADD W10,W10,#1
    store(10, hits, 4);
    const auto done = word_count_;
    emit(0); // B done
    set_miss_target(recent_checks, word_count_);
    const auto previous_checks = guard_page(offsetof(ResidentReadPages, previous));
    emit(0x14000000U | (std::uint32_t(direct - word_count_) & 0x03ffffffU)); // B direct
    set_miss_target(previous_checks, word_count_);
    prepare_callback(width | (stack ? kStackAccess : 0));
    call(offsetof(Frame, read));
    load(9, offsetof(Frame, loaded), width);
    code_[done] = 0x14000000U | std::uint32_t(word_count_ - done);
  }
};

// Each vCPU owns its arena. The scheduler grants exclusive access to that
// vCPU from preparation through native execution and retirement. Publishers
// run only on the owner, outside generated code or chain callbacks. This
// also permits two consecutive blocks to share a page under strict W^X.
class CodeArena {
 public:
  // 16 MiB per vCPU gives 256 MiB of virtual address space for 16 vCPUs.
  // Only emitted code pages acquire physical backing.
  static constexpr std::size_t kDefaultBytes = 16 * 1024 * 1024;
  static constexpr std::size_t kProtectionStripeBytes = 64 * 1024;
#if defined(MUNDO_X_ETHER_CODE_ARENA_BYTES)
  static constexpr std::size_t kConfiguredBytes = MUNDO_X_ETHER_CODE_ARENA_BYTES;
#else
  static constexpr std::size_t kConfiguredBytes = kDefaultBytes;
#endif

  struct Allocation {
    void* entry = nullptr;
    std::uint64_t generation = 0;
  };

  explicit CodeArena(std::size_t bytes = kConfiguredBytes)
      : page_size_(static_cast<std::size_t>(getpagesize())),
        capacity_(round_up(std::max(bytes, page_size_), page_size_)),
        stripe_bytes_(std::max(kProtectionStripeBytes, page_size_)) {
    if (!capacity_ || capacity_ < bytes) throw CodeArenaError("Invalid ARM64 JIT code arena capacity");
    auto* mapping = mmap(nullptr, capacity_, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED) throw CodeArenaError("ARM64 JIT code arena reservation failed");
    base_ = static_cast<char*>(mapping);
  }
  CodeArena(const CodeArena&) = delete;
  CodeArena& operator=(const CodeArena&) = delete;
  ~CodeArena() { munmap(base_, capacity_); }

  std::size_t bytes_used() const noexcept { return used_; }
  std::size_t capacity() const noexcept { return capacity_; }
  std::uint64_t flushes() const noexcept { return flushes_; }
  bool valid(std::uint64_t generation) const noexcept { return !error_ && generation == generation_; }
  // Predict optional multi-block publications without making any changes.
  // The returned cursor includes alignment and space skipped at stripe ends.
  std::optional<std::size_t> next_position(std::size_t cursor, std::size_t word_count) const noexcept {
    if (error_ || cursor > capacity_ || !fits_one_stripe(word_count)) return std::nullopt;
    const auto bytes = occupied_bytes(word_count);
    const auto stripe_remaining = stripe_bytes_ - cursor % stripe_bytes_;
    const auto skipped = bytes > stripe_remaining ? stripe_remaining : 0;
    if (skipped + bytes > capacity_ - cursor) return std::nullopt;
    return cursor + skipped + bytes;
  }

  Allocation publish(const std::uint32_t* words, std::size_t count, bool allow_flush) {
    if (error_) throw CodeArenaError(error_);
    if (!words || !fits_one_stripe(count))
      throw CodeArenaError("ARM64 JIT block exceeds a code arena protection stripe");
    const auto bytes = count * sizeof(*words);
    const auto occupied = occupied_bytes(count);
    auto end = next_position(used_, count);
    if (!end) {
      // Speculative branch optimizations must keep the owner's current block
      // alive. A required translation, on the other hand, flushes and retries.
      if (!allow_flush) return {};
      discard_code();
      if (error_) throw CodeArenaError(error_);
      ++flushes_;
      end = occupied;
    }

    const auto offset = *end - occupied;
    auto* start = base_ + offset;
    // Change permissions only at fixed boundaries. Even if Linux does not
    // merge adjacent mappings, at most one RX VMA per stripe can remain.
    const auto stripe_start = offset / stripe_bytes_ * stripe_bytes_;
    auto* pages = base_ + stripe_start;
    const auto length = std::min(stripe_bytes_, capacity_ - stripe_start);
    if (mprotect(pages, length, PROT_READ | PROT_WRITE) != 0)
      reject("ARM64 JIT code arena could not make pages writable");
    std::memcpy(start, words, bytes);
    __builtin___clear_cache(start, start + bytes);
    if (mprotect(pages, length, PROT_READ | PROT_EXEC) != 0) {
      // A failed publication must never place a writable address in a handle.
      mprotect(pages, length, PROT_NONE);
      reject("ARM64 JIT code arena could not make pages executable");
    }
    used_ = *end;
    return {start, generation_};
  }

  void reset() noexcept {
    discard_code();
    flushes_ = 0;
  }

 private:
  static std::size_t occupied_bytes(std::size_t words) noexcept {
    return round_up(words * sizeof(std::uint32_t), 16);
  }

  bool fits_one_stripe(std::size_t count) const noexcept {
    return count && count <= std::min(capacity_, stripe_bytes_) / sizeof(std::uint32_t);
  }

  static std::size_t round_up(std::size_t bytes, std::size_t align) noexcept {
    return (bytes + align - 1) / align * align;
  }

  [[noreturn]] void reject(const char* operation) {
    error_ = operation;
    throw CodeArenaError(error_);
  }

  void discard_code() noexcept {
    if (!used_ || error_) return;
    ++generation_;
    const auto length = std::min(capacity_, round_up(used_, stripe_bytes_));
    if (mprotect(base_, length, PROT_NONE) != 0) {
      error_ = "ARM64 JIT code arena could not invalidate its old generation";
      return;
    }
    madvise(base_, length, MADV_DONTNEED);
    used_ = 0;
  }

  const std::size_t page_size_, capacity_, stripe_bytes_;
  char* base_;
  const char* error_ = nullptr;
  std::size_t used_ = 0;
  std::uint64_t generation_ = 1, flushes_ = 0;
};

class NativeCode {
 public:
  using Run = unsigned (*)(Frame*);
  NativeCode() = default;
  NativeCode(const NativeCode&) = delete;
  NativeCode& operator=(const NativeCode&) = delete;
  NativeCode& operator=(NativeCode&& other) noexcept {
    if (this != &other) {
      arena_ = std::exchange(other.arena_, nullptr);
      allocation_ = std::exchange(other.allocation_, {});
    }
    return *this;
  }

  bool build(CodeArena& arena, const Block& block, bool use_resident_reads = true) {
    return build(arena, Emitter(block, use_resident_reads));
  }

  bool build(CodeArena& arena, const Emitter& emitter, bool allow_flush = true) {
    const auto words = emitter.words();
    return build(arena, words.data(), words.size(), allow_flush);
  }

  bool build(CodeArena& arena, const std::uint32_t* words, std::size_t count, bool allow_flush) {
    const auto allocation = arena.publish(words, count, allow_flush);
    if (!allocation.entry) return false;
    arena_ = &arena;
    allocation_ = allocation;
    return true;
  }

  explicit operator bool() const noexcept { return arena_ && arena_->valid(allocation_.generation); }
  const void* entry_point() const noexcept { return *this ? allocation_.entry : nullptr; }
  unsigned run(Frame& frame) const {
    return *this ? reinterpret_cast<Run>(allocation_.entry)(&frame) : 0;
  }
  void clear() noexcept {
    arena_ = nullptr;
    allocation_ = {};
  }

 private:
  const CodeArena* arena_ = nullptr;
  CodeArena::Allocation allocation_{};
};

struct Cache {
  // A negative lookup needs identity and validation bytes, not sixteen decoded
  // instructions. Keep decoded payloads separate from the stable Entry slots.
  // The counter belongs to this non-movable Cache and outlives all its sets.
  struct DecodedBlock {
    Block block;
    std::size_t* live;
    DecodedBlock(const Block& decoded, std::size_t& count) noexcept
        : block(decoded), live(&count) { ++*live; }
    DecodedBlock(const DecodedBlock&) = delete;
    DecodedBlock& operator=(const DecodedBlock&) = delete;
    ~DecodedBlock() { --*live; }
  };
  struct Entry {
    std::uint64_t rip = 0, physical = 0, cr3 = 0;
    std::uint64_t last_used = 0;
    std::uint64_t code_version = 0;
    unsigned cpl = 0, checked_bytes = 0;
    bool occupied = false, joint_checked = false, long_mode = true;
    std::array<std::uint8_t, Block::kMaxBytes> bytes{};
    std::unique_ptr<DecodedBlock> decoded;
    NativeCode code;
    RegisterStateVector state_vector;
    std::array<Entry*, 2> links{};

    bool has_block() const noexcept { return bool(decoded); }
    const Block& block() const noexcept { return decoded->block; }

    unsigned run_state_vector(Frame& frame, unsigned limit) const noexcept {
      if (!decoded) return 0;
      auto* const registers = frame.guest_regs;
      if (state_vector.compare_register != RegisterStateVector::kRegisters) {
        const auto rounds = state_vector.project_compare(registers, limit, frame.left, frame.right);
        if (!rounds) return 0;
        // Use the final CMP operands in normal x86 retirement. This block
        // updates only these two registers and the flags overwritten by CMP.
        registers[state_vector.compare_register] = frame.left;
        registers[state_vector.counter] = frame.right;
        frame.loop_remaining = limit - rounds;
        frame.state_vector_rounds += rounds - 1;
        return frame.left > frame.right ? 2U : 1U;
      }

      RegisterStateVector::Registers tail;
      const auto rounds = state_vector.project_tail(block(), registers, limit, tail);
      if (!rounds) return 0;

      const auto previous_remaining = frame.loop_remaining;
      frame.guest_regs = tail.data();
      frame.loop_remaining = 1;
      const auto outcome = code.run(frame);
      frame.guest_regs = registers;
      const auto expected = tail[state_vector.counter] ? 2U : 1U;
      if (outcome != expected || frame.loop_remaining) {
        frame.loop_remaining = previous_remaining;
        return 0;
      }
      std::copy(tail.begin(), tail.end(), registers);
      frame.loop_remaining = limit - rounds;
      frame.state_vector_rounds += rounds - 1;
      return outcome;
    }

    void invalidate(std::uint64_t address) noexcept {
      // Reuse an existing positive payload when the same slot is decoded
      // again. A new negative result releases it in remember_decoded().
      // This avoids a heap allocation on every mapping/code invalidation.
      code.clear();
      checked_bytes = 0;
      code_version = 0;
      joint_checked = false;
      links = {};
      rip = address;
      occupied = true;
    }

    void clear() noexcept {
      code.clear();
      checked_bytes = 0;
      code_version = 0;
      occupied = false;
      joint_checked = false;
      links = {};
      decoded.reset();
    }
  };
  static constexpr std::uint64_t kLogicalBytes = std::uint64_t{1} << 48;
  static constexpr std::size_t kSets = kTranslationCacheSets;
  static constexpr std::size_t kWays = kTranslationCacheWays;
  struct Set {
    std::array<Entry, kWays> entries;
    std::array<Entry, kWays> probes;
    std::uint64_t clock = 0;
    std::size_t next_probe = 0;
  };
  struct Lookup { Entry& entry; bool pending; std::uint64_t reuse_distance; };
  explicit Cache(std::uint64_t logical_bytes, std::size_t arena_bytes = CodeArena::kConfiguredBytes)
      : logical_bytes_(logical_bytes), code_arena_(arena_bytes) {
    auto* mapping = mmap(nullptr, kMetadataBytes, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED) throw CodeArenaError("ARM64 JIT cache metadata reservation failed");
    metadata_ = static_cast<std::byte*>(mapping);
  }
  Cache(const Cache&) = delete;
  Cache& operator=(const Cache&) = delete;
  ~Cache() {
    destroy_sets();
    munmap(metadata_, kMetadataBytes);
  }
  std::uint64_t logical_bytes() const noexcept { return logical_bytes_; }
  unsigned allocated_sets() const noexcept { return allocated_sets_; }
  unsigned metadata_mappings() const noexcept { return 1; }
  std::size_t decoded_payloads() const noexcept { return decoded_payloads_; }
  std::size_t decoded_payload_bytes() const noexcept { return decoded_payloads_ * sizeof(DecodedBlock); }
  std::size_t header_bytes() const noexcept { return sizeof(Cache) + allocated_sets_ * sizeof(Set); }
  std::size_t metadata_bytes() const noexcept { return header_bytes() + decoded_payload_bytes(); }
  CodeArena& code_arena() noexcept { return code_arena_; }
  const CodeArena& code_arena() const noexcept { return code_arena_; }
  const Set* find_set(std::uint64_t rip) const noexcept { return sets_[set_index(rip)]; }

  void remember_decoded(Entry& entry, const Block& block) {
    if (block.can_translate()) {
      // Allocate before publishing validation state. If allocation fails, the
      // caller retains checked_bytes == 0 and takes the existing scalar path.
      if (entry.decoded) entry.decoded->block = block;
      else entry.decoded = std::make_unique<DecodedBlock>(block, decoded_payloads_);
      entry.state_vector = RegisterStateVector::build(block);
    } else {
      entry.decoded.reset();
      entry.state_vector = {};
    }
    entry.long_mode = block.long_mode;
  }

  Entry* find_compiled(std::uint64_t rip) noexcept {
    auto* set = sets_[set_index(rip)];
    if (!set) return nullptr;
    for (auto& entry : set->entries)
      if (entry.occupied && entry.rip == rip && entry.code) return &entry;
    return nullptr;
  }

  void touch(Entry& entry) noexcept {
    auto& set = *sets_[set_index(entry.rip)];
    entry.last_used = ++set.clock;
  }

  std::optional<Lookup> lookup(std::uint64_t rip) noexcept {
    auto*& storage = sets_[set_index(rip)];
    if (!storage) storage = allocate_set();
    auto& set = *storage;
    const auto now = ++set.clock;
    for (auto& item : set.entries) {
      if (item.occupied && item.rip == rip) {
        item.last_used = now;
        return Lookup{item, false, 0};
      }
    }
    for (auto& item : set.probes) {
      if (item.occupied && item.rip == rip) {
        const auto distance = now - item.last_used;
        item.last_used = now;
        return Lookup{item, true, distance};
      }
    }
    auto& probe = set.probes[set.next_probe];
    set.next_probe = (set.next_probe + 1) % kWays;
    probe.invalidate(rip);
    probe.last_used = now;
    return Lookup{probe, true, 0};
  }

  Entry* admission_slot(const Lookup& lookup) noexcept {
    auto& set = *sets_[set_index(lookup.entry.rip)];
    auto* victim = &set.entries.front();
    for (auto& item : set.entries) {
      if (!item.code) return &item;
      if (item.last_used < victim->last_used) victim = &item;
    }
    // Admit a colliding block only when its observed reuse is at least as
    // frequent as a resident block's. As the old block ages, the new one can enter.
    return lookup.reuse_distance && lookup.reuse_distance <= set.clock - victim->last_used ? victim : nullptr;
  }

  void admit(Entry& probe, Entry& slot) noexcept {
    auto& set = *sets_[set_index(probe.rip)];
    slot = std::move(probe);
    slot.last_used = set.clock;
    probe.clear();
  }
  void clear() noexcept {
    const auto touched = allocated_sets_ * sizeof(Set);
    destroy_sets();
    if (touched) madvise(metadata_, touched, MADV_DONTNEED);
    code_arena_.reset();
  }

 private:
  static constexpr std::size_t kMetadataBytes = kSets * sizeof(Set);

  Set* allocate_set() noexcept {
    // Reserve address space once. Only lookups that materialize a set touch
    // its pages. No later allocation can fail just because the VMA table fills.
    return ::new (metadata_ + allocated_sets_++ * sizeof(Set)) Set{};
  }

  void destroy_sets() noexcept {
    for (auto*& set : sets_) {
      if (set) std::destroy_at(std::exchange(set, nullptr));
    }
    allocated_sets_ = 0;
  }

  std::size_t set_index(std::uint64_t rip) const noexcept {
    return translation_cache_set_index(rip, logical_bytes_);
  }

  std::array<Set*, kSets> sets_{};
  std::byte* metadata_;
  unsigned allocated_sets_ = 0;
  std::size_t decoded_payloads_ = 0;
  const std::uint64_t logical_bytes_;
  CodeArena code_arena_;
};
static_assert(std::is_nothrow_default_constructible_v<Cache::Set>);
#endif

}  // namespace cosmic_pc::ether_arm64
