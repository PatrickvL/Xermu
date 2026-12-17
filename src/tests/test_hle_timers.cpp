// test_hle_timers.cpp — HLE kernel timers (hle_fire_timers in
// src/systems/microsoft/xbox/hle/hle_kernel.hpp): a timer set with KeSetTimer(Ex) is signaled
// in the expiration pass on the clock tick (1 ms) after the tick it fell due
// on, which takes every timer due by then (XbeHeap::timer_pass_at); its DPC
// is queued once with its routine and context, a one-shot timer is taken off
// (Inserted cleared) and a periodic one comes due again a period later.
#include "systems/microsoft/xbox/xbox.hpp"
#include "systems/microsoft/xbox/hle/hle_kernel.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

using namespace xbe;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

// Device ticks for `t100` units of 100 ns (rounded up).
static uint64_t ticks_for(uint64_t t100) {
    return (t100 * systems::xbox::DEVICE_TICKS_PER_SECOND + 9'999'999) / 10'000'000;
}

static uint32_t rd32(const std::vector<uint8_t>& ram, uint32_t a) {
    uint32_t v;
    memcpy(&v, ram.data() + a, 4);
    return v;
}

int main() {
    std::vector<uint8_t> ram(0x10000);
    XbeHeap heap;
    uint64_t clock = 0;
    heap.device_clock = &clock;

    constexpr uint32_t kOneShot = 0x1000, kPeriodic = 0x1100, kDpc = 0x2000;
    const uint32_t routine = 0x5000, context = 0x6000;
    memcpy(ram.data() + kDpc + 0x0C, &routine, 4);
    memcpy(ram.data() + kDpc + 0x10, &context, 4);
    ram[kOneShot + 3] = ram[kPeriodic + 3] = 1;          // Inserted (as KeSetTimer leaves it)
    heap.timers[kOneShot] = XbeHeap::Timer{30'000, 0, kDpc};       // due at 3 ms: its pass is at 4 ms
    heap.timers[kPeriodic] = XbeHeap::Timer{5'000, 20'000, 0};       // due at 0.5 ms: its pass is at 2 ms

    hle_fire_timers(heap, ram.data(), (uint32_t)ram.size(), XBOX_BOOT_SYSTEM_TIME);
    CHECK(rd32(ram, kOneShot + 4) == 0 && rd32(ram, kPeriodic + 4) == 0);
    CHECK(heap.pending_dpcs.empty());

    clock = ticks_for(19'000);                           // the periodic timer is due, its pass not yet
    hle_fire_timers(heap, ram.data(), (uint32_t)ram.size(), XBOX_BOOT_SYSTEM_TIME);
    CHECK(rd32(ram, kPeriodic + 4) == 0);

    clock = ticks_for(20'000);                           // the periodic timer's pass; the one-shot not due
    hle_fire_timers(heap, ram.data(), (uint32_t)ram.size(), XBOX_BOOT_SYSTEM_TIME);
    CHECK(rd32(ram, kPeriodic + 4) == 1 && rd32(ram, kOneShot + 4) == 0);
    CHECK(heap.timers.count(kPeriodic) && heap.timers[kPeriodic].due == 25'000);
    CHECK(heap.pending_dpcs.empty());

    clock = ticks_for(31'000);                           // the one-shot is due, its pass (4 ms) not yet
    memset(ram.data() + kPeriodic + 4, 0, 4);            // a synchronization wait consumed it
    hle_fire_timers(heap, ram.data(), (uint32_t)ram.size(), XBOX_BOOT_SYSTEM_TIME);
    CHECK(rd32(ram, kOneShot + 4) == 0 && heap.pending_dpcs.empty());

    clock = ticks_for(40'000);                           // one pass for both (due 2.5 and 3 ms)
    hle_fire_timers(heap, ram.data(), (uint32_t)ram.size(), XBOX_BOOT_SYSTEM_TIME);
    CHECK(rd32(ram, kOneShot + 4) == 1);
    CHECK(!heap.timers.count(kOneShot) && ram[kOneShot + 3] == 0);
    CHECK(rd32(ram, kPeriodic + 4) == 1 && heap.timers[kPeriodic].due == 45'000);
    CHECK(heap.pending_dpcs.size() == 1);                // no DPC on the periodic timer
    if (heap.pending_dpcs.size() == 1) {
        const PendingDpc& d = heap.pending_dpcs[0];
        CHECK(d.routine == routine && d.context == context && d.dpc_va == kDpc);
        // SystemArgument1/2: the system time it expired at.
        const uint64_t st = ((uint64_t)d.arg2 << 32) | d.timer_va;
        CHECK(st >= XBOX_BOOT_SYSTEM_TIME + 40'000 && st < XBOX_BOOT_SYSTEM_TIME + 40'200);
    }

    // Due at 20 and 21 ms: both fire in the pass on tick 21 (the measured
    // Complex 4627 kernel under Xermu does the same).
    heap.timers.clear();
    heap.pending_dpcs.clear();
    constexpr uint32_t kA = 0x1200, kB = 0x1300;
    heap.timers[kA] = XbeHeap::Timer{200'000, 0, 0};
    heap.timers[kB] = XbeHeap::Timer{210'000, 0, 0};
    clock = ticks_for(209'000);
    hle_fire_timers(heap, ram.data(), (uint32_t)ram.size(), XBOX_BOOT_SYSTEM_TIME);
    CHECK(rd32(ram, kA + 4) == 0 && rd32(ram, kB + 4) == 0);
    clock = ticks_for(210'000);
    hle_fire_timers(heap, ram.data(), (uint32_t)ram.size(), XBOX_BOOT_SYSTEM_TIME);
    CHECK(rd32(ram, kA + 4) == 1 && rd32(ram, kB + 4) == 1 && heap.timers.empty());

    printf("test_hle_timers: %s\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
