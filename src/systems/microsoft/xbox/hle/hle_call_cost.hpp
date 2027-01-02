// hle_call_cost.hpp — the guest time an HLE kernel call takes
// (doc/design/hle-call-guest-time.md).
//
// Under HLE a kernel call runs on the host: without a charge no guest time
// passes while it runs, where a console runs retail kernel code for it.  Each
// call that returns to its caller is charged the CPU cycles the retail
// kernel's export took in a measuring run (tools/gen_hle_call_costs.py):
// base cycles, plus for the few exports whose work follows a size argument
// (copies, fills, compares, file reads and writes) cycles per KiB of it.
// A call that blocks is charged once, when it returns: the wait itself is
// the scheduler's (blocked ticks), only the CPU part is charged here.
//
// The table holds numbers only (hle_call_costs.inc, generated); ordinals
// the measuring runs never saw carry their family's median, marked
// unmeasured.  The cycles are cycle-time cycles (src/cpu/cycle_cost.hpp),
// as accurate as its P6 table, which is not yet calibrated against hardware.
#pragma once
#include <cstdint>
#include <cstdlib>

namespace xbe {

// On by default (since 2027-01-02, after a census of 17 in-game titles and an
// A/B/B/A recheck of its outliers); XERMU_HLE_CALL_TIME=0 turns it off.
// Turning it off while online goes through online_safe_allows
// (default_hle_handler): free kernel calls run loading and frame loops faster
// than a console.
inline constexpr bool HLE_CALL_TIME_DEFAULT = true;

// XERMU_HLE_CALL_TIME=1 or 0 in the environment, else the default.
inline bool hle_call_time_from_env() {
    const char* e = std::getenv("XERMU_HLE_CALL_TIME");
    return e && (*e == '0' || *e == '1') ? *e == '1' : HLE_CALL_TIME_DEFAULT;
}

struct HleCallCost {
    uint32_t base;      // cycles
    uint32_t per_kib;   // cycles per 1024 units of the size argument (hle_cost_size_arg)
    bool     measured;  // false: the family's median
};

// The stack argument (0-based) whose size the export's work follows, or -1.
constexpr int hle_cost_size_arg(uint32_t ordinal) {
    switch (ordinal) {
    case 219: case 236: return 6;   // NtReadFile, NtWriteFile: Length
    case 268: return 2;             // RtlCompareMemory: Length
    case 269: return 1;             // RtlCompareMemoryUlong: Length
    case 284: case 285: return 1;   // RtlFillMemory, RtlFillMemoryUlong: Length
    case 298: return 2;             // RtlMoveMemory: Length
    case 320: return 1;             // RtlZeroMemory: Length
    default: return -1;
    }
}

inline constexpr uint32_t HLE_CALL_COST_ORDINALS = 379;   // ordinals 0..378 (0 unused)
inline constexpr HleCallCost HLE_CALL_COSTS[HLE_CALL_COST_ORDINALS] = {
#include "hle_call_costs.inc"
};

// The cycles of one call of `ordinal` whose size argument is `size` (0 for
// exports without one).
constexpr uint64_t hle_call_cycles(uint32_t ordinal, uint32_t size) {
    if (ordinal >= HLE_CALL_COST_ORDINALS) return 0;
    const HleCallCost& c = HLE_CALL_COSTS[ordinal];
    return c.base + (uint64_t(c.per_kib) * size >> 10);
}

} // namespace xbe
