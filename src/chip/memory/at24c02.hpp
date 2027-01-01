#pragma once
// at24c02.hpp — a 24C02-class serial EEPROM: 256 bytes behind an SMBus /
// I2C slave address.  A byte read returns the byte at the address; a word
// read is a sequential read of two bytes (the address wraps at 256).  A
// word write is a two-byte page write (the address wraps within the 8-byte
// page, as the smallest 24C02 page buffer); either write starts the
// internal write cycle.
#include "chip/chip_link.hpp"
#include <cstdint>

namespace chip {
inline namespace memory {


struct At24c02 {
    static constexpr ChipInfo INFO = {"24C02", "", "24C02-class serial EEPROM (256 bytes)"};
    static constexpr uint32_t SIZE = 256;
    // The internal write cycle (24C02 parts: Microchip 24LC02B TWC and ST
    // M24C02-R tW, 5 ms maximum each; Microchip gives 3 ms typical): after
    // a write the chip does not acknowledge its address until the cycle
    // ends (acknowledge polling).  Which part a console has and its actual
    // time are not known; the model takes the 5 ms maximum.  The machine's
    // clock (`clock`, `clock_hz` ticks a second); without a clock writes
    // complete at once.
    static constexpr uint64_t WRITE_MS = 5;

    uint8_t data[SIZE] = {};
    const uint64_t* clock = nullptr;
    uint64_t clock_hz = 0;
    uint64_t busy_until = 0;

    bool busy() const { return clock && *clock < busy_until; }
    void start_write() { if (clock) busy_until = *clock + clock_hz * WRITE_MS / 1000; }

    void write(uint8_t a, uint8_t v) { data[a] = v; start_write(); }
    void write_word(uint8_t a, uint8_t lo, uint8_t hi) {
        data[a] = lo;
        data[(a & ~7) | ((a + 1) & 7)] = hi;
        start_write();
    }
    void read_block(uint8_t a, uint8_t* out, int n) const {
        for (int i = 0; i < n; ++i) out[i] = (a + i < int(SIZE)) ? data[a + i] : 0;
    }
};

template<class Ar> void state(Ar& ar, At24c02& e) { ar(e.data, e.busy_until); }

} // namespace memory
} // namespace chip
