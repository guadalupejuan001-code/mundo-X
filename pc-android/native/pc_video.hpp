#pragma once

#include "x86_cpu.hpp"
#include "vga_bios_font.hpp"
#include <array>
#include <cstring>
#include <optional>

namespace cosmic_pc {

// The guest owns these pixels. The host presents a copy; it never substitutes
// a desktop, picture or animation for a guest framebuffer.
struct PcVideoInfo {
  bool graphics = false;
  std::uint16_t mode = 3;
  std::uint32_t width = 80, height = 25, pitch = 160;
  std::uint64_t physical_address = 0xb8000, byte_size = 4000;
};

struct PcVideoMode {
  std::uint16_t id, width, height;
};

// Original linear framebuffer device with a deliberately limited VBE 2.0
// layout/interface (4F00..4F03). No banked VGA, palette, GPU command processor,
// accelerated 3D or claim of full VBE certification is implied.
// Layout reference: VESA VBE Core Functions 3.0, pp.25-40 (2.0 fields):
// https://pdos.csail.mit.edu/6.828/2018/readings/hardware/vbe3.pdf
class PcVideo {
 public:
  static constexpr std::uint64_t kFramebufferAddress = 0x40000000ULL;
  static constexpr std::uint64_t kApertureBytes = 128ULL * 1024 * 1024;
  static constexpr std::uint64_t kBiosTablesAddress = 0xc0000;
  static constexpr unsigned kBiosFontHeight = 16;
  inline static constexpr std::array<PcVideoMode, 9> kModes{{
    {0x140, 640, 480}, {0x141, 800, 600}, {0x142, 1024, 768},
    {0x143, 1280, 720}, {0x144, 1920, 1080}, {0x145, 2560, 1440},
    {0x146, 3840, 2160}, {0x147, 7680, 4320}, {0x148, 2340, 1080}
  }};

  static bool available(const MemoryFabric& ram) noexcept {
    return ram.size() >= kFramebufferAddress + kApertureBytes;
  }
  static const PcVideoMode* find_mode(std::uint16_t id) noexcept {
    for (const auto& mode : kModes) if (mode.id == id) return &mode;
    return nullptr;
  }
  static const PcVideoMode* find_resolution(unsigned width, unsigned height) noexcept {
    for (const auto& mode : kModes)
      if (mode.width == width && mode.height == height) return &mode;
    return nullptr;
  }
  PcVideoInfo info() const noexcept { return info_; }
  std::uint16_t current_vbe_mode() const noexcept { return current_vbe_mode_; }
  std::optional<std::uint32_t> input(std::uint16_t port, unsigned width) const noexcept {
    switch (port & 0xfffeU) {
      case kGraphicsIndexPort: return graphics_.input(port & 1U, width);
      case kSequencerIndexPort: return sequencer_.input(port & 1U, width);
      default: return std::nullopt;
    }
  }
  bool output(std::uint16_t port, unsigned width, std::uint32_t value) noexcept {
    switch (port & 0xfffeU) {
      case kGraphicsIndexPort: return graphics_.output(port & 1U, width, value, 0x0f, kGraphicsMasks);
      case kSequencerIndexPort: return sequencer_.output(port & 1U, width, value, 0x07, kSequencerMasks);
      default: return false;
    }
  }
  void watch_writes(MemoryFabric& ram) const {
    ram.enable_write_watch(info_.physical_address, info_.byte_size,
                           available(ram) ? kApertureBytes : info_.byte_size);
  }
  void text_mode(MemoryFabric& ram, std::uint16_t mode, bool preserve = false) {
    const PcVideoInfo text{};
    ram.move_write_watch(text.physical_address, text.byte_size);
    info_ = text;
    info_.mode = mode;
    current_vbe_mode_ = mode | (preserve ? 0x8000 : 0);
    graphics_ = {kTextGraphicsRegisters};
    sequencer_ = {kTextSequencerRegisters};
  }
  bool set_linear_mode(MemoryFabric& ram,const PcVideoMode& mode,bool preserve=false) {
    if (!available(ram)) return false;
    PcVideoInfo next;
    next.graphics = true;
    next.mode = mode.id;
    next.width = mode.width;
    next.height = mode.height;
    next.pitch = std::uint32_t(mode.width) * 4;
    next.physical_address = kFramebufferAddress;
    next.byte_size = std::uint64_t(next.pitch) * next.height;
    if (!next.byte_size || next.byte_size > kApertureBytes) return false;
    if (!preserve) ram.fill(next.physical_address,0,static_cast<std::size_t>(next.byte_size));
    ram.move_write_watch(next.physical_address,next.byte_size);
    info_ = next;
    current_vbe_mode_ = mode.id | 0x4000 | (preserve ? 0x8000 : 0);
    return true;
  }
  void reset(MemoryFabric& ram) {
    text_mode(ram, 3);
    if (!available(ram)) return;
    install_font(ram, kFont8Offset, kBiosFont8);
    install_font(ram, kFont14Offset, kBiosFont14);
    install_font(ram, kFont16Offset, kBiosFont16);
    install_font(ram, kFont14AltOffset, kBiosFont14Alt);
    install_font(ram, kFont16AltOffset, kBiosFont16Alt);
    std::array<std::uint8_t, 256> tables{};
    for (std::size_t i = 0; i < kModes.size(); ++i) put16(tables.data(), i * 2, kModes[i].id);
    put16(tables.data(), kModes.size() * 2, 0xffff);
    const auto text = [&](std::size_t offset, const char* value) {
      std::memcpy(tables.data() + offset, value, std::strlen(value) + 1);
    };
    text(0x40, "COSMIC X PC linear framebuffer");
    text(0x80, "X");
    text(0xa0, "COSMIC X PC");
    text(0xc0, "1");
    ram.write_block(kBiosTablesAddress, tables.data(), tables.size());
  }

  void install_font_vectors(Cpu& cpu) const {
    if (!available(cpu.memory)) return;
    cpu.write32(kFontHighVector * 4, bios_pointer(kFont8Offset + 128 * 8));
    cpu.write32(kFontActiveVector * 4, bios_pointer(kFont16Offset));
  }

  void bios_font_info(Cpu& cpu) const {
    const auto font = cpu.reg8(7); // BH
    std::uint32_t pointer;
    const auto rom_font = [&](unsigned offset, const auto& bitmap, unsigned skip = 0) {
      // Text-only profiles keep the font tables out of resident RAM until
      // a guest explicitly requests a ROM bitmap.
      if (!available(cpu.memory)) install_font(cpu.memory, offset, bitmap);
      return bios_pointer(offset + skip);
    };
    switch (font) {
      case 0: pointer = cpu.read32(kFontHighVector * 4); break;
      case 1: pointer = cpu.read32(kFontActiveVector * 4); break;
      case 2: pointer = rom_font(kFont14Offset, kBiosFont14); break;
      case 3: pointer = rom_font(kFont8Offset, kBiosFont8); break;
      case 4: pointer = rom_font(kFont8Offset, kBiosFont8, 128 * 8); break;
      case 5: pointer = rom_font(kFont14AltOffset, kBiosFont14Alt); break;
      case 6: pointer = rom_font(kFont16Offset, kBiosFont16); break;
      case 7: pointer = rom_font(kFont16AltOffset, kBiosFont16Alt); break;
      default: return; // Standard VGA preserves registers for reserved selectors.
    }
    cpu.load_real_data_segment(Cpu::ES, std::uint16_t(pointer >> 16));
    cpu.set_reg16(Cpu::EBP, std::uint16_t(pointer));
    cpu.set_reg16(Cpu::ECX, cpu.read16(0x485));
    cpu.set_reg8(Cpu::EDX, cpu.read8(0x484));
  }

  // The AX status is the only modified register except BX for 4F03. Unknown
  // functions/modes return a VBE failure, without changing pixels or mode.
  void bios(Cpu& cpu) {
    const auto function = cpu.reg16(Cpu::EAX);
    if (!available(cpu.memory)) { cpu.set_reg16(Cpu::EAX, 0x014f); return; }
    if (function == 0x4f00) {
      std::uint64_t destination;
      if (!buffer_address(cpu, 4, destination)) { failure(cpu); return; }
      std::array<std::uint8_t, 4> requested{};
      cpu.memory.read_block(destination, requested.data(), requested.size());
      const bool extended = requested == std::array<std::uint8_t, 4>{{'V','B','E','2'}};
      const std::size_t bytes = extended ? 512 : 256;
      if (!buffer_address(cpu, bytes, destination)) { failure(cpu); return; }
      std::array<std::uint8_t, 512> block{};
      std::memcpy(block.data(), "VESA", 4);
      put16(block.data(), 4, 0x0200);
      put32(block.data(), 6, bios_pointer(0x40));
      put32(block.data(), 10, 2); // Not programmable through VGA I/O registers.
      put32(block.data(), 14, bios_pointer(0));
      put16(block.data(), 18, kApertureBytes / 65536);
      if (extended) {
        put16(block.data(), 20, 0x0100);
        put32(block.data(), 22, bios_pointer(0x80));
        put32(block.data(), 26, bios_pointer(0xa0));
        put32(block.data(), 30, bios_pointer(0xc0));
      }
      cpu.memory.write_block(destination, block.data(), bytes);
      success(cpu);
      return;
    }
    if (function == 0x4f01) {
      // CX is a mode number, with optional memory-model bits stripped.
      const auto* mode = find_mode(cpu.reg16(Cpu::ECX) & 0x3fff);
      std::uint64_t destination;
      if (!mode || !buffer_address(cpu, 256, destination)) { failure(cpu); return; }
      std::array<std::uint8_t, 256> block{};
      // Supported, required bit1, color, graphics, non-VGA, LFB only. TTY,
      // banked windows, stereo, multiple image pages and 3D are not advertised.
      put16(block.data(), 0, 0x00fb);
      put16(block.data(), 16, std::uint32_t(mode->width) * 4);
      put16(block.data(), 18, mode->width);
      put16(block.data(), 20, mode->height);
      block[24] = 1; // One plane.
      block[25] = 32;
      block[27] = 6; // Direct color.
      block[29] = 0; // Only the visible image is supported; no page flipping.
      block[30] = 1; // VBE's required reserved byte.
      block[31] = 8; block[32] = 16; // Red.
      block[33] = 8; block[34] = 8;  // Green.
      block[35] = 8; block[36] = 0;  // Blue.
      block[37] = 8; block[38] = 24; // Reserved X, not guest alpha.
      block[39] = 0; // Fixed RGB fields; reserved bits are not usable alpha.
      put32(block.data(), 40, kFramebufferAddress);
      cpu.memory.write_block(destination, block.data(), block.size());
      success(cpu);
      return;
    }
    if (function == 0x4f02) {
      const auto request = cpu.reg16(Cpu::EBX);
      const auto* mode = find_mode(request & 0x1ff);
      // CRTC, reserved bits and banked access have no implementation.
      if (!mode || (request & 0x3e00) || !(request & 0x4000)) { failure(cpu); return; }
      if (!set_linear_mode(cpu.memory,*mode,request & 0x8000)) { failure(cpu); return; }
      success(cpu);
      return;
    }
    if (function == 0x4f03) {
      cpu.set_reg16(Cpu::EBX, current_vbe_mode_);
      success(cpu);
      return;
    }
    failure(cpu);
  }

  void copy_bgrx(const MemoryFabric& ram, std::uint8_t* destination,
                 std::size_t capacity) const {
    if (!info_.graphics) throw std::logic_error("El dispositivo de vídeo está en modo texto");
    if (!destination || info_.byte_size > capacity)
      throw std::invalid_argument("Buffer BGRX insuficiente");
    ram.read_block(info_.physical_address, destination, static_cast<std::size_t>(info_.byte_size));
  }
  void copy_rgba(const MemoryFabric& ram, std::uint32_t x, std::uint32_t y,
                 std::uint32_t width, std::uint32_t height,
                 std::uint8_t* destination, std::size_t capacity,
                 std::size_t stride = 0) const {
    if (!info_.graphics) throw std::logic_error("El dispositivo de vídeo está en modo texto");
    if (!width || !height || x > info_.width || width > info_.width - x ||
        y > info_.height || height > info_.height - y)
      throw std::out_of_range("Tile de vídeo fuera del framebuffer");
    const std::size_t row_bytes = std::size_t(width) * 4;
    if (!stride) stride = row_bytes;
    if (stride < row_bytes || !destination || capacity < row_bytes ||
        std::uint64_t(height - 1) > (capacity - row_bytes) / stride)
      throw std::invalid_argument("Buffer RGBA insuficiente o stride inválido");
    for (std::uint32_t row = 0; row < height; ++row) {
      auto* output = destination + std::size_t(row) * stride;
      const auto address = info_.physical_address + std::uint64_t(y + row) * info_.pitch + std::uint64_t(x) * 4;
      ram.read_block(address, output, row_bytes);
      for (std::uint32_t column = 0; column < width; ++column) {
        std::swap(output[column * 4], output[column * 4 + 2]);
        output[column * 4 + 3] = 255;
      }
    }
  }

 private:
  // IBM PS/2 Hardware Interface Technical Reference, Video Subsystems,
  // pp. 2-45 through 2-52 and 2-76 through 2-86. The linear VBE framebuffer
  // has its own mode, address and pixel format.
  static constexpr std::uint16_t kGraphicsIndexPort = 0x3ce, kSequencerIndexPort = 0x3c4;
  inline static constexpr std::array<std::uint8_t, 9> kGraphicsMasks{
    0x0f, 0x0f, 0x0f, 0x1f, 0x03, 0x7b, 0x0f, 0x0f, 0xff};
  inline static constexpr std::array<std::uint8_t, 9> kTextGraphicsRegisters{
    0, 0, 0, 0, 0, 0x10, 0x0e, 0, 0xff};
  inline static constexpr std::array<std::uint8_t, 5> kSequencerMasks{
    0x03, 0x3d, 0x0f, 0x3f, 0x0e};
  inline static constexpr std::array<std::uint8_t, 5> kTextSequencerRegisters{
    0x03, 0, 0x03, 0, 0x02};

  template <std::size_t Count>
  struct IndexedVgaRegisters {
    std::array<std::uint8_t, Count> values;
    std::uint8_t index = 0;

    std::uint8_t data() const noexcept {
      return index < values.size() ? values[index] : 0xff;
    }
    std::optional<std::uint32_t> input(unsigned offset, unsigned width) const noexcept {
      if (width == 1) return offset ? data() : index;
      if (offset == 0 && width == 2) return index | (std::uint32_t(data()) << 8);
      return std::nullopt;
    }
    bool output(unsigned offset, unsigned width, std::uint32_t value,
                std::uint8_t index_mask, const std::array<std::uint8_t, Count>& masks) noexcept {
      if (offset == 0 && (width == 1 || width == 2)) {
        index = std::uint8_t(value & index_mask);
        if (width == 1) return true;
        value >>= 8; // OUTW writes the index first and the data at the next port.
      } else if (offset != 1 || width != 1) {
        return false;
      }
      if (index < values.size()) values[index] = std::uint8_t(value & masks[index]);
      return true;
    }
  };
  static constexpr unsigned kFontHighVector = 0x1f, kFontActiveVector = 0x43;
  // Keep the VBE info block and OEM strings at C000:0000..00FF.
  static constexpr unsigned kFont8Offset = 0x0100, kFont14Offset = 0x0900, kFont16Offset = 0x1700;
  static constexpr unsigned kFont14AltOffset = 0x2700, kFont16AltOffset = 0x2b00;
  template <std::size_t N>
  static void install_font(MemoryFabric& ram, unsigned offset, const std::array<std::uint8_t, N>& font) {
    ram.write_block(kBiosTablesAddress + offset, font.data(), font.size());
  }
  template <std::size_t Rows>
  static constexpr std::array<std::uint8_t, 256 * Rows> scaled_font() {
    std::array<std::uint8_t, 256 * Rows> glyphs{};
    for (std::size_t glyph = 0; glyph < 256; ++glyph)
      for (std::size_t row = 0; row < Rows; ++row) {
        const auto source = (2 * row + 1) * kBiosFontHeight / (2 * Rows);
        glyphs[glyph * Rows + row] = kBiosFont16[glyph * kBiosFontHeight + source];
      }
    return glyphs;
  }
  static const std::array<std::uint8_t, 256 * 8> kBiosFont8;
  static const std::array<std::uint8_t, 256 * 14> kBiosFont14;
  static constexpr char kAlternateGlyphs[] =
      "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
  template <std::size_t Rows>
  using AlternateFont = std::array<std::uint8_t, (sizeof(kAlternateGlyphs) - 1) * (Rows + 1) + 1>;
  template <std::size_t Rows>
  static constexpr AlternateFont<Rows> alternate_font(const std::array<std::uint8_t, 256 * Rows>& base) {
    // VGA's alternate table stores {character, scanlines...} records and
    // ends with character 0. The ninth dot is blank for these glyphs.
    // Shift off-center alphanumerics into that extra space. Keep the original
    // base glyphs for pseudographics, whose ninth dot can repeat the eighth.
    AlternateFont<Rows> table{};
    std::size_t next = 0;
    for (std::uint8_t glyph : kAlternateGlyphs) {
      if (!glyph) break;
      const auto first = std::size_t(glyph) * Rows;
      unsigned ink = 0;
      for (std::size_t row = 0; row < Rows; ++row) ink |= base[first + row];
      if (!ink) continue;
      unsigned left = 0, right = 0;
      while (!(ink & (0x80U >> left))) ++left;
      while (!(ink & (1U << right))) ++right;
      if (right < left + 1) continue;
      const auto shift = (right + 1 - left) / 2;
      table[next++] = glyph;
      for (std::size_t row = 0; row < Rows; ++row)
        table[next++] = std::uint8_t(base[first + row] >> shift);
    }
    return table;
  }
  static const AlternateFont<14> kBiosFont14Alt;
  static const AlternateFont<16> kBiosFont16Alt;
  static_assert(kFont14AltOffset + AlternateFont<14>{}.size() <= kFont16AltOffset);
  static_assert(kFont16AltOffset + AlternateFont<16>{}.size() <= 0x3000);
  PcVideoInfo info_;
  std::uint16_t current_vbe_mode_ = 3;
  IndexedVgaRegisters<9> graphics_{kTextGraphicsRegisters};
  IndexedVgaRegisters<5> sequencer_{kTextSequencerRegisters};
  static void success(Cpu& cpu) { cpu.set_reg16(Cpu::EAX, 0x004f); }
  static void failure(Cpu& cpu) { cpu.set_reg16(Cpu::EAX, 0x014f); }
  static constexpr std::uint32_t bios_pointer(std::uint16_t offset) {
    return (std::uint32_t(kBiosTablesAddress / 16) << 16) | offset;
  }
  static void put16(std::uint8_t* bytes, std::size_t offset, std::uint32_t value) {
    bytes[offset] = std::uint8_t(value);
    bytes[offset + 1] = std::uint8_t(value >> 8);
  }
  static void put32(std::uint8_t* bytes, std::size_t offset, std::uint64_t value) {
    for (unsigned i = 0; i < 4; ++i) bytes[offset + i] = std::uint8_t(value >> (8 * i));
  }
  static bool buffer_address(const Cpu& cpu, std::size_t bytes, std::uint64_t& address) {
    const auto offset = cpu.reg16(Cpu::EDI);
    if (bytes > 0x10000U - unsigned(offset)) return false;
    const auto raw = std::uint64_t(cpu.real_mode_segment_address(Cpu::ES, offset));
    const auto mask = cpu.a20_enabled ? ~std::uint64_t{0} : ~std::uint64_t{0x100000};
    address = raw & mask;
    // Refuse a wrapped buffer as one transaction rather than corrupting IVT.
    if (bytes && ((raw + bytes - 1) & mask) != address + bytes - 1) return false;
    return address <= cpu.memory.size() && bytes <= cpu.memory.size() - address;
  }
};

inline constexpr std::array<std::uint8_t, 256 * 8> PcVideo::kBiosFont8 = PcVideo::scaled_font<8>();
inline constexpr std::array<std::uint8_t, 256 * 14> PcVideo::kBiosFont14 = PcVideo::scaled_font<14>();
inline constexpr PcVideo::AlternateFont<14> PcVideo::kBiosFont14Alt = PcVideo::alternate_font<14>(kBiosFont14);
inline constexpr PcVideo::AlternateFont<16> PcVideo::kBiosFont16Alt = PcVideo::alternate_font<16>(kBiosFont16);

} // namespace cosmic_pc
