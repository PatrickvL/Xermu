#pragma once
// ---------------------------------------------------------------------------
// cmos.hpp — MC146818 CMOS/RTC emulation (ports 0x70-0x71).
//
// Provides enough emulation for nboxkrnl's HalpCalibrateStallExecution:
//   - Register select (port 0x70 write)
//   - Register read/write (port 0x71)
//   - The RTC date/time registers, kept in step with the emulated clock
//   - Periodic interrupt (register B bit 6) → IRQ 8 via PIC
// ---------------------------------------------------------------------------

#include "pic.hpp"
#include <cstdint>
#include <cstring>
#include <ctime>

namespace xbox {

struct CmosState {
    uint8_t  selected_reg = 0;
    uint8_t  regs[128]    = {};
    PicPair* pic          = nullptr;

    // The RTC is the console's real-time clock: titles and the XNet DHCP
    // stack read it (and KeQuerySystemTime) to date leases and certificates.
    // It follows the same device clock as the kernel, offset by the wall time
    // at boot, so a run does not depend on the host's clock after boot.
    const uint64_t* device_clock = nullptr;
    uint64_t device_hz        = 0;      // device ticks per second (0 = no clock)
    uint64_t boot_time        = 0;      // 100 ns units since 1601
    uint64_t last_rtc_second  = ~0ull;

    // Periodic interrupt timing (in tick callbacks).
    // When register B bit 6 is set, we count ticks and raise IRQ 8
    // after 'period_ticks' ticks.
    uint32_t period_ticks  = 0;   // 0 = disabled
    uint32_t tick_counter  = 0;

    static constexpr uint64_t kUnixEpochFiletime = 11644473600ull * 10'000'000ull;

    static uint8_t to_bcd(unsigned v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }
    static unsigned from_bcd(uint8_t v) { return (unsigned)(v >> 4) * 10 + (v & 0x0F); }

    // Howard Hinnant's days_from_civil and its inverse (days since 1970-01-01).
    static void civil_from_days(int64_t z, int& year, unsigned& month, unsigned& day) {
        z += 719468;
        const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
        const unsigned doe = (unsigned)(z - era * 146097);
        const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
        year = (int)(yoe + era * 400);
        const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
        const unsigned mp = (5 * doy + 2) / 153;
        day = doy - (153 * mp + 2) / 5 + 1;
        month = mp + (mp < 10 ? 3 : -9);
        year += (month <= 2);
    }

    static int64_t days_from_civil(int year, unsigned month, unsigned day) {
        year -= month <= 2;
        const int64_t era = (year >= 0 ? year : year - 399) / 400;
        const unsigned yoe = (unsigned)(year - era * 400);
        const unsigned doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
        const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
        return era * 146097 + (int64_t)doe - 719468;
    }

    uint64_t elapsed_100ns() const {
        if (!device_clock || !device_hz) return 0;
        const uint64_t t = *device_clock;
        return (t / device_hz) * 10'000'000ull +
               (t % device_hz) * 10'000'000ull / device_hz;
    }

    uint64_t now_filetime() const { return boot_time + elapsed_100ns(); }

    void write_time_fields(uint64_t filetime) {
        if (filetime < kUnixEpochFiletime) return;
        const uint64_t secs = filetime / 10'000'000ull;
        const int64_t unix_secs = (int64_t)(secs - 11644473600ull);
        int64_t days = unix_secs / 86400;
        int64_t sod = unix_secs % 86400;
        if (sod < 0) { sod += 86400; --days; }
        int year;
        unsigned month, day;
        civil_from_days(days, year, month, day);
        const unsigned hour = (unsigned)(sod / 3600);
        const unsigned minute = (unsigned)((sod / 60) % 60);
        const unsigned second = (unsigned)(sod % 60);
        unsigned weekday = (unsigned)((days + 4) % 7);   // 0 = Sunday
        if (days < 0) weekday = (unsigned)((weekday + 7) % 7);

        regs[0x00] = to_bcd(second);
        regs[0x02] = to_bcd(minute);
        if (regs[0x0B] & 0x02) {                          // 24-hour mode
            regs[0x04] = to_bcd(hour);
        } else {                                          // 12-hour mode
            unsigned h = hour % 12;
            if (h == 0) h = 12;
            regs[0x04] = (uint8_t)(to_bcd(h) | (hour >= 12 ? 0x80 : 0));
        }
        regs[0x06] = to_bcd(weekday + 1);                 // 1 = Sunday
        regs[0x07] = to_bcd(day);
        regs[0x08] = to_bcd(month);
        regs[0x09] = to_bcd((unsigned)year % 100);
        regs[0x32] = to_bcd((unsigned)year / 100);
    }

    void refresh_rtc() {
        const uint64_t now = now_filetime();
        if (now < kUnixEpochFiletime) return;
        const uint64_t sec = now / 10'000'000ull;
        if (sec == last_rtc_second) return;
        last_rtc_second = sec;
        write_time_fields(now);
    }

    // The wall time at boot (100 ns units since 1601, e.g. from the host
    // clock).  Real consoles keep their RTC set; titles and XNet reject a
    // clock before 2002, so zero is not a useful default.
    void set_boot_time(uint64_t filetime) {
        boot_time = filetime;
        last_rtc_second = ~0ull;
        refresh_rtc();
    }

    // A guest write to the time registers sets the clock: fold the written
    // fields into the boot offset so later reads continue from there.
    void update_base_from_rtc() {
        unsigned second = from_bcd(regs[0x00]);
        unsigned minute = from_bcd(regs[0x02]);
        unsigned hour = from_bcd(regs[0x04] & 0x7F);
        if (!(regs[0x0B] & 0x02)) {                       // 12-hour mode
            if (regs[0x04] & 0x80) hour = (hour % 12) + 12;
            else hour %= 12;
        }
        unsigned day = from_bcd(regs[0x07]);
        unsigned month = from_bcd(regs[0x08]);
        unsigned year2 = from_bcd(regs[0x09]);
        unsigned century = from_bcd(regs[0x32]);
        if (!century) century = 20;
        if (month < 1 || month > 12 || day < 1 || day > 31 ||
            hour > 23 || minute > 59 || second > 59) return;
        const int year = (int)(century * 100 + year2);
        const int64_t days = days_from_civil(year, month, day);
        const int64_t unix_secs = days * 86400 + hour * 3600 + minute * 60 + second;
        const uint64_t ft = (uint64_t)(unix_secs + 11644473600ll) * 10'000'000ull;
        const uint64_t elapsed = elapsed_100ns();
        boot_time = ft > elapsed ? ft - elapsed : 0;
        last_rtc_second = ~0ull;
    }

    static uint64_t host_filetime() {
        const std::time_t now = std::time(nullptr);
        return now > 0 ? (uint64_t)(now + 11644473600ll) * 10'000'000ull : kUnixEpochFiletime;
    }

    void init() {
        memset(regs, 0, sizeof(regs));
        // Default register A: divider = 010 (32.768 kHz), rate = 0110 (1024 Hz)
        regs[0x0A] = 0x26;
        // Default register B: 24h mode, BCD format
        regs[0x0B] = 0x02;
        // Default register D: VRT bit set (valid RAM and time)
        regs[0x0D] = 0x80;
        // A console's RTC is set; start at the host's wall time (HLE boots
        // override this with the same clock KeQuerySystemTime uses).
        set_boot_time(host_filetime());
    }

    // Called every tick callback (once per trace dispatch).
    // Returns true if IRQ 8 should be raised.
    bool tick() {
        if (period_ticks == 0) return false;
        if (++tick_counter >= period_ticks) {
            tick_counter = 0;
            // Set periodic interrupt flag in register C.
            regs[0x0C] |= 0x40;  // PF (periodic flag)
            regs[0x0C] |= 0x80;  // IRQF (interrupt request flag)
            return true;
        }
        return false;
    }

    // Compute period_ticks from register A rate bits.
    // Rate = bits [3:0] of register A.
    // Actual period = 1/(32768 >> (rate-1)) seconds.
    // We approximate in tick counts (1 tick ≈ 1 trace dispatch).
    void update_period() {
        bool periodic_enabled = (regs[0x0B] & 0x40) != 0;
        if (!periodic_enabled) {
            period_ticks = 0;
            tick_counter = 0;
            return;
        }
        uint8_t rate = regs[0x0A] & 0x0F;
        if (rate == 0) {
            period_ticks = 0;
            return;
        }
        // Rate 0x0D = 8 Hz → 125ms period.
        // In emulation, we fire quickly to avoid spin loops timing out.
        // Use a small fixed tick count to ensure the ISR fires before
        // the spin detector triggers (threshold = 32).
        // Smaller = faster calibration, but 8 is well under the 32 threshold.
        period_ticks = 8;
        tick_counter = 0;
    }
};

// Port 0x70 write: select CMOS register (and optionally disable NMI).
// Port 0x71 read/write: data register.

inline uint32_t cmos_io_read(uint16_t port, unsigned /*size*/, void* user) {
    auto* cmos = static_cast<CmosState*>(user);
    if (port == 0x70) return cmos->selected_reg;
    if (port == 0x71) {
        uint8_t reg = cmos->selected_reg & 0x7F;
        // Publish the current time in the RTC registers before reading one.
        if (reg <= 0x09 || reg == 0x32) cmos->refresh_rtc();
        uint8_t val = cmos->regs[reg];
        // Reading register C clears all flags (acknowledges interrupt).
        if (reg == 0x0C) cmos->regs[0x0C] = 0;
        return val;
    }
    return 0xFF;
}

inline void cmos_io_write(uint16_t port, uint32_t val, unsigned /*size*/, void* user) {
    auto* cmos = static_cast<CmosState*>(user);
    if (port == 0x70) {
        cmos->selected_reg = (uint8_t)(val & 0xFF);
        return;
    }
    if (port == 0x71) {
        uint8_t reg = cmos->selected_reg & 0x7F;
        cmos->regs[reg] = (uint8_t)(val & 0xFF);
        // Update periodic interrupt timing when A or B changes.
        if (reg == 0x0A || reg == 0x0B) {
            cmos->update_period();
        }
        if (reg <= 0x09 || reg == 0x32) {
            cmos->update_base_from_rtc();
        }
    }
}

} // namespace xbox
