#pragma once
// Miscellaneous I/O ports — System Port B (0x61), debug console (0xE9),
// manufacturing test port (0x80), the legacy 8237 DMA controllers, System
// Control Port A (0x92) and open-bus ports.
#include <cstdint>
#include <string>
#include "cpu/log.hpp"
#include "chips.hpp"

namespace systems::inline microsoft::xbox {

// =========================== System Port B (0x61) ==========================
// Bits:
//   [0] Timer 2 gate      (R/W, PIT channel 2's GATE input)
//   [1] Speaker data       (R/W)
//   [4] Refresh toggle     (RO, flips at each DRAM refresh request)
//   [5] Timer 2 output     (RO, PIT channel 2's OUT)
//   [6] I/O channel check  (RO)
//   [7] Parity check       (RO)

struct MiscIoState {
    // Bit 4 follows guest time: a refresh request every 18 PIT input clocks
    // (15.09 us, the PC/AT refresh rate), not each read.
    static constexpr uint8_t REFRESH_TOGGLE = 0x10;
    static constexpr uint32_t REFRESH_CLOCKS = 18;

    uint8_t sysctl        = 0x00;  // bits 0-1 as written
    uint8_t post_code     = 0x00;  // last POST code written to 0x80
    PitState* pit         = nullptr;  // channel 2: gate (bit 0) and OUT (bit 5); the time base
};

// Save states: port 61's written bits and the last POST code (the refresh
// toggle and the PIT's OUT follow guest time and the PIT).
template<class Ar> void state(Ar& ar, MiscIoState& m) { ar(m.sysctl, m.post_code); }

inline uint32_t sysctl_read(uint16_t, unsigned, void* user) {
    auto* s = static_cast<MiscIoState*>(user);
    if (!s->pit) return s->sysctl & 0x03u;
    s->pit->catch_up();
    const bool refresh = (s->pit->counted / MiscIoState::REFRESH_CLOCKS) & 1;
    return (s->sysctl & 0x03u) | (refresh ? MiscIoState::REFRESH_TOGGLE : 0u) | (s->pit->out(2) ? 0x20u : 0u);
}

inline void sysctl_write(uint16_t, uint32_t val, unsigned, void* user) {
    auto* s = static_cast<MiscIoState*>(user);
    // Only bits 0-1 are writable (timer gate, speaker data).
    s->sysctl = (uint8_t)(val & 0x03);
    if (s->pit) { s->pit->catch_up(); s->pit->set_gate(2, val & 1); }
}

// =========================== Debug Console (0xE9) ==========================

inline uint32_t debug_console_read(uint16_t, unsigned, void*) {
    return 0xE9;  // Magic signature: port 0xE9 is present
}

// What the guest writes goes to the log (xlog info), a line at a time.
inline void debug_console_write(uint16_t, uint32_t val, unsigned, void*) {
    static thread_local std::string line;
    const char c = char(val & 0xFF);
    if (c == '\n') {
        xlog::print(xlog::Level::info, "[e9] %s\n", line.c_str());
        line.clear();
    } else if (c != '\r' && line.size() < 4096) {
        line += c;
    }
}

// =========================== POST Code (0x80) ==============================

inline uint32_t post_code_read(uint16_t, unsigned, void* user) {
    return static_cast<MiscIoState*>(user)->post_code;
}

inline void post_code_write(uint16_t, uint32_t val, unsigned, void* user) {
    static_cast<MiscIoState*>(user)->post_code = (uint8_t)(val & 0xFF);
}

// =========================== 8237 DMA controllers ==========================
// The two legacy DMA controllers of the LPC bridge: DMA1 at 0x00-0x0F
// (channels 0-3, byte ports) and DMA2 at 0xC0-0xDF (channels 4-7, a
// register every other port).  Nothing on the console requests DMA (no
// ISA/LPC DMA devices), so the registers keep what is written and no
// channel ever transfers (status reads 0).  Per the 8237A data sheet:
// address and count registers go through the byte-pointer flip-flop
// (low byte first) and read back the current values; master clear sets
// all mask bits and clears the command, status, request and flip-flop;
// the write-only registers (request, single mask, mode, clear) read as
// open bus (0xFF).  Cromwell programs both controllers at start-up.

struct Dma8237 {
    uint16_t base[4] = {}, count[4] = {};
    uint8_t  mode[4] = {};
    uint8_t  command = 0;
    uint8_t  mask = 0x0F;           // all channels masked at reset
    uint8_t  request = 0;
    bool     flipflop = false;      // false: next access is the low byte

    void master_clear() { command = 0; request = 0; mask = 0x0F; flipflop = false; }

    // reg 0-15 (the controller-relative register number).
    uint8_t read(unsigned reg) {
        if (reg < 8) {
            const unsigned ch = reg >> 1;
            const uint16_t v = (reg & 1) ? count[ch] : base[ch];
            const uint8_t b = flipflop ? uint8_t(v >> 8) : uint8_t(v);
            flipflop = !flipflop;
            return b;
        }
        if (reg == 8) return 0;         // status: no terminal counts, no requests
        if (reg == 13) return 0;        // temporary register (memory-to-memory only)
        return 0xFF;                    // write-only registers
    }
    void write(unsigned reg, uint8_t v) {
        if (reg < 8) {
            const unsigned ch = reg >> 1;
            uint16_t& r = (reg & 1) ? count[ch] : base[ch];
            r = flipflop ? uint16_t((r & 0x00FF) | (v << 8)) : uint16_t((r & 0xFF00) | v);
            flipflop = !flipflop;
            return;
        }
        switch (reg) {
        case 8:  command = v; break;
        case 9:  request = uint8_t((request & ~(1u << (v & 3))) | ((v >> 2 & 1) << (v & 3))); break;
        case 10: mask = uint8_t((mask & ~(1u << (v & 3))) | ((v >> 2 & 1) << (v & 3))); break;
        case 11: mode[v & 3] = v; break;
        case 12: flipflop = false; break;
        case 13: master_clear(); break;
        case 14: mask = 0; break;
        case 15: mask = uint8_t(v & 0x0F); break;
        }
    }
};

struct DmaState {
    Dma8237 dma1, dma2;
    uint8_t page[16] = {};          // page registers 0x80-0x8F (0x80 is the POST port)
};

// Save states: the two 8237s' registers and the page registers.
template<class Ar> void state(Ar& ar, Dma8237& d) { ar(d.base, d.count, d.mode, d.command, d.mask, d.request, d.flipflop); }
template<class Ar> void state(Ar& ar, DmaState& d) { ar(d.dma1, d.dma2, d.page); }

inline uint32_t dma1_read(uint16_t port, unsigned, void* user) {
    return static_cast<DmaState*>(user)->dma1.read(port & 0x0F);
}
inline void dma1_write(uint16_t port, uint32_t val, unsigned, void* user) {
    static_cast<DmaState*>(user)->dma1.write(port & 0x0F, uint8_t(val));
}
// DMA2: register n at 0xC0 + 2n; the odd ports in between are not decoded.
inline uint32_t dma2_read(uint16_t port, unsigned, void* user) {
    if (port & 1) return 0xFF;
    return static_cast<DmaState*>(user)->dma2.read((port - 0xC0u) >> 1);
}
inline void dma2_write(uint16_t port, uint32_t val, unsigned, void* user) {
    if (port & 1) return;
    static_cast<DmaState*>(user)->dma2.write((port - 0xC0u) >> 1, uint8_t(val));
}
inline uint32_t dma_page_read(uint16_t port, unsigned, void* user) {
    return static_cast<DmaState*>(user)->page[port & 0x0F];
}
inline void dma_page_write(uint16_t port, uint32_t val, unsigned, void* user) {
    static_cast<DmaState*>(user)->page[port & 0x0F] = uint8_t(val);
}

// =========================== System Control Port A (0x92) ==================
// Cromwell writes it at start-up.  Whether the MCPX acts on its fast A20 /
// fast reset bits is not known: the value is kept and read back, with the
// reset bit (0) reading 0, and nothing happens.
inline uint32_t port92_read(uint16_t, unsigned, void* user) {
    return *static_cast<uint8_t*>(user) & 0xFE;
}
inline void port92_write(uint16_t, uint32_t val, unsigned, void* user) {
    *static_cast<uint8_t*>(user) = uint8_t(val);
}

// =========================== Open bus ======================================
// Ports nothing decodes on a retail console but guests are known to probe
// (the debug kit's SuperIO configuration ports 0x2E/0x2F): reads float
// high, writes go nowhere, without the unhandled-port log.
inline uint32_t open_bus_read(uint16_t, unsigned size, void*) {
    return size >= 4 ? 0xFFFFFFFFu : size == 2 ? 0xFFFFu : 0xFFu;
}
inline void open_bus_write(uint16_t, uint32_t, unsigned, void*) {}

} // namespace systems::xbox
