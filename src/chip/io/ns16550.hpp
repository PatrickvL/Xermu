#pragma once
// 16550 UART (the Xbox machine maps it at COM1, I/O 0x3F8-0x3FF): the serial port of the LPC SuperIO
// on debug kits and on LPC debug/mod boards of retail consoles.  A guest
// kernel or BIOS uses it for debug output; a retail console without one
// reads 0xFF from these ports.
//
// Transmit only: what the guest writes to THR goes to `sink` (when unset,
// to the log, xlog info, a line at a time), and the transmitter is always
// empty.  Nothing is ever received.
// The divisor latch, line/modem control and scratch registers read back
// what was written, which is how software detects the chip.
#include <cstdint>
#include <string>
#include "chip/chip_link.hpp"
#include "cpu/log.hpp"

namespace chip {
inline namespace io {


struct Ns16550 {
    static constexpr ChipInfo INFO = {"16550A", "National Semiconductor", "16550A UART"};
    // Registers (offset from the base).
    static constexpr uint8_t THR = 0, IER = 1, IIR_FCR = 2, LCR = 3, MCR = 4, LSR = 5, MSR = 6, SCR = 7;
    static constexpr uint8_t LCR_DLAB = 0x80;
    static constexpr uint8_t LSR_THRE = 0x20, LSR_TEMT = 0x40;
    static constexpr uint8_t IIR_NO_INTERRUPT = 0x01, IIR_FIFO_ENABLED = 0xC0;

    uint8_t ier = 0, fcr = 0, lcr = 0, mcr = 0, scr = 0;
    uint8_t dll = 0x0C, dlm = 0;   // 9600 baud after reset
    void (*sink)(char c, void* user) = nullptr;
    void* sink_user = nullptr;
    std::string line;              // unsent output without a sink

    uint8_t read(uint8_t reg) const {
        switch (reg) {
        case THR: return (lcr & LCR_DLAB) ? dll : 0;    // RBR: nothing received
        case IER: return (lcr & LCR_DLAB) ? dlm : ier;
        case IIR_FCR: return IIR_NO_INTERRUPT | ((fcr & 1) ? IIR_FIFO_ENABLED : 0);
        case LCR: return lcr;
        case MCR: return mcr;
        case LSR: return LSR_THRE | LSR_TEMT;
        case MSR: return 0xB0;                          // CTS, DSR, DCD
        default: return scr;
        }
    }

    void write(uint8_t reg, uint8_t v) {
        switch (reg) {
        case THR:
            if (lcr & LCR_DLAB) dll = v;
            else if (sink) sink((char)v, sink_user);
            else if (v == '\n') { xlog::print(xlog::Level::info, "[uart] %s\n", line.c_str()); line.clear(); }
            else if (v != '\r' && line.size() < 4096) line += char(v);
            break;
        case IER: if (lcr & LCR_DLAB) dlm = v; else ier = v & 0x0F; break;
        case IIR_FCR: fcr = v; break;
        case LCR: lcr = v; break;
        case MCR: mcr = v & 0x1F; break;
        case SCR: scr = v; break;
        default: break;
        }
    }
};

// Save states: the registers (a line of output not yet sent is the host's).
template<class Ar> void state(Ar& ar, Ns16550& u) { ar(u.ier, u.fcr, u.lcr, u.mcr, u.scr, u.dll, u.dlm); }

inline uint32_t uart_io_read(uint16_t port, unsigned, void* user) {
    return static_cast<Ns16550*>(user)->read((uint8_t)(port & 7));
}

inline void uart_io_write(uint16_t port, uint32_t val, unsigned, void* user) {
    static_cast<Ns16550*>(user)->write((uint8_t)(port & 7), (uint8_t)val);
}

} // namespace io
} // namespace chip
