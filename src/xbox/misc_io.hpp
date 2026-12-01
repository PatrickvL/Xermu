#pragma once
// Miscellaneous I/O ports — System Port B (0x61), debug console (0xE9),
// and manufacturing test port (0x80).
#include <cstdint>
#include <string>
#include "cpu/log.hpp"
#include "pit.hpp"

namespace xbox {

// =========================== System Port B (0x61) ==========================
// Bits:
//   [0] Timer 2 gate      (R/W, PIT channel 2's GATE input)
//   [1] Speaker data       (R/W)
//   [4] Refresh toggle     (RO, toggles)
//   [5] Timer 2 output     (RO, PIT channel 2's OUT)
//   [6] I/O channel check  (RO)
//   [7] Parity check       (RO)

struct MiscIoState {
    static constexpr uint8_t REFRESH_TOGGLE = 0x10; // bit 4: refresh toggle

    uint8_t sysctl        = 0x00;  // bits 0-1 as written, bit 4 the refresh toggle
    uint8_t post_code     = 0x00;  // last POST code written to 0x80
    uint32_t sysctl_reads = 0;     // count reads for toggle
    PitState* pit         = nullptr;  // channel 2: gate (bit 0) and OUT (bit 5)
};

inline uint32_t sysctl_read(uint16_t, unsigned, void* user) {
    auto* s = static_cast<MiscIoState*>(user);
    // Toggle refresh bit (bit 4) on each read, mimicking hardware behavior.
    s->sysctl ^= MiscIoState::REFRESH_TOGGLE;
    s->sysctl_reads++;
    const bool out2 = s->pit && s->pit->out(2);
    return (s->sysctl & 0x13u) | (out2 ? 0x20u : 0u);
}

inline void sysctl_write(uint16_t, uint32_t val, unsigned, void* user) {
    auto* s = static_cast<MiscIoState*>(user);
    // Only bits 0-1 are writable (timer gate, speaker data).
    s->sysctl = (s->sysctl & 0xFC) | (uint8_t)(val & 0x03);
    if (s->pit) s->pit->set_gate(2, val & 1);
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

} // namespace xbox
