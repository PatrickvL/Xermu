#pragma once
// mcpx_smbus.hpp — the MCPX SMBus host controller (AMD-756 style
// registers at port & 0xF).
//
// A cycle runs on a write of CONTROL with the start bit: the device at the
// address register answers (the Bus policy: ack) or the cycle ends with a
// protocol error (status bit 2) instead of the done bit, as xemu's
// controller reports a NACK.  `empty_bus`: a controller with no devices
// behind it (every cycle a protocol error).
//
// The interrupt (`irq`) is raised at the end of a cycle only with the
// interrupt enable bit (GE_HCYC_EN) set in the control register: nboxkrnl's
// HAL sets it and waits for the interrupt, oxkrnl polls the status without
// it.
//
// Bus (the devices behind the controller; McpxSmbus derives from it):
//   bool ack(uint8_t addr) const    a device answers at the 7-bit address
//   int transact(SmbusCycle& c)     runs the cycle on it; a block read
//                                   fills c.block and returns its length,
//                                   a block write takes c.lo bytes from
//                                   c.block; anything else returns -1
#include "chip/chip_link.hpp"
#include <cstdint>

namespace chip {
inline namespace bus {
inline namespace smbus {


// ======================== SMBus Register Offsets ===========================
// Port-relative offsets (port & 0xF).

namespace mcpx_smbus {
static constexpr uint32_t STATUS  = 0x00;   // interrupt / completion status (W1C)
static constexpr uint32_t CONTROL = 0x02;   // transaction trigger
static constexpr uint32_t ADDRESS = 0x04;   // target device address + R/W bit
static constexpr uint32_t DATA    = 0x06;   // data byte
static constexpr uint32_t COMMAND = 0x08;   // SMBus command byte
static constexpr uint32_t FIFO    = 0x09;   // block transfer FIFO

// STATUS register bits
static constexpr uint8_t  STAT_PRERR = 0x04; // protocol error: no acknowledge (W1C)
static constexpr uint8_t  STAT_DONE = 0x10; // transaction complete (W1C)

// CONTROL register bits
static constexpr uint8_t  GE_SEND_RECV = 1;  // send / receive byte (no command)
static constexpr uint8_t  GE_RW_BYTE  = 2;   // byte protocol
static constexpr uint8_t  GE_RW_WORD  = 3;   // word protocol
static constexpr uint8_t  GE_RW_BLOCK = 5;   // block protocol
static constexpr uint8_t  GE_HOST_STC = 0x08; // start cycle
static constexpr uint8_t  GE_HCYC_EN  = 0x10; // interrupt enable
static constexpr uint8_t  PROTO_MASK  = 0x07; // low 3 bits = protocol
} // namespace mcpx_smbus

// A cycle as the devices see it: address, protocol (mcpx_smbus::GE_*),
// direction, command byte and the data registers.
struct SmbusCycle {
    uint8_t addr, proto, cmd;
    bool read;
    uint8_t& lo;
    uint8_t& hi;
    uint8_t* block;   // a block's bytes (up to 32); a block write's count is `lo`
};

template<class Bus>
struct McpxSmbus : Bus {
    static constexpr ChipInfo INFO = {"MCPX SMBus", "NVIDIA", "MCPX SMBus host controller"};
    static constexpr uint32_t REG_COUNT = 16;
    uint8_t regs[REG_COUNT] = {};

    // FIFO buffer for blocks: a block read's bytes, read out at fifo_pos;
    // a block write's, written in at fifo_in (Cromwell's WriteToSMBus,
    // drivers/pci/i2cio.c: the bytes to FIFO, the count to DATA, then the
    // cycle).
    uint8_t fifo[32] = {};
    int     fifo_pos = 0;
    int     fifo_len = 0;
    int     fifo_in = 0;

    // The interrupt at the end of a cycle.
    IrqLine irq;
    // A host controller with no devices behind it.
    bool empty_bus = false;

    static uint32_t io_read(uint16_t port, unsigned size, void* user) {
        auto* s = static_cast<McpxSmbus*>(user);
        uint32_t r = port & 0xF;
        if (r == mcpx_smbus::FIFO) {
            if (s->fifo_pos < s->fifo_len)
                return s->fifo[s->fifo_pos++];
            return 0;
        }
        if (r == mcpx_smbus::DATA && size == 2) return s->regs[r] | uint32_t(s->regs[r + 1]) << 8;   // word data
        return s->regs[r];
    }

    static void io_write(uint16_t port, uint32_t val, unsigned size, void* user) {
        auto* s = static_cast<McpxSmbus*>(user);
        uint32_t r = port & 0xF;
        switch (r) {
        case mcpx_smbus::STATUS:
            s->regs[r] &= ~(uint8_t)val;   // W1C
            // Lower IRQ when status is cleared.
            if (!(s->regs[r] & mcpx_smbus::STAT_DONE))
                s->irq.lower();
            return;
        case mcpx_smbus::CONTROL:
            // Only a write with the start bit runs a cycle (Linux's i2c-amd756
            // writes the cycle type first, then reads it back and adds the
            // start bit); the start bit itself does not stick.
            s->regs[r] = (uint8_t)(val & ~mcpx_smbus::GE_HOST_STC);
            if (val & mcpx_smbus::GE_HOST_STC) s->run_cycle(val);
            return;
        case mcpx_smbus::FIFO:
            if (s->fifo_in < 32) s->fifo[s->fifo_in++] = (uint8_t)val;
            return;
        default:
            s->regs[r] = (uint8_t)val;
            if (r == mcpx_smbus::DATA && size == 2) s->regs[r + 1] = (uint8_t)(val >> 8);   // word data
            return;
        }
    }

    void run_cycle(uint32_t control) {
        SmbusCycle c{uint8_t(regs[mcpx_smbus::ADDRESS] >> 1), uint8_t(control & mcpx_smbus::PROTO_MASK), regs[mcpx_smbus::COMMAND],
                     (regs[mcpx_smbus::ADDRESS] & 1) != 0, regs[mcpx_smbus::DATA], regs[mcpx_smbus::DATA + 1], fifo};
        const bool present = !empty_bus && this->ack(c.addr);
        regs[mcpx_smbus::STATUS] |= present ? mcpx_smbus::STAT_DONE : mcpx_smbus::STAT_PRERR;
        if (present) {
            const int n = this->transact(c);
            if (n >= 0) { fifo_pos = 0; fifo_len = n; }
        }
        fifo_in = 0;
        // The end-of-cycle interrupt, when enabled.
        if (control & mcpx_smbus::GE_HCYC_EN) irq.raise();
    }
};

// Save states: the host controller, then its devices (Bus's state()).
template<class Ar, class Bus> void state(Ar& ar, McpxSmbus<Bus>& s) {
    ar(s.regs, s.fifo, s.fifo_pos, s.fifo_len, s.fifo_in);
    state(ar, static_cast<Bus&>(s));
}

} // namespace smbus
} // namespace bus
} // namespace chip
