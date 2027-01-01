#pragma once
// ACPI block of the MCPX (I/O base 0x8000): PM1a event and control
// registers, the PM timer, GPE0 and the GPIO registers.
//
//   0x8000-0x8001  PM1a_STS (W1C; bit 0 TMR_STS)
//   0x8002-0x8003  PM1a_EN
//   0x8004-0x8005  PM1a_CNT
//   0x8008-0x800B  PM_TMR (32-bit, 3.375 MHz)
//   0x8020-0x8021  GPE0_STS (W1C; bit 1 EXTSMI: the SMC's interrupt line;
//                  the guest kernel acknowledges it here: nboxkrnl
//                  HalpSciIsr, Xbox Linux xbox-extsmi.c)
//   0x8022-0x8023  GPE0_EN (bit 1 enables EXTSMI)
//   0x80C0-0x80D9  GPIO registers (stored; 0x80D6 is the aspect-ratio
//                  output in xemu).  0x80C0 bit 5 reads the TV encoder's
//                  field: it changes with every vblank.  D3D's vblank
//                  handler reads it for D3DDevice_GetDisplayFieldStatus
//                  (the field is the bit inverted), and XMV playback waits
//                  for an even field before it starts its clock (AMF
//                  Bowling 2004, Half-Life 2).  The level in progressive
//                  modes and which level is the even field are not known
//                  from hardware; xemu toggles the bit on every read.
//   the rest of 0x8000-0x80FF: kept and read back (little endian, any
//                  size), no function modelled.  The X-codes write 0x8049
//                  (0x08) and 0x8026 (0x01); Cromwell also writes 0x8028
//                  and 0x80B4.  What these registers do is not known.
// Layout: the ACPI specification's PM1 event block (status, then enable at
// half its length) and xemu's hw/xbox/acpi_xbox.c (GPE at 0x20, GPIO at
// 0xC0).
//
// Registers are decoded by offset in the 256-port block (port & 0xFF); the
// machine places the block (on the Xbox at 0x8000).  The SCI drives the
// IrqLine `sci`; the PM timer reads the machine's time through `Clock`.
//
// SCI: IRQ 12, level, while GPE0_STS & GPE0_EN is non-zero (the EXTSMI
// path: SMC event -> GPE0_STS bit 1 -> IRQ 12 until the kernel writes the
// bit back).  The kernel sets PM1a_CNT.SCI_EN, GPE0_EN EXTSMI and bit 0 of
// 0x8028 (the global SMI enable) at boot (nboxkrnl's HalpInitACPI, nxbx
// 02f84b5; oxkrnl does the same), and so does Xbox Linux for SCI_EN.  The
// SCI is still not gated by SCI_EN or 0x8028, and GPE0_EN still starts
// with EXTSMI enabled, so a kernel that does not write them still takes
// the interrupt.  The power-on values have not been measured on a console.  PM1 events (TMR_STS with TMR_EN) do not raise the SCI: the
// timer's overflow is only latched lazily.
#include "chip/chip_link.hpp"

#include <cstdint>

namespace chip {
inline namespace chipset {
inline namespace mcpx {


// Byte-wise access into a little-endian 16-bit register.
inline uint32_t acpi_reg16_read(uint16_t reg, uint16_t port, unsigned size) {
    const uint32_t v = (port & 1) ? uint32_t(reg >> 8) : reg;
    return size == 1 ? (v & 0xFF) : v;
}
inline void acpi_reg16_w1c(uint16_t& reg, uint16_t port, uint32_t val, unsigned size) {
    uint16_t mask = (port & 1) ? uint16_t((val & 0xFF) << 8) : uint16_t(size == 1 ? (val & 0xFF) : val);
    reg = uint16_t(reg & ~mask);
}
inline void acpi_reg16_write(uint16_t& reg, uint16_t port, uint32_t val, unsigned size) {
    if (port & 1)       reg = uint16_t((reg & 0x00FF) | ((val & 0xFF) << 8));
    else if (size == 1) reg = uint16_t((reg & 0xFF00) | (val & 0xFF));
    else                reg = uint16_t(val);
}

template<class Clock>
struct McpxAcpi {
    static constexpr ChipInfo INFO = {"MCPX ACPI", "NVIDIA", "MCPX ACPI block"};
    // PM Timer: 32-bit free-running counter (not 24-bit as on a PC) at
    // 3,375,000 Hz, not the PC's 3,579,545: the Xbox kernel's
    // KeQueryPerformanceFrequency returns 3,375,000 and counts this timer
    // (xemu: PM_TIMER_FREQUENCY under XBOX).
    static constexpr uint64_t PM_TIMER_HZ = 3'375'000;
    static constexpr uint16_t TMR_STS = 0x0001;

    Clock clock;                // the machine's time (read lazily)

    uint16_t pm1a_sts    = 0;   // PM1a_STS (W1C)
    uint16_t pm1a_en     = 0;
    uint16_t pm1a_cnt    = 0;
    static constexpr uint16_t GPE0_EXTSMI = 0x0002;

    uint16_t gpe0_sts    = 0;   // GPE0_STS (W1C)
    uint16_t gpe0_en     = GPE0_EXTSMI;
    IrqLine  sci;               // the SCI's interrupt line
    bool     sci_level   = false;
    uint8_t  gpio[26]    = {};
    static constexpr uint8_t GPIO_FIELD = 0x20;   // 0xC0 bit 5: the encoder's field
    const uint64_t* vblank_count = nullptr;       // the NV2A's vblanks (the field's source)
    uint8_t  other[256]  = {};  // the unmodelled registers, by offset
    uint32_t tmr_msb_seen = 0;  // the timer's bit 31 when TMR_STS was last brought up to date

    // Read by the CPU: to the machine's step (the timer runs at 3.375 MHz).
    uint32_t pm_timer() const { return clock ? uint32_t(clock.cycles(PM_TIMER_HZ)) : 0; }

    // The SCI line follows the enabled GPE0 status bits.
    void update_sci() {
        const bool level = (gpe0_sts & gpe0_en) != 0;
        if (level == sci_level) return;
        sci_level = level;
        sci.set(level);
    }
    // The SMC's EXTSMI# pulse: latched in GPE0_STS.
    void extsmi() { gpe0_sts |= GPE0_EXTSMI; update_sci(); }

    // TMR_STS: set when the timer's most significant bit (bit 31 with the
    // 32-bit timer) changes.
    void update_tmr_sts() {
        const uint32_t msb = pm_timer() >> 31;
        if (msb != tmr_msb_seen) { tmr_msb_seen = msb; pm1a_sts |= TMR_STS; }
    }

    // ---- port handlers (registers at port & 0xFF) ------------------------
    static uint32_t pm1a_read(uint16_t port, unsigned size, void* user) {
        auto* s = static_cast<McpxAcpi*>(user);
        switch (port & 0xFE) {
        case 0x00: s->update_tmr_sts(); return acpi_reg16_read(s->pm1a_sts, port, size);
        case 0x02: return acpi_reg16_read(s->pm1a_en, port, size);
        case 0x04: return acpi_reg16_read(s->pm1a_cnt, port, size);
        default:   return 0;
        }
    }
    static void pm1a_write(uint16_t port, uint32_t val, unsigned size, void* user) {
        auto* s = static_cast<McpxAcpi*>(user);
        switch (port & 0xFE) {
        case 0x00: s->update_tmr_sts(); acpi_reg16_w1c(s->pm1a_sts, port, val, size); break;
        case 0x02: acpi_reg16_write(s->pm1a_en, port, val, size); break;
        case 0x04: acpi_reg16_write(s->pm1a_cnt, port, val, size); break;
        }
    }

    static uint32_t pmtmr_read(uint16_t port, unsigned size, void* user) {
        const uint32_t v = static_cast<McpxAcpi*>(user)->pm_timer() >> ((port & 3) * 8);
        return size >= 4 ? v : size == 2 ? (v & 0xFFFF) : (v & 0xFF);
    }

    static uint32_t gpe0_read(uint16_t port, unsigned size, void* user) {
        auto* s = static_cast<McpxAcpi*>(user);
        return acpi_reg16_read((port & 0xFE) == 0x20 ? s->gpe0_sts : s->gpe0_en, port, size);
    }
    static void gpe0_write(uint16_t port, uint32_t val, unsigned size, void* user) {
        auto* s = static_cast<McpxAcpi*>(user);
        if ((port & 0xFE) == 0x20) acpi_reg16_w1c(s->gpe0_sts, port, val, size);
        else                       acpi_reg16_write(s->gpe0_en, port, val, size);
        s->update_sci();
    }

    static uint32_t gpio_read(uint16_t port, unsigned /*size*/, void* user) {
        const unsigned i = (port & 0xFFu) - 0xC0u;
        const auto* s = static_cast<const McpxAcpi*>(user);
        if (i == 0 && s->vblank_count)
            return (s->gpio[0] & ~GPIO_FIELD) | ((*s->vblank_count & 1) ? GPIO_FIELD : 0);
        return i < 26 ? s->gpio[i] : 0;
    }
    static void gpio_write(uint16_t port, uint32_t val, unsigned /*size*/, void* user) {
        const unsigned i = (port & 0xFFu) - 0xC0u;
        if (i < 26) static_cast<McpxAcpi*>(user)->gpio[i] = uint8_t(val);
    }

    // The unmodelled registers of the block (see the layout above).
    static uint32_t other_read(uint16_t port, unsigned size, void* user) {
        auto* s = static_cast<McpxAcpi*>(user);
        uint32_t v = 0;
        for (unsigned i = 0; i < size && i < 4; ++i) v |= uint32_t(s->other[(port + i) & 0xFF]) << (8 * i);
        return v;
    }
    static void other_write(uint16_t port, uint32_t val, unsigned size, void* user) {
        auto* s = static_cast<McpxAcpi*>(user);
        for (unsigned i = 0; i < size && i < 4; ++i) s->other[(port + i) & 0xFF] = uint8_t(val >> (8 * i));
    }
};

// Save states: the registers (the PM timer is the machine's clock).
template<class Ar, class Clock> void state(Ar& ar, McpxAcpi<Clock>& a) {
    ar(a.pm1a_sts, a.pm1a_en, a.pm1a_cnt, a.gpe0_sts, a.gpe0_en, a.sci_level, a.gpio, a.other, a.tmr_msb_seen);
}

} // namespace mcpx
} // namespace chipset
} // namespace chip
