#pragma once
// Xbox ACPI — PM Timer, PM1a status/control, GPE0 registers.
//
// The Xbox MCPX southbridge exposes standard ACPI registers at I/O base 0x8000.
// Key ports:
//   0x8000-0x8001  PM1a_STS / PM1a_EN (event status/enable)
//   0x8004-0x8005  PM1a_CNT (control)
//   0x8008-0x800B  PM_TMR (32-bit 3.375 MHz counter)
//   0x80C0         GPE0_STS (general-purpose event status, W1C)
//   0x80C1         GPE0_EN  (general-purpose event enable)
//
// Reference: xemu hw/xbox/acpi_xbox.c, ACPI spec (PM Timer).
#include "device_events.hpp"

#include <cstdint>

namespace xbox {

struct AcpiState {
    // PM Timer: 32-bit free-running counter (not 24-bit as on a PC) at
    // 3,375,000 Hz, not the PC's 3,579,545: the Xbox kernel's
    // KeQueryPerformanceFrequency returns 3,375,000 and counts this timer
    // (xemu: PM_TIMER_FREQUENCY under XBOX).
    static constexpr uint64_t PM_TIMER_HZ = 3'375'000;
    uint32_t pmtmr       = 0;

    // PM1a event registers (16-bit each)
    uint16_t pm1a_sts    = 0;   // PM1a_STS: event status (W1C)
    uint16_t pm1a_en     = 0;   // PM1a_EN: event enable
    uint16_t pm1a_cnt    = 0;   // PM1a_CNT: control (SCI_EN, etc.)

    // GPE0 registers (8-bit each)
    uint8_t  gpe0_sts    = 0;   // GPE0_STS: W1C status
    uint8_t  gpe0_en     = 0;   // GPE0_EN: enable

    // The PM timer at device time `t` (the device clock drives it, so it is
    // deterministic and keeps time with the PIT, KeTickCount and the rest).
    void set_time(DeviceTime t) { pmtmr = uint32_t(device_time_cycles(t, PM_TIMER_HZ)); }
};

// I/O port callbacks — user pointer is AcpiState*.

inline uint32_t acpi_pm1a_read(uint16_t port, unsigned /*size*/, void* user) {
    auto* s = static_cast<AcpiState*>(user);
    switch (port) {
    case 0x8000: return s->pm1a_sts;
    case 0x8001: return s->pm1a_en;
    default:     return 0;
    }
}
inline void acpi_pm1a_write(uint16_t port, uint32_t val, unsigned /*size*/, void* user) {
    auto* s = static_cast<AcpiState*>(user);
    switch (port) {
    case 0x8000: s->pm1a_sts &= ~(uint16_t)val; break;  // W1C
    case 0x8001: s->pm1a_en = (uint16_t)val;     break;
    }
}

inline uint32_t acpi_pmtmr_read(uint16_t, unsigned /*size*/, void* user) {
    return static_cast<AcpiState*>(user)->pmtmr;
}

inline uint32_t acpi_gpe0_read(uint16_t port, unsigned /*size*/, void* user) {
    auto* s = static_cast<AcpiState*>(user);
    return (port == 0x80C0) ? s->gpe0_sts : s->gpe0_en;
}
inline void acpi_gpe0_write(uint16_t port, uint32_t val, unsigned /*size*/, void* user) {
    auto* s = static_cast<AcpiState*>(user);
    if (port == 0x80C0) s->gpe0_sts &= ~(uint8_t)val;  // W1C
    else                s->gpe0_en   = (uint8_t)val;
}

} // namespace xbox
