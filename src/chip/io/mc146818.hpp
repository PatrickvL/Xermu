#pragma once
// ---------------------------------------------------------------------------
// mc146818.hpp — an MC146818-compatible CMOS/RTC (ports base+0, base+1),
// its RAM and extended bank as the chipset decodes them (the Bank trait).
// The MCPX's (McpxCmosBank): 256 bytes, port 0x72 selects any of them
// linearly, and the data still goes through port 0x71 (not a PC's 0x73;
// nxbx f28c410, from the CMOS accesses of a kernel dump).  The Xbox kernel
// marks the CMOS valid at bytes 0x10-0x6F and 0x80-0xFF.
//
// Follows the MC146818A data sheet in device time:
//   - time, alarm and date registers in BCD or binary (register B DM) and in
//     12- or 24-hour format, as written: changing the format bits does not
//     convert them, the next update counts on in the current format;
//   - one update cycle per second while the divider runs (register A DV =
//     010) and register B SET is clear; leaving divider reset starts the
//     first update cycle half a second later; UIP reads 1 from 244 us
//     before an update cycle (t_BUC) to its end, 1984 us later (t_UC at
//     32.768 kHz); the time registers and UF change at the end;
//   - update-ended (UF), alarm (AF, 0xC0-0xFF = don't care) and periodic
//     (PF) flags; IRQF and the IRQ 8 line follow (PF&PIE)|(AF&AIE)|(UF&UIE)
//     and reading register C clears them;
//   - the periodic rate taps the 32.768 kHz divider chain (register A RS):
//     rate n gives 2^(n-1) cycles (n >= 3), 1 and 2 give 128 and 256.
// The Xbox kernel reads the century from register 0x7F (nboxkrnl's
// HalpReadCmosTime); the update carries into it.
//
// Timing is event based: tick() only does work when a flag that can raise
// IRQ 8 is due; otherwise register reads bring the state up to date.
//
// Links (chip_link.hpp): the IRQ output is `irq`; the machine passes its
// clock as a tick count and rate (device_clock, device_hz).
// ---------------------------------------------------------------------------

#include "chip/chip_link.hpp"
#include <cstdint>
#include <cstring>
#include <ctime>

namespace chip {
inline namespace io {


// The MCPX's extended bank: offset 2 selects any of the 256 bytes, the data
// goes through offset 1.
struct McpxCmosBank {
    static constexpr uint32_t RAM_SIZE = 256;
    static constexpr uint16_t EXT_SELECT = 2;
};

template<class Bank>
struct Mc146818 {
    static_assert(Bank::RAM_SIZE == 256, "an 8-bit index reaches the RAM");
    static constexpr ChipInfo INFO = {"MC146818A", "Motorola", "MC146818A RTC and CMOS RAM"};
    // Register numbers.
    static constexpr uint8_t R_SEC = 0x00, R_SEC_ALARM = 0x01, R_MIN = 0x02, R_MIN_ALARM = 0x03,
                             R_HOUR = 0x04, R_HOUR_ALARM = 0x05, R_WDAY = 0x06, R_MDAY = 0x07,
                             R_MONTH = 0x08, R_YEAR = 0x09, R_A = 0x0A, R_B = 0x0B, R_C = 0x0C,
                             R_D = 0x0D, R_CENTURY = 0x7F;
    static constexpr uint8_t A_UIP = 0x80, B_SET = 0x80, B_PIE = 0x40, B_AIE = 0x20, B_UIE = 0x10,
                             B_DM = 0x04, B_24H = 0x02, C_IRQF = 0x80, C_PF = 0x40, C_AF = 0x20,
                             C_UF = 0x10, D_VRT = 0x80;
    static constexpr uint64_t RTC_HZ = 32768;

    uint8_t  selected_reg = 0;
    uint8_t  index        = 0;      // the byte port 0x71 reaches (0x70: 0-0x7F, 0x72: 0-0xFF)
    uint8_t  regs[Bank::RAM_SIZE] = {};
    IrqLine  irq;                   // the IRQ output

    // Device clock (the same one the kernel keeps time with).  The RTC
    // starts at the wall time of boot, so a run does not depend on the
    // host's clock after boot.
    const uint64_t* device_clock = nullptr;
    uint64_t device_hz   = 0;       // device ticks per second (0 = no clock)
    uint64_t boot_time   = 0;       // 100 ns units since 1601 (set_boot_time)

    uint64_t next_update = 0;       // device time of the next update cycle
    uint64_t div_phase   = 0;       // device time of a divider-chain second boundary, mod device_hz
    uint64_t pf_index    = 0;       // periodic periods counted (rtc_cycles / period)
    uint64_t next_event  = 0;       // tick(): nothing that can raise IRQ 8 is due before this
    bool     line        = false;   // IRQ 8 level as last driven

    static constexpr uint64_t kUnixEpochFiletime = 11644473600ull * 10'000'000ull;
    static constexpr uint64_t NEVER = ~0ull;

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

    uint64_t now() const { return device_clock ? *device_clock : 0; }
    bool running() const { return device_hz && (regs[R_A] & 0x70) == 0x20; }   // DV = 010
    bool updating() const { return running() && !(regs[R_B] & B_SET); }
    // UIP: t_BUC (244 us) before the update cycle and through it (t_UC,
    // 1984 us); next_update is the cycle's end, where the registers change.
    uint64_t uc_ticks() const { return (device_hz * 1984 + 999'999) / 1'000'000; }           // 1984 us
    uint64_t uip_ticks() const { return (device_hz * (244 + 1984) + 999'999) / 1'000'000; }  // 2228 us

    // ---- register formats -------------------------------------------------
    bool binary() const { return regs[R_B] & B_DM; }
    unsigned get(uint8_t r) const { return binary() ? regs[r] : from_bcd(regs[r]); }
    void put(uint8_t r, unsigned v) { regs[r] = binary() ? uint8_t(v) : to_bcd(v); }
    unsigned get_hour24() const {
        const uint8_t h = regs[R_HOUR];
        if (regs[R_B] & B_24H) return get(R_HOUR);
        const unsigned h12 = binary() ? (h & 0x7F) : from_bcd(h & 0x7F);
        return (h12 % 12) + ((h & 0x80) ? 12 : 0);
    }
    void put_hour24(unsigned h) {
        if (regs[R_B] & B_24H) { put(R_HOUR, h); return; }
        unsigned h12 = h % 12;
        if (h12 == 0) h12 = 12;
        regs[R_HOUR] = uint8_t((binary() ? h12 : to_bcd(h12)) | (h >= 12 ? 0x80 : 0));
    }
    unsigned get_century() const { return binary() ? regs[R_CENTURY] : from_bcd(regs[R_CENTURY]); }
    void put_century(unsigned c) { regs[R_CENTURY] = binary() ? uint8_t(c) : to_bcd(c); }

    static unsigned days_in_month(unsigned month, unsigned year2) {
        static const uint8_t d[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        if (month < 1 || month > 12) return 31;
        return d[month - 1] + (month == 2 && year2 % 4 == 0 ? 1 : 0);
    }

    // One update cycle's count: seconds up to the century.
    void count_one_second() {
        unsigned s = get(R_SEC) + 1;
        if (s < 60) { put(R_SEC, s); return; }
        put(R_SEC, 0);
        unsigned m = get(R_MIN) + 1;
        if (m < 60) { put(R_MIN, m); return; }
        put(R_MIN, 0);
        unsigned h = get_hour24() + 1;
        if (h < 24) { put_hour24(h); return; }
        put_hour24(0);
        const unsigned w = get(R_WDAY);
        put(R_WDAY, w >= 7 ? 1 : w + 1);
        const unsigned year2 = get(R_YEAR);
        unsigned d = get(R_MDAY) + 1;
        if (d <= days_in_month(get(R_MONTH), year2)) { put(R_MDAY, d); return; }
        put(R_MDAY, 1);
        unsigned mo = get(R_MONTH) + 1;
        if (mo <= 12) { put(R_MONTH, mo); return; }
        put(R_MONTH, 1);
        if (year2 < 99) { put(R_YEAR, year2 + 1); return; }
        put(R_YEAR, 0);
        put_century(get_century() + 1);
    }

    bool alarm_matches() const {
        auto ok = [&](uint8_t alarm, uint8_t time) {
            return (regs[alarm] & 0xC0) == 0xC0 || regs[alarm] == regs[time];
        };
        return ok(R_SEC_ALARM, R_SEC) && ok(R_MIN_ALARM, R_MIN) && ok(R_HOUR_ALARM, R_HOUR);
    }

    // The registers as a time (seconds since 1970), or false if they do not
    // hold a valid time.
    bool registers_to_unix(int64_t& out) const {
        const unsigned s = get(R_SEC), m = get(R_MIN), h = get_hour24();
        const unsigned d = get(R_MDAY), mo = get(R_MONTH), y = get(R_YEAR), c = get_century();
        if (s > 59 || m > 59 || h > 23 || mo < 1 || mo > 12 || d < 1 || d > days_in_month(mo, y) ||
            y > 99 || c > 99)
            return false;
        out = days_from_civil(int(c * 100 + y), mo, d) * 86400 + h * 3600 + m * 60 + s;
        return true;
    }
    void unix_to_registers(int64_t unix_secs) {
        int64_t days = unix_secs / 86400;
        int64_t sod = unix_secs % 86400;
        if (sod < 0) { sod += 86400; --days; }
        int year;
        unsigned month, day;
        civil_from_days(days, year, month, day);
        put(R_SEC, unsigned(sod % 60));
        put(R_MIN, unsigned(sod / 60 % 60));
        put_hour24(unsigned(sod / 3600));
        put(R_WDAY, unsigned(((days % 7) + 7 + 4) % 7) + 1);   // 1 = Sunday
        put(R_MDAY, day);
        put(R_MONTH, month);
        put(R_YEAR, unsigned(year % 100));
        put_century(unsigned(year / 100));
    }

    // n update cycles: count n seconds, set UF, and AF if the alarm matched
    // after any of them (an alarm repeats at most daily, so only the last
    // day of a long gap is checked second by second).
    void run_updates(uint64_t n) {
        if (!n) return;
        const uint64_t step_by_step = n < 86400 ? n : 86400;
        uint64_t skip = n - step_by_step;
        if (skip) {
            int64_t t;
            if (registers_to_unix(t)) {
                // The day of week counts on from its own value (it may
                // not match the date).
                const unsigned wday = get(R_WDAY);
                const int64_t t2 = t + int64_t(skip);
                auto day_of = [](int64_t x) { return x >= 0 ? x / 86400 : -((-x + 86399) / 86400); };
                const uint64_t days = uint64_t(day_of(t2) - day_of(t));   // midnights passed
                unix_to_registers(t2);
                put(R_WDAY, unsigned((wday + 6 + days % 7) % 7) + 1);
            } else {
                for (; skip; --skip) count_one_second();
            }
        }
        bool alarm = false;
        for (uint64_t i = 0; i < step_by_step; ++i) {
            count_one_second();
            if (alarm_matches()) alarm = true;
        }
        regs[R_C] |= C_UF | (alarm ? C_AF : 0);
    }

    // 32.768 kHz divider-chain cycles at device time t (origin arbitrary,
    // aligned to the divider's seconds).
    uint64_t rtc_cycles(uint64_t t) const {
        const uint64_t x = t + device_hz - div_phase;
        return (x / device_hz) * RTC_HZ + (x % device_hz) * RTC_HZ / device_hz;
    }
    uint64_t periodic_cycles() const {
        const unsigned rs = regs[R_A] & 0x0F;
        if (rs == 0) return 0;
        if (rs <= 2) return rs == 1 ? 128 : 256;
        return uint64_t(1) << (rs - 1);
    }

    // Bring flags and time up to device time t.
    void sync(uint64_t t) {
        if (!running()) return;
        if (const uint64_t p = periodic_cycles()) {
            const uint64_t idx = rtc_cycles(t) / p;
            if (idx != pf_index) { pf_index = idx; regs[R_C] |= C_PF; }
        }
        if (t >= next_update) {
            const uint64_t n = (t - next_update) / device_hz + 1;
            next_update += n * device_hz;
            if (!(regs[R_B] & B_SET)) run_updates(n);
        }
    }

    // IRQF and the IRQ 8 line from the flags; returns true on a rising edge.
    bool update_irq() {
        const uint8_t b = regs[R_B], c = regs[R_C];
        if (((c & C_PF) && (b & B_PIE)) || ((c & C_AF) && (b & B_AIE)) || ((c & C_UF) && (b & B_UIE)))
            regs[R_C] |= C_IRQF;
        const bool want = regs[R_C] & C_IRQF;
        const bool rose = want && !line;
        line = want;
        return rose;
    }

    // When tick() next has something that can raise IRQ 8.
    void schedule() {
        next_event = NEVER;
        if (!running() || line) return;   // a raised line stays up until register C is read
        const uint8_t b = regs[R_B];
        if ((b & B_PIE) && periodic_cycles()) {
            const uint64_t p = periodic_cycles();
            const uint64_t target = (pf_index + 1) * p;                       // rtc_cycles to reach
            const uint64_t x = (target * device_hz + RTC_HZ - 1) / RTC_HZ;    // ceil
            const uint64_t t = x + div_phase - device_hz;
            if (t < next_event) next_event = t;
        }
        if ((b & (B_AIE | B_UIE)) && !(b & B_SET) && next_update < next_event) next_event = next_update;
    }

    // ---- set-up -----------------------------------------------------------
    // The wall time at boot (100 ns units since 1601).  Real consoles keep
    // their RTC set; titles and XNet reject a clock before 2002, so zero is
    // not a useful default.  The next update falls on the next whole second.
    void set_boot_time(uint64_t filetime) {
        boot_time = filetime < kUnixEpochFiletime ? kUnixEpochFiletime : filetime;
        unix_to_registers(int64_t(boot_time / 10'000'000ull) - 11644473600ll);
        if (!device_hz) return;
        const uint64_t frac = boot_time % 10'000'000ull;
        const uint64_t t = now();
        next_update = t + ((10'000'000ull - frac) * device_hz + 9'999'999ull) / 10'000'000ull;
        // The divider's second boundary: half a second before an update
        // cycle starts (as after divider reset, below).
        div_phase = (next_update + device_hz + device_hz / 2 - uc_ticks()) % device_hz;
        if (const uint64_t p = periodic_cycles()) pf_index = rtc_cycles(t) / p;
        schedule();
    }

    // The kernel's "CMOS valid" mark (nboxkrnl's HalpSetCmosAsValid, written
    // by NtSetSystemTime): 0x55, 0xAA, ... over bytes 0x10-0x6F and 0x80-0xFF.
    void set_valid() {
        for (unsigned i = 0x10; i < 0x100; ++i)
            if (i < 0x70 || i >= 0x80) regs[i] = (i & 1) ? 0xAA : 0x55;
    }

    static uint64_t host_filetime() {
        const std::time_t t = std::time(nullptr);
        return t > 0 ? (uint64_t)(t + 11644473600ll) * 10'000'000ull : kUnixEpochFiletime;
    }

    void init() {
        memset(regs, 0, sizeof(regs));
        regs[R_A] = 0x26;   // 32.768 kHz time base, 1024 Hz periodic rate
        regs[R_B] = B_24H;  // 24-hour, BCD
        regs[R_D] = D_VRT;  // valid RAM and time
        line = false;
        // A console's RTC is set; start at the host's wall time (HLE boots
        // override this with the same clock KeQuerySystemTime uses).
        set_boot_time(host_filetime());
    }

    // Every device tick.  Returns true when the IRQ output rises.
    bool tick() {
        const uint64_t t = now();
        if (t < next_event) return false;
        sync(t);
        const bool rose = update_irq();
        if (rose) irq.raise();
        schedule();
        return rose;
    }

    // ---- guest access -----------------------------------------------------
    uint8_t read(uint8_t reg) {
        const uint64_t t = now();
        sync(t);
        uint8_t v = regs[reg];
        switch (reg) {
        case R_A:
            v &= uint8_t(~A_UIP);
            if (updating() && t + uip_ticks() >= next_update) v |= A_UIP;
            break;
        case R_C:
            update_irq();
            v = regs[R_C];
            regs[R_C] = 0;
            if (line) {
                line = false;
                irq.lower();
            }
            schedule();
            break;
        default:
            break;
        }
        return v;
    }

    void write(uint8_t reg, uint8_t val) {
        const uint64_t t = now();
        sync(t);
        switch (reg) {
        case R_A: {
            const bool was_running = running();
            const uint8_t old_rs = regs[R_A] & 0x0F;
            regs[R_A] = uint8_t((val & 0x7F) | (regs[R_A] & A_UIP));
            if (running() && !was_running) {         // out of divider reset
                div_phase = t % (device_hz ? device_hz : 1);
                next_update = t + device_hz / 2 + uc_ticks();   // the first update cycle starts half a second later
            }
            if (running() && (!was_running || (val & 0x0F) != old_rs)) {
                if (const uint64_t p = periodic_cycles()) pf_index = rtc_cycles(t) / p;
            }
            break;
        }
        case R_B:
            if (val & B_SET) val &= uint8_t(~B_UIE);   // SET clears UIE
            regs[R_B] = val;
            break;
        case R_C:
        case R_D:
            break;                                     // read only
        default:
            regs[reg] = val;
            break;
        }
        if (update_irq()) irq.raise();
        schedule();
    }

    // Port offsets from the base (0x70): 0 write: select a register (bit 7:
    // NMI mask).  1 read/write: the selected register.  Bank::EXT_SELECT
    // write: select any byte of the RAM (data through offset 1).
    static uint32_t io_read(uint16_t port, unsigned /*size*/, void* user) {
        auto* cmos = static_cast<Mc146818*>(user);
        switch (port & 3) {
        case 0:  return cmos->selected_reg;
        case 1:  return cmos->read(cmos->index);
        default: return 0xFF;
        }
    }

    static void io_write(uint16_t port, uint32_t val, unsigned /*size*/, void* user) {
        auto* cmos = static_cast<Mc146818*>(user);
        switch (port & 3) {
        case 0:
            cmos->selected_reg = (uint8_t)(val & 0xFF);
            cmos->index = (uint8_t)(val & 0x7F);
            break;
        case 1: cmos->write(cmos->index, (uint8_t)(val & 0xFF)); break;
        case Bank::EXT_SELECT: cmos->index = (uint8_t)(val & 0xFF); break;
        }
    }
};

// Save states (doc/design/save-states.md).  Not irq, device_clock and
// device_hz, the links and rate the machine sets up.
template<class Ar, class Bank> void state(Ar& ar, Mc146818<Bank>& m) {
    ar(m.selected_reg, m.index, m.regs, m.boot_time, m.next_update, m.div_phase, m.pf_index, m.next_event, m.line);
}

} // namespace io
} // namespace chip
