// test_pit8254.cpp — the 8254 PIT (src/chip/io/i8254.hpp) clock by clock: the
// count loaded on the next clock, modes 0-5 and the 6/7 aliases, gate
// effects, the count latch, the read-back command, BCD counting, port 0x61
// (channel 2 gate and OUT), IRQ 0 on OUT 0's rising edges, and the fast
// path (advancing many clocks at once) against clocking one at a time.
#include "systems/microsoft/xbox/misc_io.hpp"
#include "systems/microsoft/xbox/chips.hpp"
#include "chip/io/i8259.hpp"

#include <cstdio>

using namespace systems::xbox;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

static void ctl(PitState& p, uint8_t v) { PitState::io_write(0x43, v, 1, &p); }
static void wr(PitState& p, int c, uint8_t v) { PitState::io_write(uint16_t(0x40 + c), v, 1, &p); }
static void wr16(PitState& p, int c, uint16_t v) { wr(p, c, uint8_t(v)); wr(p, c, uint8_t(v >> 8)); }
static uint8_t rd(PitState& p, int c) { return uint8_t(PitState::io_read(uint16_t(0x40 + c), 1, &p)); }
static uint16_t rd16(PitState& p, int c) { const uint8_t lo = rd(p, c); return uint16_t(lo | (rd(p, c) << 8)); }
// Counter value through a latch command (LSB/MSB access).
static uint16_t latched(PitState& p, int c) { ctl(p, uint8_t(c << 6)); return rd16(p, c); }

static void count_loads_on_next_clock() {
    PitState p;
    ctl(p, 0x34);                       // ch0, LSB then MSB, mode 2
    wr16(p, 0, 5);
    CHECK(latched(p, 0) == 0);          // the control word cleared the CE
    p.tick(1);
    CHECK(latched(p, 0) == 5);
    p.tick(1);
    CHECK(latched(p, 0) == 4);
}

static void mode2_rate_generator() {
    PicPair pic;
    PitState p;
    p.irq0 = pic.irq_line(0);
    ctl(p, 0x34);
    wr16(p, 0, 5);
    p.tick(1);                          // load: OUT stays high, no edge
    CHECK(p.out(0) && !(pic.master.irr & 1));
    p.tick(3);                          // CE 2
    CHECK(p.out(0));
    p.tick(1);                          // CE 1: OUT low for one clock
    CHECK(!p.out(0));
    p.tick(1);                          // reload: OUT high, IRQ 0
    CHECK(p.out(0) && latched(p, 0) == 5 && (pic.master.irr & 1));
    // Every 5 clocks from then on.
    int irqs = 0;
    for (int i = 0; i < 50; ++i) {
        pic.master.irr = 0;
        p.tick(1);
        if (pic.master.irr & 1) ++irqs;
    }
    CHECK(irqs == 10);
}

static void mode3_square_wave() {
    PitState p;
    p.set_gate(2, true);
    ctl(p, 0xB6);                       // ch2, LSB then MSB, mode 3
    wr16(p, 2, 6);
    p.tick(1);
    CHECK(latched(p, 2) == 6 && p.out(2));
    p.tick(1);
    CHECK(latched(p, 2) == 4);          // counts by two
    p.tick(2);                          // CE 0: reload, OUT low
    CHECK(latched(p, 2) == 6 && !p.out(2));
    p.tick(3);
    CHECK(p.out(2));
    // Odd count 5: high for 3 clocks, low for 2.
    ctl(p, 0xB6);
    wr16(p, 2, 5);
    p.tick(1);                          // loads 4 (even part)
    CHECK(latched(p, 2) == 4 && p.out(2));
    int high = 0, low = 0;
    for (int i = 0; i < 50; ++i) {
        p.tick(1);
        (p.out(2) ? high : low)++;
    }
    CHECK(high == 30 && low == 20);
    // Gate low forces OUT high and stops; a rising gate reloads.
    p.tick(3);
    p.set_gate(2, false);
    CHECK(p.out(2));
    const uint16_t held = latched(p, 2);
    p.tick(10);
    CHECK(latched(p, 2) == held && p.out(2));
    p.set_gate(2, true);
    p.tick(1);
    CHECK(latched(p, 2) == 4 && p.out(2));
}

static void mode0_interrupt_on_terminal_count() {
    PicPair pic;
    PitState p;
    p.irq0 = pic.irq_line(0);
    ctl(p, 0x30);                       // ch0, LSB then MSB, mode 0
    CHECK(!p.out(0));
    wr16(p, 0, 3);
    p.tick(1);                          // load
    p.tick(2);
    CHECK(!p.out(0) && !(pic.master.irr & 1));
    p.tick(1);                          // terminal count
    CHECK(p.out(0) && (pic.master.irr & 1));
    p.tick(5);                          // counts on (wraps), OUT stays high
    CHECK(p.out(0) && latched(p, 0) == 0xFFFB);
    wr(p, 0, 9);                        // the first byte stops the count, OUT low
    CHECK(!p.out(0));
    p.tick(4);
    CHECK(latched(p, 0) == 0xFFFB);
    wr(p, 0, 0);                        // the second loads 9 on the next clock
    p.tick(1);
    CHECK(latched(p, 0) == 9);
    // Gate low (channel 2) pauses the count.
    ctl(p, 0xB0);
    wr16(p, 2, 4);
    p.tick(1);                          // loaded even with gate low
    p.tick(10);
    CHECK(latched(p, 2) == 4);
    p.set_gate(2, true);
    p.tick(4);
    CHECK(latched(p, 2) == 0 && p.out(2));
}

static void mode1_one_shot() {
    PitState p;
    ctl(p, 0xB2);                       // ch2, mode 1
    CHECK(p.out(2));
    wr16(p, 2, 3);
    p.tick(5);                          // no trigger yet: OUT stays high
    CHECK(p.out(2));
    p.set_gate(2, true);                // trigger
    p.tick(1);                          // load: OUT low
    CHECK(!p.out(2) && latched(p, 2) == 3);
    p.tick(2);
    CHECK(!p.out(2));
    p.tick(1);
    CHECK(p.out(2));
    p.set_gate(2, false);               // retrigger
    p.set_gate(2, true);
    p.tick(1);
    CHECK(!p.out(2) && latched(p, 2) == 3);
}

static void mode4_and_mode5_strobes() {
    PitState p;
    ctl(p, 0x38);                       // ch0, mode 4
    wr16(p, 0, 3);
    p.tick(1);                          // load
    p.tick(2);
    CHECK(p.out(0));
    p.tick(1);                          // terminal count: OUT low for one clock
    CHECK(!p.out(0));
    p.tick(1);
    CHECK(p.out(0));

    ctl(p, 0xBA);                       // ch2, mode 5
    wr16(p, 2, 2);
    p.tick(4);
    CHECK(p.out(2));
    p.set_gate(2, true);                // trigger
    p.tick(1);                          // load
    CHECK(latched(p, 2) == 2);
    p.tick(1);
    CHECK(p.out(2));
    p.tick(1);
    CHECK(!p.out(2));
    p.tick(1);
    CHECK(p.out(2));
}

static void readback_and_latch() {
    PitState p;
    ctl(p, 0x3C);                       // ch0, mode 6 (= mode 2)
    wr16(p, 0, 7);
    ctl(p, 0xC2);                       // read-back: count and status of ch0
    const uint8_t st = rd(p, 0);
    CHECK(st == (0x80 | 0x40 | 0x30 | (6 << 1)));   // OUT high, null count
    CHECK(rd16(p, 0) == 0);
    p.tick(1);
    ctl(p, 0xE2);                       // status only
    CHECK((rd(p, 0) & 0x40) == 0);      // count loaded: null count clear
    p.tick(5);                          // CE 2
    CHECK(latched(p, 0) == 2);
    p.tick(1);                          // CE 1: OUT low (mode 2 behaviour)
    CHECK(!p.out(0));
    p.tick(1);
    CHECK(p.out(0) && latched(p, 0) == 7);
    // A second latch before the read is ignored.
    ctl(p, 0x00);
    p.tick(3);
    ctl(p, 0x00);
    CHECK(rd16(p, 0) == 7);
    CHECK(rd16(p, 0) == 4);             // live again
    // Read and write byte flip-flops are separate.
    CHECK(rd(p, 0) == 4);               // LSB read, MSB pending
    wr16(p, 0, 7);                      // a full count write in between
    CHECK(rd(p, 0) == 0);               // MSB
}

static void access_modes_and_bcd() {
    PitState p;
    ctl(p, 0x24);                       // ch0, MSB only, mode 2
    wr(p, 0, 0x12);
    p.tick(1);
    ctl(p, 0x00);
    CHECK(rd(p, 0) == 0x12);            // MSB-only read
    ctl(p, 0x14);                       // LSB only
    wr(p, 0, 0x34);
    p.tick(1);
    CHECK(rd(p, 0) == 0x34);
    ctl(p, 0x31);                       // mode 0, BCD
    wr16(p, 0, 0x0010);
    p.tick(2);
    CHECK(latched(p, 0) == 0x0009);
    p.tick(10);
    CHECK(latched(p, 0) == 0x9999 && p.out(0));
}

static void port61_channel2() {
    PitState p;
    MiscIoState m;
    m.pit = &p;
    CHECK(!p.ch[2].gate);
    ctl(p, 0xB0);                       // ch2, mode 0
    wr16(p, 2, 2);
    p.tick(3);
    CHECK((sysctl_read(0x61, 1, &m) & 0x20) == 0);   // gate low: not counting
    sysctl_write(0x61, 0x01, 1, &m);    // gate 2 high
    p.tick(2);
    CHECK(sysctl_read(0x61, 1, &m) & 0x20);          // OUT 2 high
    CHECK((sysctl_read(0x61, 1, &m) & 0x03) == 0x01);
    // Refresh toggle (bit 4): steady between refresh requests, flips every 18 clocks.
    const uint32_t r = sysctl_read(0x61, 1, &m) & 0x10;
    CHECK((sysctl_read(0x61, 1, &m) & 0x10) == r);
    p.tick(18);
    CHECK((sysctl_read(0x61, 1, &m) & 0x10) != r);
}

// The fast path: run(n) equals n single clocks, over random programming.
static uint64_t g_rng = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(uint32_t n) {
    g_rng = g_rng * 6364136223846793005ull + 1442695040888963407ull;
    return uint32_t((g_rng >> 33) % n);
}
static bool same(const I8254Channel& a, const I8254Channel& b) {
    return a.ce == b.ce && a.out == b.out && a.st == b.st && a.null_count == b.null_count &&
           a.strobe == b.strobe && a.load_out == b.load_out && a.rises == b.rises && a.cr == b.cr;
}
static void fast_path_matches_single_clocks() {
    int mismatches = 0;
    for (int seed = 0; seed < 400 && mismatches < 5; ++seed) {
        I8254Channel a, b;
        for (int op = 0; op < 60; ++op) {
            switch (rnd(4)) {
            case 0: {
                const uint8_t cw = uint8_t(0x80 | ((1 + rnd(3)) << 4) | (rnd(8) << 1) | (rnd(5) == 0 ? 1 : 0));
                a.control(cw); b.control(cw);
                break;
            }
            case 1: {
                const uint8_t v = uint8_t(rnd(3) ? rnd(40) : rnd(256));
                a.write(v); b.write(v);
                break;
            }
            case 2: {
                const bool g = rnd(2);
                a.set_gate(g); b.set_gate(g);
                break;
            }
            default: {
                const uint32_t n = rnd(4) ? rnd(100) : rnd(140000);
                a.run(n);
                for (uint32_t i = 0; i < n; ++i) b.clk();
                if (!same(a, b)) {
                    printf("  seed %d op %d: run(%u) ce %04X/%04X out %d/%d mode %d st %d/%d\n", seed, op, n,
                           a.ce, b.ce, a.out, b.out, a.mode, int(a.st), int(b.st));
                    ++mismatches;
                    a = b;
                }
                break;
            }
            }
        }
    }
    CHECK(mismatches == 0);
}

int main() {
    count_loads_on_next_clock();
    mode2_rate_generator();
    mode3_square_wave();
    mode0_interrupt_on_terminal_count();
    mode1_one_shot();
    mode4_and_mode5_strobes();
    readback_and_latch();
    access_modes_and_bcd();
    port61_channel2();
    fast_path_matches_single_clocks();
    printf("%s\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
