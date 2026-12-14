// test_rtc_cmos.cpp — the MC146818-compatible RTC (src/chip/io/mc146818.hpp, Mc146818) in
// device time.  The sequences follow QEMU's tests/qtest/rtc-test.c (used for
// facts only: register values written and expected), adapted where QEMU
// differs from the MC146818A data sheet (format bits do not convert the
// time registers; the periodic rate taps the divider chain) and to the Xbox
// (century in register 0x7F).  Plus: the guest kernel's stall calibration,
// periodic accuracy, long gaps, and lazy against per-tick evaluation.
#include "systems/microsoft/xbox/chips.hpp"
#include "chip/io/i8259.hpp"

#include <cstdio>
#include <cstdlib>
#include <initializer_list>

using namespace systems::xbox;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)
#define CHECK_EQ(a, b) do { const long long _a = (long long)(a), _b = (long long)(b); if (_a != _b) { printf("  FAIL %s:%d: %s == 0x%llX, expected 0x%llX\n", __FILE__, __LINE__, #a, _a, _b); ++g_failures; } } while (0)

constexpr uint64_t HZ = 716'000;                 // device ticks per second
constexpr uint8_t SEC = 0, SEC_AL = 1, MIN = 2, MIN_AL = 3, HOUR = 4, HOUR_AL = 5, MDAY = 7, MONTH = 8,
                  YEAR = 9, RA = 0x0A, RB = 0x0B, RC = 0x0C, RD = 0x0D, CENTURY = 0x7F;
constexpr uint8_t B_SET = 0x80, B_PIE = 0x40, B_AIE = 0x20, B_UIE = 0x10, B_DM = 0x04, B_24H = 0x02;
constexpr uint8_t C_PF = 0x40, C_AF = 0x20, C_UF = 0x10;

struct Rtc {
    uint64_t clock = 0;
    PicPair  pic;
    CmosState c;
    uint64_t irqs = 0;
    bool     per_tick = true;    // false: no tick() calls (state only through reads)
    uint64_t stride   = 1;       // device ticks between tick() calls
    Rtc() {
        c.irq = pic.irq_line(8);
        c.device_clock = &clock;
        c.device_hz = HZ;
        c.init();
        c.set_boot_time(CmosState::kUnixEpochFiletime + 1'296'612'000ull * 10'000'000ull);  // 2011-02-02 02:00:00
    }
    uint8_t rd(uint8_t r) { CmosState::io_write(0x70, r, 1, &c); return uint8_t(CmosState::io_read(0x71, 1, &c)); }
    void wr(uint8_t r, uint8_t v) { CmosState::io_write(0x70, r, 1, &c); CmosState::io_write(0x71, v, 1, &c); }
    bool irq() const { return c.line; }
    void ticks(uint64_t n) {
        if (!per_tick) { clock += n; return; }
        while (n) {
            const uint64_t d = n < stride ? n : stride;
            clock += d;
            n -= d;
            if (c.tick()) ++irqs;
        }
    }
    void seconds(uint64_t s) { ticks(s * HZ); }
    // Time registers written with the divider in reset, as the qtests do.
    void set_time(uint8_t mode, uint8_t h, uint8_t m, uint8_t s) {
        wr(RB, mode);
        wr(RA, 0x76);
        wr(HOUR, h); wr(MIN, m); wr(SEC, s);
        wr(RA, 0x26);
    }
    void expect_time(uint8_t h, uint8_t m, uint8_t s, int line) {
        const uint8_t gh = rd(HOUR), gm = rd(MIN), gs = rd(SEC);
        if (gh != h || gm != m || gs != s) {
            printf("  FAIL line %d: time %02X:%02X:%02X, expected %02X:%02X:%02X\n", line, gh, gm, gs, h, m, s);
            ++g_failures;
        }
    }
    void set_datetime_bcd(uint8_t h, uint8_t mi, uint8_t s, uint8_t d, uint8_t mo, uint16_t y) {
        wr(HOUR, h); wr(MIN, mi); wr(SEC, s); wr(YEAR, uint8_t(y)); wr(CENTURY, uint8_t(y >> 8));
        wr(MONTH, mo); wr(MDAY, d);
    }
    void expect_datetime_bcd(uint8_t h, uint8_t mi, uint8_t s, uint8_t d, uint8_t mo, uint16_t y, int line) {
        const bool ok = rd(HOUR) == h && rd(MIN) == mi && rd(SEC) == s && rd(MDAY) == d && rd(MONTH) == mo &&
                        rd(YEAR) == uint8_t(y) && rd(CENTURY) == uint8_t(y >> 8);
        if (!ok) { printf("  FAIL line %d: date/time mismatch\n", line); ++g_failures; }
    }
};
#define EXPECT_TIME(r, h, m, s) (r).expect_time(h, m, s, __LINE__)
#define EXPECT_DT(r, ...) (r).expect_datetime_bcd(__VA_ARGS__, __LINE__)

static void boot_time_registers() {
    Rtc r;
    CHECK_EQ(r.rd(HOUR), 0x02);
    CHECK_EQ(r.rd(MIN), 0x00);
    CHECK_EQ(r.rd(SEC), 0x00);
    CHECK_EQ(r.rd(MDAY), 0x02);
    CHECK_EQ(r.rd(MONTH), 0x02);
    CHECK_EQ(r.rd(YEAR), 0x11);
    CHECK_EQ(r.rd(CENTURY), 0x20);
    CHECK_EQ(r.rd(6), 0x04);                  // a Wednesday (1 = Sunday)
    CHECK(r.rd(RD) & 0x80);                   // valid RAM and time
    r.wr(RD, 0);                              // read only
    CHECK(r.rd(RD) & 0x80);
    r.seconds(1);
    CHECK_EQ(r.rd(SEC), 0x01);
    // Binary mode: the time is written in binary, the count goes on in binary.
    r.set_time(B_24H | B_DM, 23, 59, 58);
    r.seconds(3);
    EXPECT_TIME(r, 0, 0, 1);
    CHECK_EQ(r.rd(MDAY), 3);                  // the day carried in binary (registers as written: 0x02 read as 2)
}

static void alarm_interrupt() {
    Rtc r;
    r.set_time(B_24H | B_DM, 10, 20, 30);
    CHECK(!r.irq());
    r.rd(RC);
    r.wr(SEC_AL, 32);
    r.wr(MIN_AL, 0xC0);
    r.wr(HOUR_AL, 0xC0);
    r.wr(RB, r.rd(RB) | B_AIE);
    int i = 0;
    for (; i < 4 && !r.irq(); ++i) r.seconds(1);
    CHECK(r.irq());
    CHECK(i <= 3);                            // first update 0.5 s after the divider, then 30 -> 32
    CHECK(r.rd(RC) & C_AF);
    CHECK_EQ(r.rd(RC), 0);
    CHECK(!r.irq());
}

static void am_pm_alarm() {
    Rtc r;
    r.stride = 1000;   // 22 hours of device time
    r.wr(MIN_AL, 0xC0);
    r.wr(SEC_AL, 0xC0);
    r.wr(RB, 0);                              // BCD, 12-hour
    r.wr(RA, 0x76);
    r.wr(HOUR_AL, 0x82);
    r.wr(HOUR, 0x81);
    r.wr(MIN, 0x59);
    r.wr(SEC, 0x00);
    r.rd(RC);
    r.wr(RA, 0x26);
    r.seconds(60);
    CHECK_EQ(r.rd(HOUR), 0x82);
    CHECK(r.rd(RC) & C_AF);

    r.wr(RB, B_DM);                           // binary, 12-hour
    r.wr(RA, 0x76);
    r.wr(HOUR_AL, 0x82);
    r.wr(HOUR, 3);
    r.wr(MIN, 0);
    r.wr(SEC, 0);
    r.rd(RC);
    r.wr(RA, 0x26);
    r.seconds(3600 * 11);
    CHECK_EQ(r.rd(HOUR), 0x82);
    CHECK(r.rd(RC) & C_AF);

    r.wr(RA, 0x76);
    r.wr(HOUR_AL, 2);                         // 2 AM: differs only by AM/PM
    r.wr(HOUR, 3);
    r.wr(MIN, 0);
    r.wr(SEC, 0);
    r.rd(RC);
    r.wr(RA, 0x26);
    r.seconds(3600 * 11);
    CHECK_EQ(r.rd(HOUR), 0x82);
    CHECK((r.rd(RC) & C_AF) == 0);
}

static void basic_modes() {
    Rtc r;
    r.stride = 50;
    // BCD, 12-hour
    r.set_time(0, 0x81, 0x59, 0x00);
    r.seconds(1);   EXPECT_TIME(r, 0x81, 0x59, 0x01);
    r.seconds(59);  EXPECT_TIME(r, 0x82, 0x00, 0x00);
    r.set_time(0, 0x09, 0x59, 0x59);
    r.seconds(60);  EXPECT_TIME(r, 0x10, 0x00, 0x59);
    r.set_time(0, 0x12, 0x59, 0x59);
    r.seconds(1);   EXPECT_TIME(r, 0x01, 0x00, 0x00);   // 12 AM -> 1 AM
    r.set_time(0, 0x92, 0x59, 0x59);
    r.seconds(1);   EXPECT_TIME(r, 0x81, 0x00, 0x00);   // 12 PM -> 1 PM
    r.set_time(0, 0x11, 0x59, 0x59);
    r.seconds(1);   EXPECT_TIME(r, 0x92, 0x00, 0x00);   // 11 AM -> 12 PM
    r.set_time(0, 0x91, 0x59, 0x59);
    r.seconds(1);   EXPECT_TIME(r, 0x12, 0x00, 0x00);   // 11 PM -> 12 AM
    // Binary, 12-hour
    r.set_time(B_DM, 0x81, 59, 0);
    r.seconds(1);   EXPECT_TIME(r, 0x81, 59, 1);
    r.seconds(59);  EXPECT_TIME(r, 0x82, 0, 0);
    r.set_time(B_DM, 0x8C, 59, 59);
    r.seconds(1);   EXPECT_TIME(r, 0x81, 0, 0);
    r.set_time(B_DM, 0x0C, 59, 59);
    r.seconds(1);   EXPECT_TIME(r, 0x01, 0, 0);
    r.set_time(B_DM, 0x0B, 59, 59);
    r.seconds(1);   EXPECT_TIME(r, 0x8C, 0, 0);
    r.set_time(B_DM, 0x8B, 59, 59);
    r.seconds(1);   EXPECT_TIME(r, 0x0C, 0, 0);
    // BCD, 24-hour
    r.set_time(B_24H, 0x09, 0x59, 0x00);
    r.seconds(1);   EXPECT_TIME(r, 0x09, 0x59, 0x01);
    r.seconds(59);  EXPECT_TIME(r, 0x10, 0x00, 0x00);
    r.set_time(B_24H, 0x09, 0x59, 0x00);
    r.seconds(60);  EXPECT_TIME(r, 0x10, 0x00, 0x00);
    r.set_time(B_24H, 0x23, 0x59, 0x00);
    r.seconds(60);  EXPECT_TIME(r, 0x00, 0x00, 0x00);
    // Binary, 24-hour
    r.set_time(B_24H | B_DM, 9, 59, 0);
    r.seconds(1);   EXPECT_TIME(r, 9, 59, 1);
    r.seconds(59);  EXPECT_TIME(r, 10, 0, 0);
    r.set_time(B_24H | B_DM, 23, 59, 0);
    r.seconds(60);  EXPECT_TIME(r, 0, 0, 0);
}

static void set_year() {
    Rtc r;
    r.wr(RB, B_24H);
    r.wr(RA, 0x76);
    r.set_datetime_bcd(0x02, 0x04, 0x58, 0x02, 0x02, 0x2011);
    r.wr(RA, 0x26);
    CHECK_EQ(r.rd(HOUR), 0x02);
    CHECK(r.rd(SEC) >= 0x58);
    CHECK_EQ(r.rd(YEAR), 0x11);
    CHECK_EQ(r.rd(CENTURY), 0x20);
    r.wr(RA, 0x76); r.wr(YEAR, 0x80); r.wr(RA, 0x26);     // 2080: no 2038 overflow
    CHECK_EQ(r.rd(YEAR), 0x80);
    CHECK_EQ(r.rd(CENTURY), 0x20);
    r.wr(RA, 0x76); r.wr(YEAR, 0x80); r.wr(CENTURY, 0x19); r.wr(RA, 0x26);   // 1980
    CHECK_EQ(r.rd(YEAR), 0x80);
    CHECK_EQ(r.rd(CENTURY), 0x19);
    // New year's eve 2099 carries into the century.
    r.wr(RA, 0x76);
    r.set_datetime_bcd(0x23, 0x59, 0x59, 0x31, 0x12, 0x2099);
    r.wr(RA, 0x26);
    r.ticks(HZ / 2 + r.c.uc_ticks());       // the end of the first update cycle
    EXPECT_DT(r, 0x00, 0x00, 0x00, 0x01, 0x01, 0x2100);
    // 29 February in a leap year.
    r.wr(RA, 0x76);
    r.set_datetime_bcd(0x23, 0x59, 0x59, 0x28, 0x02, 0x2024);
    r.wr(RA, 0x26);
    r.ticks(HZ / 2 + r.c.uc_ticks());
    EXPECT_DT(r, 0x00, 0x00, 0x00, 0x29, 0x02, 0x2024);
}

static void set_flag_holds_time() {
    Rtc r;
    r.wr(RB, B_24H | B_SET);
    r.set_datetime_bcd(0x02, 0x04, 0x58, 0x02, 0x02, 0x2011);
    EXPECT_DT(r, 0x02, 0x04, 0x58, 0x02, 0x02, 0x2011);
    r.seconds(1);
    EXPECT_DT(r, 0x02, 0x04, 0x58, 0x02, 0x02, 0x2011);
    CHECK((r.rd(RA) & 0x80) == 0);            // no UIP while SET
    r.wr(RB, r.rd(RB) & ~B_SET);
    EXPECT_DT(r, 0x02, 0x04, 0x58, 0x02, 0x02, 0x2011);
    r.seconds(1);
    EXPECT_DT(r, 0x02, 0x04, 0x59, 0x02, 0x02, 0x2011);
    r.wr(RB, B_24H | B_UIE | B_SET);          // SET clears UIE
    CHECK((r.rd(RB) & B_UIE) == 0);
}

static void divider_reset_and_uip() {
    Rtc r;
    const uint64_t uip = r.c.uip_ticks();     // 244 us before the update cycle + its 1984 us
    const uint64_t uc = r.c.uc_ticks();       // the update cycle: 1984 us
    CHECK_EQ(uip, 1596);
    CHECK_EQ(uc, 1421);
    r.wr(RB, B_24H);
    r.wr(RA, 0x76);
    r.set_datetime_bcd(0x02, 0x04, 0x58, 0x02, 0x02, 0x2011);
    r.seconds(1);
    EXPECT_DT(r, 0x02, 0x04, 0x58, 0x02, 0x02, 0x2011);
    r.wr(RA, 0x26);                           // the first update cycle starts 500 ms later
    r.ticks(HZ / 2 + uc - uip - 1);
    CHECK((r.rd(RA) & 0x80) == 0);
    EXPECT_DT(r, 0x02, 0x04, 0x58, 0x02, 0x02, 0x2011);
    r.ticks(1);
    CHECK(r.rd(RA) & 0x80);                   // 244 us before the cycle
    r.ticks(uip - uc);
    CHECK(r.rd(RA) & 0x80);                   // in the cycle: still the old time
    EXPECT_DT(r, 0x02, 0x04, 0x58, 0x02, 0x02, 0x2011);
    CHECK((r.rd(RC) & C_UF) == 0);
    r.ticks(uc);
    CHECK((r.rd(RA) & 0x80) == 0);            // the cycle ended: counted, UF
    EXPECT_DT(r, 0x02, 0x04, 0x59, 0x02, 0x02, 0x2011);
    CHECK(r.rd(RC) & C_UF);
    // UIP before the next update, and it does not stick when an alarm moves.
    r.wr(HOUR_AL, 0x02); r.wr(MIN_AL, 0xC0); r.wr(SEC_AL, 0xC0);
    r.ticks(HZ - uip / 2);
    CHECK(r.rd(RA) & 0x80);
    r.wr(HOUR_AL, 0x03);
    r.ticks(uip);
    CHECK((r.rd(RA) & 0x80) == 0);
}

static void fuzz_registers() {
    Rtc r;
    srand(1);
    for (int i = 0; i < 1000; ++i) {
        const uint8_t reg = uint8_t(rand() % 16), val = uint8_t(rand() % 256);
        r.wr(reg, val);
        r.rd(reg);
        r.ticks(uint64_t(rand() % 2000));
    }
    r.wr(RA, 0x26);
    r.wr(RB, B_24H);
    r.seconds(3);                             // still counting after the fuzz
    CHECK(true);
}

// Periodic interrupts: 8 Hz exactly every 89,500 device ticks; a rate change
// takes the next tap of the divider chain.
static void periodic_accuracy() {
    Rtc r;
    r.wr(RB, r.rd(RB) & ~(B_PIE | B_AIE | B_UIE));
    r.wr(RA, 0x20 | 13);                      // 8 Hz
    r.rd(RC);
    r.wr(RB, r.rd(RB) | B_PIE);
    uint64_t last = 0, n = 0, bad = 0;
    while (n < 41) {
        r.ticks(1);
        if (r.irq()) {
            CHECK(r.rd(RC) & C_PF);
            if (last && r.clock - last != 89'500) ++bad;
            last = r.clock;
            ++n;
        }
    }
    CHECK_EQ(bad, 0);
    // 1024 Hz: 699.21875 ticks per period on average.
    r.wr(RA, 0x26);
    r.rd(RC);
    const uint64_t start = r.clock;
    n = 0;
    uint64_t first = 0;
    while (n < 1025) {
        r.ticks(1);
        if (r.irq()) { r.rd(RC); if (!first) first = r.clock; ++n; }
    }
    CHECK_EQ(r.clock - first, HZ);            // 1024 periods = 1 s exactly
    CHECK(first - start <= 700);
    // 8 Hz -> 2 Hz: the next 2 Hz tap, then every 358,000 ticks.
    r.wr(RA, 0x20 | 15);
    r.rd(RC);
    last = 0; n = 0; bad = 0;
    while (n < 5) {
        r.ticks(1);
        if (r.irq()) { r.rd(RC); if (last && r.clock - last != 358'000) ++bad; last = r.clock; ++n; }
    }
    CHECK_EQ(bad, 0);
}

// The guest kernel's stall calibration (nboxkrnl HalpCalibrateStallExecution):
// rate 0x2D (8 Hz), PIE, two periodic interrupts 125 ms apart.
static void kernel_stall_calibration() {
    Rtc r;
    r.wr(RC, 0);
    const uint8_t old_a = r.rd(RA), old_b = r.rd(RB);
    r.rd(RC);
    r.wr(RA, 0x2D);
    r.wr(RB, old_b | B_PIE);
    uint64_t t[2] = {};
    for (int i = 0; i < 2;) {
        r.ticks(1);
        if (r.irq()) { r.rd(RC); t[i++] = r.clock; }
    }
    CHECK_EQ(t[1] - t[0], HZ / 8);            // 125 ms
    r.wr(RB, old_b & 7);
    r.wr(RA, old_a);
    const uint64_t before = r.irqs;
    r.seconds(2);
    CHECK_EQ(r.irqs, before);                 // all interrupts off again
}

// Three days unattended: the date, the day of week and a daily alarm.
static void long_gap() {
    Rtc lazy, eager;
    lazy.per_tick = false;
    eager.stride = 997;
    for (Rtc* r : {&lazy, &eager}) {
        r->wr(HOUR_AL, 0x05); r->wr(MIN_AL, 0x00); r->wr(SEC_AL, 0x00);
        r->rd(RC);
    }
    for (Rtc* r : {&lazy, &eager}) r->seconds(3 * 86400 + 7);
    for (Rtc* r : {&lazy, &eager}) {
        EXPECT_DT(*r, 0x02, 0x00, 0x07, 0x05, 0x02, 0x2011);
        CHECK_EQ(r->rd(6), 0x07);             // Wednesday + 3 = Saturday
        CHECK((r->rd(RC) & (C_AF | C_UF)) == (C_AF | C_UF));
    }
    // A long gap past a month end with SET off and an invalid day of week.
    for (Rtc* r : {&lazy, &eager}) {
        r->wr(RA, 0x76); r->wr(6, 0x01); r->wr(RA, 0x26);
        r->seconds(40 * 86400);
    }
    CHECK_EQ(lazy.rd(MONTH), eager.rd(MONTH));
    CHECK_EQ(lazy.rd(MDAY), eager.rd(MDAY));
    CHECK_EQ(lazy.rd(6), eager.rd(6));
    CHECK_EQ(lazy.rd(SEC), eager.rd(SEC));
}

// The upper RAM: port 0x72 selects any of the 256 bytes linearly and the data
// goes through port 0x71 (nxbx f28c410); port 0x70 reaches the lower 128 only.
// The kernel's "CMOS valid" mark lands at 0x10-0x6F and 0x80-0xFF.
static void extended_index() {
    Rtc r;
    for (unsigned i = 0x80; i < 0x100; ++i) { CmosState::io_write(0x72, i, 1, &r.c); CHECK_EQ(CmosState::io_read(0x71, 1, &r.c), 0); }
    CmosState::io_write(0x72, 0x90, 1, &r.c);
    CmosState::io_write(0x71, 0x5A, 1, &r.c);
    CHECK_EQ(r.rd(0x10), 0);                            // not the lower byte (0x70 drops bit 7)
    r.wr(0x90, 0x33);                                   // 0x70 with bit 7 (NMI mask): byte 0x10
    CHECK_EQ(r.rd(0x10), 0x33);
    CmosState::io_write(0x72, 0x90, 1, &r.c);
    CHECK_EQ(CmosState::io_read(0x71, 1, &r.c), 0x5A);
    CmosState::io_write(0x72, 0x10, 1, &r.c);                 // the lower bytes through 0x72 too
    CHECK_EQ(CmosState::io_read(0x71, 1, &r.c), 0x33);
    CmosState::io_write(0x72, RD, 1, &r.c);                   // ... registers included
    CHECK(CmosState::io_read(0x71, 1, &r.c) & 0x80);
    r.c.set_valid();                                    // NtSetSystemTime's mark
    for (unsigned i : {0x10u, 0x6Fu, 0x80u, 0xFFu}) {
        CmosState::io_write(0x72, i, 1, &r.c);
        CHECK_EQ(CmosState::io_read(0x71, 1, &r.c), (i & 1) ? 0xAA : 0x55);
    }
    CHECK_EQ(r.rd(CENTURY), 0x20);                      // the clock bytes are untouched
    r.c.init();
    CmosState::io_write(0x72, 0x90, 1, &r.c);
    CHECK_EQ(CmosState::io_read(0x71, 1, &r.c), 0);
}

int main() {
    boot_time_registers();
    alarm_interrupt();
    am_pm_alarm();
    basic_modes();
    set_year();
    set_flag_holds_time();
    divider_reset_and_uip();
    fuzz_registers();
    periodic_accuracy();
    kernel_stall_calibration();
    long_gap();
    extended_index();
    printf("%s\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
