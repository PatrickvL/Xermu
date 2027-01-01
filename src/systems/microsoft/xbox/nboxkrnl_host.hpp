#pragma once
// ---------------------------------------------------------------------------
// nboxkrnl_host.hpp — Host-side I/O port handlers for nboxkrnl communication.
//
// nboxkrnl (the guest kernel) uses custom I/O ports 0x200–0x210 to talk to
// the host emulator.  This file implements the read/write callbacks for those
// ports: debug output, timing, machine type, abort, XBE path, ACPI timer,
// and file I/O packet submission/query (stubs until nboxkrnl_io.hpp).
// ---------------------------------------------------------------------------

#include "cpu/executor.hpp"
#include "cpu/log.hpp"
#include "nboxkrnl_io.hpp"
#include "core/device_events.hpp"
#include "device_clock.hpp"
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>

namespace nboxkrnl {

// I/O port assignments (must match nboxkrnl kernel.hpp).
enum HostPort : uint16_t {
    PORT_DBG_STR            = 0x200,
    PORT_MACHINE_TYPE       = 0x201,
    PORT_ABORT              = 0x202,
    PORT_CLOCK_INC_LOW      = 0x203,
    PORT_CLOCK_INC_HIGH     = 0x204,
    PORT_BOOT_TIME_MS       = 0x205,
    PORT_IO_START           = 0x206,
    PORT_IO_RETRY           = 0x207,
    PORT_IO_QUERY           = 0x208,
    // 0x209 unused
    PORT_IO_CHECK_ENQUEUE   = 0x20A,
    // 0x20B–0x20C unused
    PORT_XBE_PATH_LENGTH    = 0x20D,
    PORT_XBE_PATH_ADDR      = 0x20E,
    PORT_ACPI_TIME_LOW      = 0x20F,
    PORT_ACPI_TIME_HIGH     = 0x210,

    PORT_FIRST              = 0x200,
    PORT_LAST               = 0x210,
};

// Console type constants (same as nboxkrnl ConsoleType enum).
enum ConsoleType : uint32_t {
    CONSOLE_XBOX    = 0,
    CONSOLE_CHIHIRO = 1,
    CONSOLE_DEVKIT  = 2,
};

// ---------------------------------------------------------------------------
// Host state — timing, XBE path, pointer to executor.
// ---------------------------------------------------------------------------

struct HostState {
    // Timing state.
    std::chrono::steady_clock::time_point boot_time;
    uint64_t last_clock_100ns    = 0;
    uint64_t lost_clock_increment = 0;
    uint64_t cached_clock_increment = 0;
    uint64_t cached_tick_ms      = 0;
    bool     tick_ms_cached      = false;   // set by a 0x203 read, taken by the next 0x205 read
    uint64_t cached_acpi_time    = 0;

    // XBE launch path in Xbox format, e.g. "\Device\CdRom0\default.xbe".
    std::string xbe_path;

    // File I/O system (optional — set up separately via IoSystem::init).
    IoSystem* io = nullptr;

    // Back-pointer to the executor (for read/write_guest_block).
    Executor* exec = nullptr;

    // The machine's device clock (XboxHardware::device_time): the kernel's
    // clock (KeInterruptTime, KeSystemTime, KeTickCount) and the ACPI time
    // (the PM timer's count) run on it, so a host stall (a page fault, a
    // shader compile, the scheduler) moves none of them.  Null (port tests
    // without a machine): host time instead.
    const DeviceTime* device_clock = nullptr;
};

// The Xbox's ACPI PM timer rate (the MCPX's, not the PC's 3.579545 MHz).
static constexpr uint64_t XBOX_ACPI_HZ = 3'375'000;

// ---------------------------------------------------------------------------
// Clock increment calculation (matches nxbx kernel.cpp).
//
// The kernel's clock interrupt reads ports 0x203/0x204/0x205 in quick
// succession with interrupts disabled (HalpClockIsr, nboxkrnl's only
// reader of 0x205).  Port 0x203 computes the new increment; 0x204 and the
// next 0x205 return the values cached by that computation, so KeTickCount
// and the increments added to the kernel's times come from one reading of
// the clock.  A 0x205 read without a 0x203 before it reads the clock.
// ---------------------------------------------------------------------------

// Time since power-on in 100 ns units: device time, else host time.
static inline uint64_t since_boot_100ns(const HostState& s) {
    if (s.device_clock) return systems::xbox::device_time_cycles(*s.device_clock, 10'000'000);
    using namespace std::chrono;
    return uint64_t(duration_cast<microseconds>(steady_clock::now() - s.boot_time).count()) * 10;
}

static inline uint64_t calculate_clock_increment(HostState& s) {
    const uint64_t now = since_boot_100ns(s);
    s.lost_clock_increment += now - s.last_clock_100ns;
    s.last_clock_100ns = now;
    s.cached_tick_ms = now / 10000;
    s.tick_ms_cached = true;

    // Floor to nearest multiple of 10000 (= 1 ms clock tick).
    uint64_t actual = (s.lost_clock_increment / 10000) * 10000;
    s.lost_clock_increment -= actual;
    return actual;
}

// ---------------------------------------------------------------------------
// I/O port read callback.
// ---------------------------------------------------------------------------

inline uint32_t nboxkrnl_host_read(uint16_t port, unsigned /*size*/, void* user) {
    auto& s = *static_cast<HostState*>(user);

    switch (port) {
    case PORT_MACHINE_TYPE:
        return CONSOLE_XBOX;

    case PORT_CLOCK_INC_LOW:
        // First port read: compute the increment and cache it.
        s.cached_clock_increment = calculate_clock_increment(s);
        return static_cast<uint32_t>(s.cached_clock_increment);

    case PORT_CLOCK_INC_HIGH:
        return static_cast<uint32_t>(s.cached_clock_increment >> 32);

    case PORT_BOOT_TIME_MS: {
        const uint64_t ms = s.tick_ms_cached ? s.cached_tick_ms : since_boot_100ns(s) / 10000;
        s.tick_ms_cached = false;
        return static_cast<uint32_t>(ms);
    }

    case PORT_IO_CHECK_ENQUEUE:
        return (s.io && s.io->has_pending_packets) ? 1u : 0u;

    case PORT_XBE_PATH_LENGTH:
        return static_cast<uint32_t>(s.xbe_path.size());

    case PORT_ACPI_TIME_LOW: {
        // The ACPI time (3.375 MHz) and cache it for the high half: the
        // device PM timer's full count when the machine's clock is known,
        // else host time since boot.
        if (s.device_clock) {
            s.cached_acpi_time = systems::xbox::device_time_cycles(*s.device_clock, XBOX_ACPI_HZ);
        } else {
            using namespace std::chrono;
            const uint64_t us = duration_cast<microseconds>(steady_clock::now() - s.boot_time).count();
            s.cached_acpi_time = us * XBOX_ACPI_HZ / 1'000'000;
        }
        return static_cast<uint32_t>(s.cached_acpi_time);
    }

    case PORT_ACPI_TIME_HIGH:
        return static_cast<uint32_t>(s.cached_acpi_time >> 32);

    default:
        return 0;
    }
}

// ---------------------------------------------------------------------------
// I/O port write callback.
// ---------------------------------------------------------------------------

inline void nboxkrnl_host_write(uint16_t port, uint32_t val, unsigned /*size*/, void* user) {
    auto& s = *static_cast<HostState*>(user);

    switch (port) {
    case PORT_DBG_STR: {
        // Read up to 512 bytes of debug string from guest VA.
        char buf[512];
        memset(buf, 0, sizeof(buf));
        s.exec->read_guest_block(val, 512, buf);
        buf[511] = '\0';
        xlog::print(xlog::Level::info, "[nboxkrnl] %s", buf);
        break;
    }

    case PORT_ABORT:
        xlog::print(xlog::Level::error, "[nboxkrnl] ABORT requested\n");
        s.exec->ctx.halted = true;
        break;

    case PORT_IO_START:
        if (s.io) {
            s.io->submit_io_packet(val);
        } else {
            xlog::print(xlog::Level::info, "[nboxkrnl] IO_START: packet at VA 0x%08X (no I/O system)\n", val);
        }
        break;

    case PORT_IO_RETRY:
        if (s.io) s.io->flush_pending_packets();
        break;

    case PORT_IO_QUERY:
        if (s.io) {
            s.io->query_io_packet(val);
        }
        break;

    case PORT_XBE_PATH_ADDR:
        // Write the XBE path string to the guest VA.
        if (!s.xbe_path.empty()) {
            s.exec->write_guest_block(val,
                static_cast<uint32_t>(s.xbe_path.size()),
                s.xbe_path.c_str());
        }
        break;

    default:
        break;
    }
}

// ---------------------------------------------------------------------------
// Register all nboxkrnl host ports on an executor.
// ---------------------------------------------------------------------------

inline void register_host_ports(Executor& exec, HostState& state) {
    state.exec = &exec;
    state.boot_time = std::chrono::steady_clock::now();

    for (uint16_t p = PORT_FIRST; p <= PORT_LAST; ++p) {
        exec.register_io(p, nboxkrnl_host_read, nboxkrnl_host_write, &state, 0);   // emulator calls: no bus time
    }
}

} // namespace nboxkrnl
