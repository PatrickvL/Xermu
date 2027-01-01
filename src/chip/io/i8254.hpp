#pragma once
// PIT 8254 — Programmable Interval Timer, 3 channels: channel 0's OUT
// requests IRQ 0, channel 2's gate and OUT sit on System Port B (0x61), as
// on a PC and in xemu.
//
// Each channel follows the 8254 data sheet clock by clock: a count written
// is loaded into the counting element (CE) on the next input clock; modes
// 0-5 (6 and 7 alias 2 and 3), binary and BCD counting, the gate's effect
// per mode, the count latch, the read-back command (count and status), and
// separate read and write byte flip-flops.  Where the data sheet leaves
// details open this follows a per-clock reference validated against a
// real 8253: a control word clears the CE; mode 3 loads even counts only,
// an odd count making the high half one clock longer (8254).
//
// Speed: advancing a channel by many clocks jumps to the clock before its
// next event (load, terminal count, OUT change) and steps that clock
// exactly, so the result equals clocking one at a time (test_pit8254
// checks this).  Channel 0 runs on every device tick (its OUT drives IRQ
// 0); channels 1 and 2 only when the guest touches them.
//
// Links (chip_link.hpp): OUT 0 drives `irq0`; `Clock` gives the machine's
// time in cycles of PIT_HZ for CPU accesses (the machine also drives
// advance_to on its own ticks).  Registers are offsets 0-3 from the base.
#include "chip/chip_link.hpp"
#include <cstdint>

namespace chip {
inline namespace io {


struct I8254Channel {
    enum class St : uint8_t {
        Idle,         // no count since the control word: the CE holds
        Load,         // the CE loads the count register on the next clock
        WaitTrigger,  // mode 1/5 after the count write, before a gate trigger
        Counting,
        GateHeld,     // mode 2/3 halted by gate low (a rising gate reloads)
    };

    // Programming (control word).
    uint8_t  mode_bits = 0;    // M2..M0 as written (status byte)
    uint8_t  mode      = 0;    // effective mode 0-5
    uint8_t  rw        = 1;    // 1 LSB, 2 MSB, 3 LSB then MSB
    bool     bcd       = false;

    uint16_t cr        = 0;    // count register (last count written)
    uint16_t ce        = 0;    // counting element
    uint16_t ol        = 0;    // output latch
    uint8_t  status    = 0;
    bool     ol_latched     = false;
    bool     status_latched = false;
    bool     null_count     = true;
    bool     write_msb      = false;  // write flip-flop: the next byte is the MSB
    bool     read_msb       = false;  // read flip-flop
    bool     loaded         = false;  // a count was written since the control word
    bool     strobe         = false;  // mode 4/5: a strobe is due for this load/trigger
    bool     load_out       = false;  // OUT on the load clock
    bool     out            = true;   // undefined at power-up; high: no edge
                                      // when the kernel sets up mode 2
    bool     gate           = true;
    St       st             = St::Idle;
    uint32_t rises          = 0;      // OUT rising edges (channel 0: IRQ 0)

    void set_out(bool v) {
        if (v && !out) ++rises;
        out = v;
    }

    // ---- counting -------------------------------------------------------
    static bool bcd_valid(uint16_t v) {
        return (v & 0x000F) <= 9 && (v & 0x00F0) <= 0x90 && (v & 0x0F00) <= 0x900 && (v & 0xF000) <= 0x9000;
    }
    static uint32_t bcd_to_bin(uint16_t v) {
        return (v & 0xF) + ((v >> 4) & 0xF) * 10 + ((v >> 8) & 0xF) * 100 + (v >> 12) * 1000;
    }
    static uint16_t bin_to_bcd(uint32_t v) {
        return uint16_t((v % 10) | ((v / 10 % 10) << 4) | ((v / 100 % 10) << 8) | ((v / 1000) << 12));
    }
    // One BCD decrement: a zero digit becomes 9 and borrows from the next.
    static uint16_t bcd_dec1(uint16_t v) {
        for (int shift = 0; shift < 16; shift += 4) {
            if ((v >> shift) & 0xF) return uint16_t(v - (1u << shift));
            v = uint16_t(v | (9u << shift));
        }
        return v;  // 0000 → 9999
    }
    // Count down n times.
    void dec(uint64_t n) {
        if (!bcd) { ce = uint16_t(ce - uint16_t(n)); return; }
        while (n && !bcd_valid(ce)) { ce = bcd_dec1(ce); --n; }   // invalid digits
        if (!n) return;
        const uint32_t v = bcd_to_bin(ce);
        ce = bin_to_bcd(uint32_t((v + 10000 - n % 10000) % 10000));
    }
    // Clocks until the CE, counting down by one, reaches `target`.
    uint64_t clocks_to(uint16_t target) const {
        if (!bcd) {
            const uint16_t d = uint16_t(ce - target);
            return d ? d : 65536;
        }
        const uint32_t d = (bcd_to_bin(ce) + 10000 - bcd_to_bin(target)) % 10000;
        return d ? d : 10000;
    }

    uint16_t reload_value() const { return mode == 3 ? uint16_t(cr & 0xFFFE) : cr; }

    // One input clock.
    void clk() {
        switch (st) {
        case St::Idle:
        case St::GateHeld:
            return;
        case St::Load:
            ce = reload_value();
            null_count = false;
            st = St::Counting;
            set_out(load_out);
            return;
        case St::WaitTrigger:   // the CE runs (undefined value) until a trigger
            dec(1);
            return;
        case St::Counting:
            break;
        }
        switch (mode) {
        case 0:
            if (!gate) return;
            dec(1);
            if (ce == 0) set_out(true);
            break;
        case 1:
            dec(1);
            if (ce == 0) set_out(true);
            break;
        case 2:
            if (!gate) return;
            dec(1);
            if (ce == 1) {          // OUT low for one clock, reload on the next
                set_out(false);
                load_out = true;
                st = St::Load;
            }
            break;
        case 3:
            if (!gate) return;
            dec(2);
            if (ce == 0) {
                if (out && (cr & 1)) {   // odd count: the high half lasts one clock more
                    load_out = false;
                    st = St::Load;
                } else {
                    set_out(!out);
                    ce = reload_value();
                    null_count = false;
                }
            }
            break;
        default:  // 4, 5
            if (mode == 4 && !gate) return;
            dec(1);
            if (ce == 0 && strobe) {     // OUT low for one clock at terminal count
                set_out(false);
                strobe = false;
            } else if (!out) {
                set_out(true);
            }
            break;
        }
    }

    // While counting: clocks until the next clock that does more than count
    // (1 = step the next clock exactly), 0 = none ahead.
    uint64_t clocks_to_event() const {
        if (bcd && !bcd_valid(ce)) return 1;
        switch (mode) {
        case 0:
        case 1:
            return out ? 0 : clocks_to(0);
        case 2:
            return clocks_to(1);
        case 3:
            if (ce & 1) return 1;
            if (!bcd) return ce ? ce / 2u : 32768u;
            { const uint32_t v = bcd_to_bin(ce); return v ? v / 2u : 5000u; }
        default:  // 4, 5
            if (!out) return 1;
            return strobe ? clocks_to(0) : 0;
        }
    }

    // Clocks that can pass with nothing but plain counting (no OUT change).
    static constexpr uint64_t FOREVER = ~0ull >> 1;
    uint64_t quiet_clocks() const {
        switch (st) {
        case St::Load:
            return 0;
        case St::Counting:
            if (!gate && mode != 1 && mode != 5) return FOREVER;
            { const uint64_t k = clocks_to_event(); return k ? k - 1 : FOREVER; }
        default:
            return FOREVER;
        }
    }

    // Advance by n input clocks: the same as n calls of clk().
    void run(uint64_t n) {
        while (n) {
            switch (st) {
            case St::Idle:
            case St::GateHeld:
                return;
            case St::WaitTrigger:
                dec(n);
                return;
            case St::Load:
                clk();
                --n;
                continue;
            case St::Counting:
                break;
            }
            if (!gate && mode != 1 && mode != 5) return;   // counting inhibited
            const uint64_t k = clocks_to_event();
            if (k == 0) { dec(mode == 3 ? 2 * n : n); return; }
            if (k > 1) {
                const uint64_t s = n < k - 1 ? n : k - 1;
                dec(mode == 3 ? 2 * s : s);
                n -= s;
                continue;
            }
            clk();
            --n;
        }
    }

    // ---- guest interface ------------------------------------------------
    void control(uint8_t val) {
        mode_bits  = (val >> 1) & 7;
        mode       = mode_bits >= 6 ? uint8_t(mode_bits - 4) : mode_bits;
        rw         = (val >> 4) & 3;
        bcd        = val & 1;
        ce         = 0;
        ol_latched = status_latched = false;
        write_msb  = read_msb = false;
        null_count = true;
        loaded     = false;
        strobe     = false;
        st         = St::Idle;
        set_out(mode != 0);   // OUT low after a mode 0 control word, else high
    }

    void latch_count() {
        if (ol_latched) return;   // a second latch before the read is ignored
        ol = ce;
        ol_latched = true;
    }
    void latch_status() {
        if (status_latched) return;
        status = uint8_t((out ? 0x80 : 0) | (null_count ? 0x40 : 0) | (rw << 4) | (mode_bits << 1) | (bcd ? 1 : 0));
        status_latched = true;
    }

    void count_written() {
        null_count = true;
        if (!loaded) {
            loaded = true;
            strobe = true;
            if (mode == 1 || mode == 5) {
                st = St::WaitTrigger;
            } else {
                load_out = mode != 0;
                st = St::Load;
            }
            return;
        }
        // A new count while running: modes 0 and 4 load it on the next
        // clock; 1, 2, 3 and 5 at the next terminal count or trigger.
        if (mode == 0) {
            set_out(false);
            load_out = false;
            st = St::Load;
        } else if (mode == 4) {
            strobe = true;
            load_out = true;
            st = St::Load;
        }
    }

    void write(uint8_t b) {
        switch (rw) {
        case 1: cr = b; count_written(); break;
        case 2: cr = uint16_t(b << 8); count_written(); break;
        case 3:
            if (!write_msb) {
                cr = b;
                write_msb = true;
                if (mode == 0) {          // the first byte stops a mode 0 count
                    set_out(false);
                    st = St::Idle;
                }
            } else {
                cr = uint16_t(cr | (b << 8));
                write_msb = false;
                count_written();
            }
            break;
        default: break;
        }
    }

    uint8_t read() {
        if (status_latched) { status_latched = false; return status; }
        const uint16_t v = ol_latched ? ol : ce;
        switch (rw) {
        case 1: ol_latched = false; return uint8_t(v);
        case 2: ol_latched = false; return uint8_t(v >> 8);
        case 3:
            if (!read_msb) { read_msb = true; return uint8_t(v); }
            read_msb = false;
            ol_latched = false;
            return uint8_t(v >> 8);
        default: return 0;
        }
    }

    void set_gate(bool g) {
        if (g == gate) return;
        gate = g;
        if (g) {
            if (st == St::Idle) return;
            if (mode == 1 || mode == 2 || mode == 3 || mode == 5) {   // trigger: reload next clock
                load_out = mode != 1;   // mode 1: OUT low from the load clock
                if (mode == 1 || mode == 5) strobe = true;
                st = St::Load;
            }
        } else if (mode == 2 || mode == 3) {
            set_out(true);
            if (st != St::Idle) st = St::GateHeld;
        }
    }
};

// Save states (doc/design/save-states.md): the channel's fields.  A field
// added to the channel goes here, and the PIT section's version goes up.
template<class Ar> void state(Ar& ar, I8254Channel& c) {
    ar(c.mode_bits, c.mode, c.rw, c.bcd, c.cr, c.ce, c.ol, c.status, c.ol_latched, c.status_latched,
       c.null_count, c.write_msb, c.read_msb, c.loaded, c.strobe, c.load_out, c.out, c.gate, c.st, c.rises);
}

template<class Clock>
struct I8254 {
    static constexpr ChipInfo INFO = {"8254", "Intel", "8254 PIT"};
    // The 8254's input clock: 1.125 MHz on the Xbox (a PC's is 1.193182
    // MHz).  The kernel programs 1125 counts per millisecond (nboxkrnl's
    // PIT_COUNTER_1MS).  xemu uses 1125001 because its 8254 code cannot
    // count exactly 1125000; device_time_cycles() converts device time to
    // input cycles exactly, so this is the true rate.
    static constexpr uint64_t PIT_HZ = 1'125'000;
    I8254Channel ch[3];
    IrqLine    irq0;             // OUT 0
    uint64_t   counted = 0;      // input clock cycles counted so far (advance_to)
    uint64_t   synced[3] = {};   // the cycle each channel has run to
    uint64_t   ch0_due   = 0;    // channel 0 must run by this cycle (OUT may change)
    // The machine's clock, for CPU accesses (catch_up): the counters run to
    // the point the access happens at, not only to the last device tick.
    Clock clock;

    I8254() { ch[2].gate = false; }   // gate 2 is port 0x61 bit 0 (0 at reset)

    void sync(int c) {
        if (synced[c] < counted) {
            ch[c].run(counted - synced[c]);
            synced[c] = counted;
        }
    }
    // After channel 0 ran or was programmed: raise IRQ 0 for an OUT rising
    // edge, and note when it next has to run.
    void irq0_edges() {
        if (ch[0].rises) {
            ch[0].rises = 0;
            irq0.raise();
        }
        ch0_due = synced[0] + ch[0].quiet_clocks() + 1;
    }

    // Count up to `cycles` input clock cycles in all (the caller converts
    // its time to PIT_HZ cycles).  Channel 0 runs when its
    // OUT can change (a rising edge requests IRQ 0), the others when next
    // accessed; until then a channel's state is brought up to date on access.
    void advance_to(uint64_t cycles) {
        if (cycles <= counted) return;
        counted = cycles;
        if (counted < ch0_due) return;
        sync(0);
        irq0_edges();
    }

    // Before a CPU access: count up to now.
    void catch_up() {
        if (clock) advance_to(clock.cycles(PIT_HZ));
    }

    // n more input clocks (host tests).
    void tick(uint32_t n = 1) { advance_to(counted + n); }

    void set_gate(int c, bool g) { sync(c); ch[c].set_gate(g); if (c == 0) irq0_edges(); }
    bool out(int c) { sync(c); return ch[c].out; }

    uint8_t read(int c) { sync(c); return ch[c].read(); }
    void write(int c, uint8_t v) {
        sync(c);
        ch[c].write(v);
        if (c == 0) irq0_edges();
    }
    void control(uint8_t v) {
        const int sel = v >> 6;
        if (sel == 3) {   // read-back: bit 5 = !COUNT, bit 4 = !STATUS, bits 1-3 = channels 0-2
            for (int c = 0; c < 3; ++c) {
                if (!(v & (2 << c))) continue;
                sync(c);
                if (!(v & 0x20)) ch[c].latch_count();
                if (!(v & 0x10)) ch[c].latch_status();
            }
            return;
        }
        sync(sel);
        if (((v >> 4) & 3) == 0) { ch[sel].latch_count(); return; }
        ch[sel].control(v);
        if (sel == 0) irq0_edges();
    }

    // Port handlers (Executor::register_io), registers at port & 3.
    static uint32_t io_read(uint16_t port, unsigned /*size*/, void* user) {
        auto* pit = static_cast<I8254*>(user);
        const int c = port & 3;
        if (c == 3) return 0xFF;   // the control port is write-only
        pit->catch_up();
        return pit->read(c);
    }
    static void io_write(uint16_t port, uint32_t val, unsigned /*size*/, void* user) {
        auto* pit = static_cast<I8254*>(user);
        pit->catch_up();
        const int c = port & 3;
        if (c == 3) pit->control(uint8_t(val));
        else        pit->write(c, uint8_t(val));
    }
};

// Save states: the channels and the count.  Not irq0 and clock, the links
// the machine sets up.
template<class Ar, class Clock> void state(Ar& ar, I8254<Clock>& p) {
    ar(p.ch, p.counted, p.synced, p.ch0_due);
}

} // namespace io
} // namespace chip
