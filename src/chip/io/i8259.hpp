#pragma once
// Dual 8259A PIC: master (0x20-0x21), slave (0xA0-0xA1), with the
// edge/level control registers (ELCR, 0x4D0/0x4D1) of the PC southbridges.
//
// Devices drive their input lines with raise_irq/lower_irq.  An
// edge-triggered line latches a request in IRR when raised (Xermu devices
// that pulse a line raise it again for each event); INTA clears it.  A
// level-triggered line (its ELCR bit set, or LTIM in ICW1) requests an
// interrupt for as long as it is held: INTA does not clear IRR, so a line
// still asserted when the ISR issues its EOI interrupts again, as on
// hardware.  Lowering a line withdraws its request in both modes.
//
// Priorities are fully nested: a request interrupts only when its line has
// a higher priority (lower number) than every line in service.  The master's
// IR2 is the slave's INT output.  ELCR masks: IRQ 0, 2, 8 and 13 are always
// edge triggered (xemu's PIIX masks, which also hold IRQ 1 to edge; the
// MCPX's kernel sets IRQ 1 to level: Emusyne hardware research, sy_pm).
//
// Other chips reach it only through IrqLine (chip_link.hpp): irq_line(n).
#include "chip/chip_link.hpp"
#include <cstdint>

namespace chip {
inline namespace io {


struct I8259 {
    uint8_t irr         = 0;
    uint8_t imr         = 0xFF;
    uint8_t isr         = 0;
    uint8_t level       = 0;     // input line levels
    uint8_t elcr        = 0;     // 1 = level triggered
    uint8_t elcr_mask   = 0xFF;  // ELCR bits that exist
    uint8_t vector_base = 0;
    uint8_t icw3        = 0;
    bool    icw4_needed = false;
    bool    auto_eoi    = false;
    bool    read_isr    = false;
    bool    ltim        = false; // ICW1 LTIM: every line level triggered
    int     init_step   = 0;
    bool    single_mode = false;

    uint8_t level_lines() const { return ltim ? 0xFF : elcr; }

    void raise(int line) { level |= uint8_t(1 << line); irr |= uint8_t(1 << line); }
    void lower(int line) { level &= uint8_t(~(1 << line)); irr &= uint8_t(~(1 << line)); }

    // The line that would interrupt now, or -1: the highest-priority
    // unmasked request above every line in service.
    int highest_pending() const {
        uint8_t req = irr & ~imr;
        for (int i = 0; i < 8; ++i) {
            if (isr & (1 << i)) return -1;   // in service at a higher or equal priority
            if (req & (1 << i)) return i;
        }
        return -1;
    }
    bool has_pending() const { return highest_pending() >= 0; }

    // INTA for `line`: in service (unless auto-EOI); an edge request is consumed.
    uint8_t ack_line(int line) {
        uint8_t bit = uint8_t(1 << line);
        if (!auto_eoi) isr |= bit;
        if (!(level_lines() & bit)) irr &= uint8_t(~bit);
        return uint8_t(vector_base + line);
    }
    // INTA: the vector of the pending line, IR7's if none (spurious).
    uint8_t ack() {
        int line = highest_pending();
        if (line < 0) return uint8_t(vector_base + 7);
        return ack_line(line);
    }

    void eoi() {
        for (int i = 0; i < 8; ++i)
            if (isr & (1 << i)) { isr &= uint8_t(~(1 << i)); return; }
    }
    void eoi_specific(int line) { isr &= uint8_t(~(1 << line)); }

    void write_elcr(uint8_t val) {
        elcr = val & elcr_mask;
        irr |= level & elcr;   // a held line now in level mode requests
    }

    void write(int port_off, uint8_t val) {
        if (port_off == 0) {
            if (val & 0x10) {
                // ICW1: edge-sense latches cleared; held level-triggered lines
                // still request.  IMR and ISR cleared.
                init_step   = 1;
                ltim        = (val & 0x08) != 0;
                irr         = level & level_lines();
                isr = 0; imr = 0;
                icw4_needed = (val & 0x01) != 0;
                single_mode = (val & 0x02) != 0;
                auto_eoi    = false;
                read_isr    = false;
                return;
            }
            if ((val & 0x18) == 0x00) {
                int cmd = (val >> 5) & 7;
                if (cmd == 1 || cmd == 5) eoi();
                else if (cmd == 3 || cmd == 7) eoi_specific(val & 7);
                return;
            }
            if ((val & 0x18) == 0x08) {
                if (val & 0x02) read_isr = (val & 0x01) != 0;
                return;
            }
            return;
        }
        if (init_step == 1) {
            vector_base = val & 0xF8;
            init_step = single_mode ? (icw4_needed ? 3 : 0) : 2;
            return;
        }
        if (init_step == 2) {
            icw3 = val;
            init_step = icw4_needed ? 3 : 0;
            return;
        }
        if (init_step == 3) {
            auto_eoi = (val & 0x02) != 0;
            init_step = 0;
            return;
        }
        imr = val;
    }

    uint8_t read(int port_off) const {
        if (port_off == 0) return read_isr ? isr : irr;
        return imr;
    }
};

// Save states (doc/design/save-states.md).
template<class Ar> void state(Ar& ar, I8259& p) {
    ar(p.irr, p.imr, p.isr, p.level, p.elcr, p.elcr_mask, p.vector_base, p.icw3, p.icw4_needed, p.auto_eoi,
       p.read_isr, p.ltim, p.init_step, p.single_mode);
}

struct PicPair {
    // On the Xbox a function of the MCPX, 8259A compatible.
    static constexpr ChipInfo INFO = {"8259A", "Intel", "8259A PIC pair"};
    I8259 master, slave;

    PicPair() {
        master.elcr_mask = 0xFA;
        slave.elcr_mask  = 0xDE;
    }

    // The master's IR2 follows the slave's INT output.
    void sync_cascade() {
        if (slave.has_pending()) { master.level |= 0x04; master.irr |= 0x04; }
        else                     { master.level &= uint8_t(~0x04); master.irr &= uint8_t(~0x04); }
    }

    void raise_irq(int irq) {
        if (irq < 8) master.raise(irq);
        else         slave.raise(irq - 8);
    }
    void lower_irq(int irq) {
        if (irq < 8) master.lower(irq);
        else         slave.lower(irq - 8);
    }

    // Input `irq` (0-15) as an interrupt line for another chip.
    static void set_irq(void* user, unsigned irq, bool level) {
        auto* pic = static_cast<PicPair*>(user);
        if (level) pic->raise_irq(int(irq));
        else       pic->lower_irq(int(irq));
    }
    IrqLine irq_line(unsigned irq) { return {set_irq, this, irq}; }

    // Per dispatch (Executor::irq_check): no unmasked request on either
    // chip is the common case, and then the slave has nothing pending, so the
    // cascade line drops (as sync_cascade would) and nothing interrupts.
    bool has_pending() {
        if (!(master.irr & ~master.imr) && !(slave.irr & ~slave.imr)) {
            master.level &= uint8_t(~0x04);
            master.irr   &= uint8_t(~0x04);
            return false;
        }
        sync_cascade();
        return master.has_pending();
    }

    uint8_t ack() {
        sync_cascade();
        int line = master.highest_pending();
        if (line != 2) return master.ack();
        master.ack_line(2);
        int sline = slave.highest_pending();
        if (sline < 0) return uint8_t(slave.vector_base + 7);   // spurious on the slave
        return slave.ack_line(sline);
    }

    uint8_t read_master(int port_off) {
        sync_cascade();
        return master.read(port_off);
    }
};

inline uint32_t pic_master_read(uint16_t port, unsigned /*size*/, void* user) {
    return static_cast<PicPair*>(user)->read_master(port & 1);
}
inline void pic_master_write(uint16_t port, uint32_t val, unsigned /*size*/, void* user) {
    static_cast<PicPair*>(user)->master.write(port & 1, (uint8_t)val);
}
inline uint32_t pic_slave_read(uint16_t port, unsigned /*size*/, void* user) {
    return static_cast<PicPair*>(user)->slave.read(port & 1);
}
inline void pic_slave_write(uint16_t port, uint32_t val, unsigned /*size*/, void* user) {
    static_cast<PicPair*>(user)->slave.write(port & 1, (uint8_t)val);
}

// ELCR: 0x4D0 the master's lines, 0x4D1 the slave's.
inline uint32_t elcr_io_read(uint16_t port, unsigned /*size*/, void* user) {
    auto* pic = static_cast<PicPair*>(user);
    return (port & 1) ? pic->slave.elcr : pic->master.elcr;
}
inline void elcr_io_write(uint16_t port, uint32_t val, unsigned /*size*/, void* user) {
    auto* pic = static_cast<PicPair*>(user);
    ((port & 1) ? pic->slave : pic->master).write_elcr((uint8_t)val);
}

inline bool pic_irq_check(void* user) {
    return static_cast<PicPair*>(user)->has_pending();
}
inline uint8_t pic_irq_ack(void* user) {
    return static_cast<PicPair*>(user)->ack();
}

template<class Ar> void state(Ar& ar, PicPair& p) { ar(p.master, p.slave); }

} // namespace io
} // namespace chip
