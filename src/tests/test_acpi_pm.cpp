// test_acpi_pm.cpp — the MCPX ACPI block (src/chip/chipset/mcpx/mcpx_acpi.hpp): register
// layout (PM1a status/enable/control, GPE0, GPIO), the 3.375 MHz PM timer
// read from the device clock (whole and byte-wise), TMR_STS on the timer's
// bit 31 changing, and a PM-timer-against-PIT rate check in the way Linux's
// verify_pmtmr_rate does it (PIT channel 2, mode 0, gated and read through
// port 0x61; a 50 ms count).
#include "systems/microsoft/xbox/chips.hpp"
#include "chip/io/i8259.hpp"
#include "systems/microsoft/xbox/misc_io.hpp"

#include <cstdio>

using namespace systems::xbox;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

constexpr uint64_t HZ = 716'000;   // device ticks per second (DEVICE_TICKS_PER_SECOND)

static void layout() {
    AcpiState a;
    DeviceTime t = 0;
    a.clock = {&t};
    AcpiState::pm1a_write(0x8002, 0x0121, 2, &a);           // PM1a_EN
    CHECK(AcpiState::pm1a_read(0x8002, 2, &a) == 0x0121);
    CHECK(AcpiState::pm1a_read(0x8003, 1, &a) == 0x01);
    AcpiState::pm1a_write(0x8004, 0x0001, 2, &a);           // PM1a_CNT
    CHECK(AcpiState::pm1a_read(0x8004, 2, &a) == 0x0001);
    CHECK(AcpiState::pm1a_read(0x8000, 2, &a) == 0);        // nothing pending
    a.gpe0_sts = 0x0102;
    CHECK(AcpiState::gpe0_read(0x8020, 1, &a) == 0x02);
    CHECK(AcpiState::gpe0_read(0x8021, 1, &a) == 0x01);
    AcpiState::gpe0_write(0x8020, 0x02, 1, &a);              // EXTSMI acknowledged (W1C)
    CHECK(a.gpe0_sts == 0x0100);
    AcpiState::gpe0_write(0x8022, 0x0002, 2, &a);
    CHECK(AcpiState::gpe0_read(0x8022, 2, &a) == 0x0002);
    AcpiState::gpio_write(0x80D6, 0x05, 1, &a);
    CHECK(AcpiState::gpio_read(0x80D6, 1, &a) == 0x05);
}

static void pm_timer() {
    AcpiState a;
    DeviceTime t = 0;
    a.clock = {&t};
    const uint32_t t0 = AcpiState::pmtmr_read(0x8008, 4, &a);
    t += HZ;
    CHECK(AcpiState::pmtmr_read(0x8008, 4, &a) - t0 == 3'375'000);
    const uint32_t v = AcpiState::pmtmr_read(0x8008, 4, &a);
    CHECK(AcpiState::pmtmr_read(0x8009, 1, &a) == ((v >> 8) & 0xFF));
    CHECK(AcpiState::pmtmr_read(0x800A, 2, &a) == (v >> 16));
    // TMR_STS when bit 31 changes (after 2^31 / 3.375 MHz = 636.3 s).
    a.update_tmr_sts();
    AcpiState::pm1a_write(0x8000, 0xFFFF, 2, &a);
    t = 636 * HZ;
    CHECK((AcpiState::pm1a_read(0x8000, 2, &a) & 1) == 0);
    t = 637 * HZ;
    CHECK(AcpiState::pm1a_read(0x8000, 2, &a) & 1);
    AcpiState::pm1a_write(0x8000, 0x0001, 2, &a);
    CHECK((AcpiState::pm1a_read(0x8000, 2, &a) & 1) == 0);
}

// Linux verify_pmtmr_rate: PM ticks over PIT channel 2 counting 1/20 s.
static void pm_timer_against_pit_channel2() {
    PitState pit;
    MiscIoState misc;
    misc.pit = &pit;
    AcpiState a;
    DeviceTime t = 0;
    a.clock = {&t};
    const uint16_t latch = uint16_t(PitState::PIT_HZ / 20);           // 56,250
    sysctl_write(0x61, (sysctl_read(0x61, 1, &misc) & ~0x02) | 0x01, 1, &misc);   // gate on, speaker off
    PitState::io_write(0x43, 0xB0, 1, &pit);                                // ch2, LSB/MSB, mode 0
    PitState::io_write(0x42, latch & 0xFF, 1, &pit);
    PitState::io_write(0x42, latch >> 8, 1, &pit);
    const uint32_t start = AcpiState::pmtmr_read(0x8008, 4, &a);
    uint64_t guard = 0;
    while (!(sysctl_read(0x61, 1, &misc) & 0x20) && ++guard < 10 * HZ) {
        ++t;
        pit.advance_to(device_time_cycles(t, PitState::PIT_HZ));
    }
    const uint32_t ticks = AcpiState::pmtmr_read(0x8008, 4, &a) - start;
    // 56,251 PIT clocks (load + count) = 50.0009 ms = 168,753 PM ticks,
    // to the device tick (4.7 PM ticks).
    CHECK(ticks >= 168'750 && ticks <= 168'760);
}

int main() {
    layout();
    pm_timer();
    pm_timer_against_pit_channel2();
    printf("%s\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
