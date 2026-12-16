#pragma once
// ---------------------------------------------------------------------------
// mcpx_boot.hpp — what the MCPX's hidden boot ROM does, in host code.
//
// At reset the MCPX ROM (512 bytes at 0xFFFFFE00) puts the CPU in 32-bit
// flat protected mode and runs the flash's X-code program: 9-byte
// instructions (opcode, two 32-bit operands) from 0xFF000080 that poke
// memory, PCI configuration space and I/O ports to bring up the chipset.
// After the end code an MCPX 1.0 decrypts the 2BL with its RC4 key and
// jumps into it; when the check fails it hides its ROM, and execution runs
// on from the flash at the top of the address space.
//
// This models the X-code interpreter and those exits without any of the
// ROM's code or data:
//   - X-codes run against the machine's own devices (PCI 0xCF8/0xCFC,
//     SMBus, LPC I/O, memory and MMIO), so their effects are the devices'
//     own;
//   - when no 2BL key decrypts the flash's 2BL (an open BIOS such as
//     Cromwell), the ROM-hide exit
//     continues at physical address 0: Cromwell's X-codes poke a jump to
//     its entry there for that path (its "overflow trick").  Execution goes
//     to 0 directly instead of through the bytes at the top of the flash.
//
// Facts: the X-code opcode semantics from xboxdevwiki's Boot Process page
// (interpreter pseudocode) and the X-code assembler macros in Cromwell's
// boot_rom/Xcodes.h (GPL-2, read for facts only).
//
// NV2A BAR0: the X-codes move the GPU's registers to 0x0F000000 for a
// while.  Here only the interpreter follows that BAR (accesses inside the
// window the guest programmed go to the NV2A's fixed mapping); guest code
// does not see a relocated BAR yet (planned: BAR relocation in the address
// map, which the CPU's fast memory paths must honour).
// ---------------------------------------------------------------------------
#include "xbox_system.hpp"

#include <cstdint>
#include <cstring>

namespace systems::inline microsoft::xbox {

namespace xcode {
static constexpr uint32_t START     = 0xFF000080u;   // first X-code (flash offset 0x80)
static constexpr uint8_t  PEEK      = 0x02;   // acc = mem32[op1 & 0x0FFFFFFF]
static constexpr uint8_t  POKE      = 0x03;   // mem32[op1] = op2
static constexpr uint8_t  PCI_OUT   = 0x04;   // PCI config write: op1 -> 0xCF8, op2 -> 0xCFC
static constexpr uint8_t  PCI_IN    = 0x05;   // acc = PCI config read at op1
static constexpr uint8_t  AND_OR    = 0x06;   // acc = (acc & op1) | op2
static constexpr uint8_t  CHAIN     = 0x07;   // run opcode op1 with op1 = op2, op2 = acc
static constexpr uint8_t  JNE       = 0x08;   // if acc != op1: pc += op2 (from the next code)
static constexpr uint8_t  JMP       = 0x09;   // pc += op2 (from the next code)
static constexpr uint8_t  AND_OR_S  = 0x10;   // scratch = (scratch & op1) | op2; acc = scratch
static constexpr uint8_t  IO_OUT    = 0x11;   // outb(port op1, value op2)
static constexpr uint8_t  IO_IN     = 0x12;   // acc = inb(port op1)
static constexpr uint8_t  END       = 0xEE;
static constexpr uint32_t ROM_CTL   = 0x80000880u;   // LPC bridge register: bit 1 hides the MCPX ROM
                                                     // (an X-code write has bit 1 cleared)
} // namespace xcode

struct XcodeResult {
    bool     ended   = false;   // reached the end code
    uint32_t steps   = 0;       // X-codes executed
    uint32_t pc      = 0;       // address of the last X-code fetched
    uint32_t acc     = 0;
};

// Bus: uint32_t mem_read32(uint32_t pa); void mem_write32(uint32_t pa, uint32_t v);
//      uint8_t  code_read8(uint32_t pa);
//      uint32_t io_read(uint16_t port, unsigned size); void io_write(uint16_t port, uint32_t v, unsigned size)
template <typename Bus>
inline XcodeResult run_xcodes(Bus& bus, uint32_t start = xcode::START, uint32_t max_steps = 1u << 22) {
    XcodeResult r;
    uint32_t pc = start, acc = 0, scratch = 0;
    auto rd32 = [&](uint32_t a) {
        return uint32_t(bus.code_read8(a)) | uint32_t(bus.code_read8(a + 1)) << 8 |
               uint32_t(bus.code_read8(a + 2)) << 16 | uint32_t(bus.code_read8(a + 3)) << 24;
    };
    while (r.steps < max_steps) {
        r.pc = pc;
        uint8_t op = bus.code_read8(pc);
        uint32_t op1 = rd32(pc + 1), op2 = rd32(pc + 5);
        pc += 9;
        ++r.steps;
        if (op == xcode::CHAIN) {
            op = uint8_t(op1);
            op1 = op2;
            op2 = acc;
        }
        switch (op) {
        case xcode::PEEK:     acc = bus.mem_read32(op1 & 0x0FFFFFFFu); break;
        case xcode::POKE:     bus.mem_write32(op1, op2); break;
        case xcode::PCI_OUT:
            if (op1 == xcode::ROM_CTL) op2 &= ~2u;
            bus.io_write(0xCF8, op1, 4);
            bus.io_write(0xCFC, op2, 4);
            break;
        case xcode::PCI_IN:
            bus.io_write(0xCF8, op1, 4);
            acc = bus.io_read(0xCFC, 4);
            break;
        case xcode::AND_OR:   acc = (acc & op1) | op2; break;
        case xcode::JNE:      if (acc != op1) pc += op2; break;
        case xcode::JMP:      pc += op2; break;
        case xcode::AND_OR_S: scratch = (scratch & op1) | op2; acc = scratch; break;
        case xcode::IO_OUT:   bus.io_write(uint16_t(op1), uint8_t(op2), 1); break;
        case xcode::IO_IN:    acc = bus.io_read(uint16_t(op1), 1) & 0xFF; break;
        case xcode::END:      r.ended = true; r.acc = acc; return r;
        default:              break;   // unknown codes are skipped
        }
    }
    r.acc = acc;
    return r;
}

// The X-codes' view of the machine: RAM, MMIO, the flash and I/O ports.
struct MachineXcodeBus {
    Executor&     exec;
    XboxHardware& hw;

    // Interpreter-only NV2A BAR0 routing (see the header comment).
    uint32_t route(uint32_t pa) const {
        uint32_t bar;
        memcpy(&bar, hw.pci.config[1][0][0] + pci_cfg::BAR0, 4);
        bar &= ~0xFu;
        if (bar && bar != NV2A_BASE && pa - bar < NV2A_SIZE) return NV2A_BASE + (pa - bar);
        return pa;
    }
    uint32_t mem_read32(uint32_t pa) {
        pa = route(pa);
        if (pa < exec.ram_size && exec.ram_size - pa >= 4) {
            uint32_t v;
            memcpy(&v, exec.phys + pa, 4);
            return v;
        }
        return exec.ctx.mmio ? exec.ctx.mmio->read(pa, 4) : 0xFFFFFFFFu;
    }
    void mem_write32(uint32_t pa, uint32_t v) {
        pa = route(pa);
        if (pa < exec.ram_size && exec.ram_size - pa >= 4) { memcpy(exec.phys + pa, &v, 4); return; }
        if (exec.ctx.mmio) exec.ctx.mmio->write(pa, v, 4);
    }
    uint8_t code_read8(uint32_t pa) { return exec.ctx.mmio ? uint8_t(exec.ctx.mmio->read(pa, 1)) : 0xFF; }
    uint32_t io_read(uint16_t port, unsigned size) { return exec.io_read(port, size); }
    void io_write(uint16_t port, uint32_t v, unsigned size) { exec.io_write(port, v, size); }
};

// Boot an open BIOS (no 2BL key): run the X-codes, then take the ROM-hide
// exit to physical 0 in flat protected mode with interrupts off.  Returns
// the X-code result; *entry_eip is set when they ended.
inline XcodeResult mcpx_boot_open_bios(Executor& exec, XboxHardware& hw, uint32_t* entry_eip) {
    MachineXcodeBus bus{exec, hw};
    const XcodeResult r = run_xcodes(bus);
    if (!r.ended) return r;
    hw.mcpx_rom.loaded = false;   // the ROM is hidden
    exec.ctx.cr0 |= 1;              // protected mode, as the ROM left it
    exec.ctx.virtual_if = false;
    exec.ctx.eip = 0;
    if (entry_eip) *entry_eip = 0;
    return r;
}

} // namespace systems::xbox
