// test_boot_clock.cpp — the emulated console clock: the system-time base used
// by KeQuerySystemTime (hle_kernel.hpp) and the CMOS/RTC registers
// (mc146818.hpp).  XCAT's launcher (XNet's DHCP stack) refuses a lease when the
// system time is before 2002-01-01, so an HLE boot must not start at the
// launch date; a real console's RTC is set to the current date.
#include "systems/microsoft/xbox/xbox.hpp"
#include "systems/microsoft/xbox/hle/hle_kernel.hpp"
#include "systems/microsoft/xbox/chips.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace systems::xbox;
using namespace xbe;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

static void set_env(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");   // an empty value removes it; nullptr is an invalid parameter
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

static uint8_t cmos_read(CmosState& cmos, uint8_t reg) {
    CmosState::io_write(0x70, reg, 1, &cmos);
    return (uint8_t)CmosState::io_read(0x71, 1, &cmos);
}

static void cmos_write(CmosState& cmos, uint8_t reg, uint8_t value) {
    CmosState::io_write(0x70, reg, 1, &cmos);
    CmosState::io_write(0x71, value, 1, &cmos);
}

int main() {
    printf("system time\n");
    CHECK(xbox_filetime_from_unix(0) == CmosState::kUnixEpochFiletime);
    set_env("XERMU_BOOT_TIME", "1700000000");
    CHECK(xbox_boot_system_time_from_host() == xbox_filetime_from_unix(1700000000));
    set_env("XERMU_BOOT_TIME", nullptr);
    CHECK(xbox_boot_system_time_from_host() >= XBOX_MIN_SYSTEM_TIME);
    CHECK(XBOX_MIN_SYSTEM_TIME == xbox_filetime_from_unix(1'009'843'200));   // 2002-01-01
    CHECK(XBOX_BOOT_SYSTEM_TIME < XBOX_MIN_SYSTEM_TIME);                     // the launch date is not a valid current date

    printf("CMOS RTC\n");
    CmosState cmos;
    uint64_t clock = 0;
    cmos.device_clock = &clock;
    cmos.device_hz = 716'000;
    cmos.init();
    cmos.set_boot_time(xbox_filetime_from_unix(1709210096));   // 2024-02-29 12:34:56 UTC, a Thursday

    CHECK(cmos_read(cmos, 0x00) == 0x56);   // seconds
    CHECK(cmos_read(cmos, 0x02) == 0x34);   // minutes
    CHECK(cmos_read(cmos, 0x04) == 0x12);   // hours (24-hour mode)
    CHECK(cmos_read(cmos, 0x06) == 0x05);   // day of week, 1 = Sunday
    CHECK(cmos_read(cmos, 0x07) == 0x29);   // day
    CHECK(cmos_read(cmos, 0x08) == 0x02);   // month
    CHECK(cmos_read(cmos, 0x09) == 0x24);   // year
    CHECK(cmos_read(cmos, 0x7F) == 0x20);   // century (the Xbox kernel reads 0x7F)
    CHECK(cmos.regs[0x0D] & 0x80);          // valid RAM and time

    clock += cmos.device_hz;                // one second later
    CHECK(cmos_read(cmos, 0x00) == 0x57);

    // The guest can set the RTC; it keeps time from there.
    cmos_write(cmos, 0x00, 0x05);
    cmos_write(cmos, 0x02, 0x04);
    cmos_write(cmos, 0x04, 0x03);
    cmos_write(cmos, 0x07, 0x02);
    cmos_write(cmos, 0x08, 0x01);
    cmos_write(cmos, 0x09, 0x25);
    cmos_write(cmos, 0x7F, 0x20);
    CHECK(cmos_read(cmos, 0x00) == 0x05);
    CHECK(cmos_read(cmos, 0x02) == 0x04);
    CHECK(cmos_read(cmos, 0x04) == 0x03);
    CHECK(cmos_read(cmos, 0x07) == 0x02);
    CHECK(cmos_read(cmos, 0x08) == 0x01);
    CHECK(cmos_read(cmos, 0x09) == 0x25);
    clock += cmos.device_hz;
    CHECK(cmos_read(cmos, 0x00) == 0x06);

    printf("test_boot_clock: %s\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
