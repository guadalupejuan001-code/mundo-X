#include "../x86_cpu.hpp"

#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using cosmic_pc::Cpu;
using cosmic_pc::FaultCode;
using cosmic_pc::StepResult;

constexpr std::uint32_t root = 0x5020;
constexpr std::uint32_t code = 0x2200;
constexpr std::uint32_t data = 0x40123000;
constexpr std::uint32_t large = 0x40400000;
constexpr std::uint32_t pd0 = 0x6000, pd1 = 0x7000, pt1 = 0x8000, alternate_pd = 0x9000;
constexpr auto leaf = pt1 + 8 * ((data >> 12) & 0x1ffU);
constexpr auto large_entry = pd1 + 8 * ((large >> 21) & 0x1ffU);
constexpr std::uint64_t high = 0x1'0000'0000ULL;
constexpr std::uint64_t large_physical = high + 0x200000;
constexpr std::uint64_t small_physical = high + 0x10000;
constexpr std::uint64_t nx = 1ULL << 63;
constexpr std::uint32_t pg_wp_pe = 0x80010011U;

void expect(bool passed, const std::string& reason) {
  if (!passed) throw std::runtime_error(reason);
}

void emit(Cpu& cpu, std::uint32_t address, std::initializer_list<std::uint8_t> bytes) {
  cpu.memory.write_block(address, bytes.begin(), bytes.size());
}

void step(Cpu& cpu, const char* operation) {
  if (cpu.step() != StepResult::Executed)
    throw std::runtime_error(std::string(operation) + ": " +
                             (cpu.fault ? cpu.fault->describe() : "did not retire"));
}

void run(Cpu& cpu, std::initializer_list<std::uint8_t> bytes, const char* operation) {
  emit(cpu, code, bytes);
  cpu.eip = code;
  step(cpu, operation);
}

void fault(Cpu& cpu, FaultCode type, std::uint32_t error, std::uint32_t linear = 0) {
  const auto ip = cpu.eip;
  const auto retired = cpu.instructions;
  expect(cpu.step() == StepResult::Faulted && cpu.fault.has_value(), "expected terminal fault");
  expect(cpu.fault->code == type && cpu.fault->error_code == error,
         "wrong fault: " + cpu.fault->describe());
  if (type == FaultCode::PageFault)
    expect(cpu.fault->linear_address == linear && cpu.cr2 == linear, "incorrect page-fault address");
  expect(cpu.eip == ip && cpu.instructions == retired, "fault retired the instruction");
  cpu.fault.reset();
}

void load_control(Cpu& cpu, std::uint32_t value, std::uint8_t modrm) {
  cpu.regs[Cpu::EAX] = value;
  run(cpu, {0x0f, 0x22, modrm}, "MOV CR");
}

void boot_protected32(Cpu& cpu) {
  cpu.reset(0, 0x1000);
  cpu.a20_enabled = true;
  cpu.idtr = {0, 0};
  cpu.gdtr = {0x27, 0x3000};
  cpu.write64(0x3008, 0x00cf9b000000ffffULL);
  cpu.write64(0x3010, 0x00cf93000000ffffULL);
  cpu.write64(0x3018, 0x00cffb000000ffffULL);
  cpu.write64(0x3020, 0x00cff3000000ffffULL);
  emit(cpu, 0x1000, {0xb8, 0x11, 0, 0x0f, 0x22, 0xc0, 0xea, 0, 0x20, 8, 0});
  emit(cpu, 0x2000, {0x66, 0xb8, 0x10, 0, 0x8e, 0xd8, 0x8e, 0xd0});
  for (unsigned i = 0; i < 6; ++i) step(cpu, "enter protected32");
  expect(std::string(cpu.mode_name()) == "protected32", "fixture needs protected32 code");
  cpu.regs[Cpu::ESP] = 0x12000;
}

void set_up_tables(Cpu& cpu) {
  cpu.write64(root, pd0 | 1U);
  cpu.write64(root + 8, pd1 | 1U);
  cpu.write64(root + 16, ~std::uint64_t{1}); // Non-present disregards reserved bits.
  cpu.write64(pd0, 0x87); // Writable 2-MiB identity page, independent of CR4.PSE.
  cpu.write64(pd1, pt1 | 7U);
  cpu.write64(leaf, small_physical | 7U);
  cpu.write64(large_entry, large_physical | 0x87U);
}

void load_x86(Cpu& cpu, std::uint32_t address) {
  emit(cpu, code, {0xa1});
  cpu.write32(code + 1, address);
  cpu.eip = code;
}

void store_x86(Cpu& cpu, std::uint32_t address, std::uint32_t value) {
  emit(cpu, code, {0xa3});
  cpu.write32(code + 1, address);
  cpu.regs[Cpu::EAX] = value;
  cpu.eip = code;
}

void enable_nx(Cpu& cpu) {
  cpu.regs[Cpu::EAX] = 0x800U;
  cpu.regs[Cpu::EDX] = 0;
  cpu.regs[Cpu::ECX] = 0xc0000080U;
  run(cpu, {0x0f, 0x30}, "WRMSR EFER.NXE");
}

void physical_reach_and_faults() {
  Cpu cpu(high + 0x400000);
  cpu.use_windows_x64_profile();
  boot_protected32(cpu);
  set_up_tables(cpu);
  load_control(cpu, root | 0x1fU, 0xd8); // MOV CR3, EAX, low five bits ignored.
  load_control(cpu, 0x20, 0xe0); // MOV CR4, EAX, PAE only.
  load_control(cpu, pg_wp_pe, 0xc0); // MOV CR0, EAX, load the four PDPTEs.
  expect((cpu.efer & 0x500U) == 0 && cpu.cr4 == 0x20, "fixture is not legacy PAE");

  cpu.write32(small_physical + 0x456, 0x89abcdef);
  cpu.write32(large_physical + 0x1234, 0x12345678);
  const auto inspected = cpu.firmware_ram_page(data + 0x456, 4, false);
  expect(inspected == small_physical + 0x456 && cpu.read64(pd1) == (pt1 | 7U) &&
         cpu.read64(leaf) == (small_physical | 7U), "inspection altered the paging structures");
  load_x86(cpu, data + 0x456);
  step(cpu, "read PAE 4-KiB mapping");
  expect(cpu.regs[Cpu::EAX] == 0x89abcdef && (cpu.read64(pd1) & 0x60U) == 0x20U &&
         (cpu.read64(leaf) & 0x60U) == 0x20U && cpu.read64(root + 8) == (pd1 | 1U),
         "4-KiB read must set A on the PDE and PTE without altering the PDPTE");
  store_x86(cpu, data + 0x456, 0x09876543);
  step(cpu, "write PAE 4-KiB mapping");
  expect(cpu.read32(small_physical + 0x456) == 0x09876543 &&
         (cpu.read64(leaf) & 0x60U) == 0x60U && (cpu.read64(pd1) & 0x60U) == 0x20U,
         "4-KiB write must set D on the PTE only");
  load_x86(cpu, large + 0x1234);
  step(cpu, "read 2-MiB mapping with PSE clear");
  expect(cpu.regs[Cpu::EAX] == 0x12345678, "wrong 2-MiB physical translation");
  store_x86(cpu, large + 0x1ffffc, 0xddccbbaa);
  step(cpu, "write last word of 2-MiB frame");
  expect(cpu.read32(large_physical + 0x1ffffc) == 0xddccbbaa &&
         (cpu.read64(large_entry) & 0x60U) == 0x60U, "2-MiB write missed the frame or A/D bits");

  load_x86(cpu, 0x80000000);
  fault(cpu, FaultCode::PageFault, 0, 0x80000000);
  cpu.write64(large_entry, large_physical | 0x2087U);
  load_x86(cpu, large);
  fault(cpu, FaultCode::PageFault, 9, large);
  cpu.write64(large_entry, (1ULL << 62) | large_physical | 0x87U);
  load_x86(cpu, large);
  fault(cpu, FaultCode::PageFault, 9, large);

  cpu.write64(leaf, small_physical | 5U); // Read-only at the leaf.
  store_x86(cpu, data + 0x456, 0xdeadbeef);
  fault(cpu, FaultCode::PageFault, 3, data + 0x456);
  expect(cpu.read32(small_physical + 0x456) == 0x09876543, "read-only frame was changed");
  load_control(cpu, pg_wp_pe & ~(1U << 16), 0xc0);
  store_x86(cpu, data + 0x456, 0xabcdef01);
  step(cpu, "supervisor write to read-only leaf with WP clear");
  expect(cpu.read32(small_physical + 0x456) == 0xabcdef01, "WP did not allow supervisor write");

  // Fetch protection comes from both levels, and I/D is reserved with NXE=0.
  cpu.write8(small_physical, 0x90);
  cpu.write64(leaf, nx | small_physical | 7U);
  cpu.eip = data;
  fault(cpu, FaultCode::PageFault, 9, data);
  enable_nx(cpu);
  cpu.eip = data;
  fault(cpu, FaultCode::PageFault, 17, data);
  load_x86(cpu, data);
  step(cpu, "NX does not deny data reads");
  cpu.write64(leaf, small_physical | 7U);
  cpu.write64(pd1, nx | pt1 | 7U);
  cpu.eip = data;
  fault(cpu, FaultCode::PageFault, 17, data);
  cpu.write64(pd1, pt1 | 7U);
  cpu.eip = data;
  step(cpu, "execute mapped x86 code above 4 GiB");
}

void cached_pdpte_transitions() {
  Cpu cpu(high + 0x400000);
  cpu.use_windows_x64_profile();
  boot_protected32(cpu);
  set_up_tables(cpu);
  load_control(cpu, root, 0xd8);
  load_control(cpu, 0x20, 0xe0);
  cpu.write64(root + 24, nx | pd0 | 1U);
  cpu.regs[Cpu::EAX] = pg_wp_pe;
  emit(cpu, code, {0x0f, 0x22, 0xc0});
  cpu.eip = code;
  fault(cpu, FaultCode::ProtectionFault, 0);
  expect((cpu.cr0 & (1U << 31)) == 0, "invalid PDPTE committed CR0.PG");
  cpu.write64(root + 24, 0);
  load_control(cpu, pg_wp_pe, 0xc0);

  cpu.write32(small_physical, 0xdeadf00d);
  cpu.write64(alternate_pd, 0x87); // Alternate low physical mapping.
  cpu.write32(data & 0x1fffffU, 0xa1b2c3d4);
  cpu.write64(root + 8, alternate_pd | 1U);
  load_x86(cpu, data);
  step(cpu, "modified table memory does not reload the architectural PDPTE");
  expect(cpu.regs[Cpu::EAX] == 0xdeadf00d, "PDPTE was fetched during a page walk");

  cpu.write64(root + 24, pd0 | 3U);
  cpu.regs[Cpu::EAX] = root | 0xfU;
  emit(cpu, code, {0x0f, 0x22, 0xd8});
  cpu.eip = code;
  fault(cpu, FaultCode::ProtectionFault, 0);
  expect(cpu.cr3 == root, "invalid PDPTE committed CR3");
  load_x86(cpu, data);
  step(cpu, "bad CR3 load leaves all old PDPTEs");
  expect(cpu.regs[Cpu::EAX] == 0xdeadf00d, "PDPTE registers partially reloaded");

  cpu.write64(root + 24, 0);
  load_control(cpu, 0xa0, 0xe0); // PGE change reloads without a MOV CR3.
  load_x86(cpu, data);
  step(cpu, "CR4.PGE change reloads PDPTEs");
  expect(cpu.regs[Cpu::EAX] == 0xa1b2c3d4, "CR4 did not reload PDPTEs");
  cpu.write64(root + 8, pd1 | 1U);
  load_control(cpu, pg_wp_pe | (1U << 30), 0xc0); // CD change reloads.
  load_x86(cpu, data);
  step(cpu, "CR0.CD change reloads PDPTEs");
  expect(cpu.regs[Cpu::EAX] == 0xdeadf00d, "CR0 did not reload PDPTEs");
  cpu.write64(root + 8, alternate_pd | 1U);
  load_control(cpu, root | 0x1fU, 0xd8); // Same root reloads even with low control bits set.
  load_x86(cpu, data);
  step(cpu, "MOV CR3 reloads PDPTEs");
  expect(cpu.regs[Cpu::EAX] == 0xa1b2c3d4, "CR3 did not reload PDPTEs");

  cpu.write32(root & 0xfffff000U, 0x83); // Ordinary 4-MiB identity mapping.
  load_control(cpu, 0x10, 0xe0); // Switch back to non-PAE paging with CR0.PG still set.
  load_x86(cpu, data & 0x1fffffU);
  step(cpu, "ordinary legacy identity lookup");
  expect(cpu.regs[Cpu::EAX] == 0xa1b2c3d4, "switch to ordinary legacy paging lost identity mapping");
  cpu.write64(root + 8, pd1 | 1U);
  load_control(cpu, 0x20, 0xe0);
  load_x86(cpu, data);
  step(cpu, "enabling CR4.PAE under CR0.PG reloads PDPTEs");
  expect(cpu.regs[Cpu::EAX] == 0xdeadf00d, "CR4.PAE transition did not take the new PAE root");
}

void user_permissions() {
  Cpu cpu(high + 0x400000);
  cpu.use_windows_x64_profile();
  boot_protected32(cpu);
  set_up_tables(cpu);
  load_control(cpu, root, 0xd8);
  load_control(cpu, 0x20, 0xe0);
  load_control(cpu, pg_wp_pe, 0xc0);
  cpu.write64(pd1, pt1 | 3U); // Supervisor PDE controls the whole subtree.
  emit(cpu, code, {0x6a, 0x23, 0x68, 0, 0x10, 0x01, 0, 0x9c, 0x6a, 0x1b,
                   0x68, 0, 0x40, 0, 0, 0xcf});
  emit(cpu, 0x4000, {0x66, 0xb8, 0x23, 0, 0x8e, 0xd8});
  cpu.eip = code;
  for (int i = 0; i < 8; ++i) step(cpu, "enter ring 3 and load data segment");
  expect(cpu.cpl() == 3, "fixture is not CPL3");
  load_x86(cpu, data);
  fault(cpu, FaultCode::PageFault, 5, data);
  cpu.write64(pd1, pt1 | 7U);
  cpu.write64(leaf, small_physical | 5U);
  load_x86(cpu, data);
  step(cpu, "ring 3 may read the user leaf");
  store_x86(cpu, data, 0xabcdef01);
  fault(cpu, FaultCode::PageFault, 7, data);
}

void generic_profile_unchanged() {
  Cpu cpu(2U << 20);
  boot_protected32(cpu);
  load_control(cpu, 0x5000, 0xd8);
  load_control(cpu, 0x20, 0xe0);
  cpu.regs[Cpu::EAX] = pg_wp_pe;
  emit(cpu, code, {0x0f, 0x22, 0xc0});
  cpu.eip = code;
  fault(cpu, FaultCode::UnsupportedState, 0);
  expect((cpu.cr0 & (1U << 31)) == 0, "generic profile unexpectedly enabled legacy PAE");
}
}

int main() {
  try {
    physical_reach_and_faults();
    cached_pdpte_transitions();
    user_permissions();
    generic_profile_unchanged();
    std::cout << "PAE_PASS pages=4KiB,2MiB above_4GiB=1 ad=1 nxe=1 wp=1 user=1 "
                 "pdpte_reload=CR0,CR3,CR4 reserved_bits=1 inspect=1\n";
  } catch (const std::exception& error) {
    std::cerr << "PAE_FAIL " << error.what() << '\n';
    return 1;
  }
}
