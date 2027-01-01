// The HLE kernel call (hle_kernel.hpp), compiled once into xermu_machine.
// (hle_kernel.hpp needs the machine declared first, as bootstrap.hpp has it.)
#include "systems/microsoft/xbox/xbox.hpp"
#include "systems/microsoft/xbox/hle/hle_kernel.hpp"
#include "systems/microsoft/xbox/online_session.hpp"

namespace xbe {

// Kernel calls take guest time (hle_call_cost.hpp): as the heap says, and
// always when that is the default and the network is on (no free calls online).
static bool call_time_on(const XbeHeap& heap) {
    return heap.call_time || (HLE_CALL_TIME_DEFAULT && !systems::xbox::online_safe_allows("Free kernel calls"));
}

// The time queries a polling loop may be skipped on (Executor::hle_pure_call):
// results that change only with device ticks and no other effect.
// KeQueryPerformanceCounter is not one: it counts within a tick and moves on
// with each call.  (With call time on it costs most of a device tick, so a
// loop on it has no iterations to skip anyway.)
bool hle_pure_time_query(void* user, uint32_t ordinal, Executor::HlePureResult& out) {
    const auto& heap = *static_cast<const XbeHeap*>(user);
    if (ordinal == ORD_KeQueryInterruptTime) out = { heap.interrupt_time(), false, 0 };
    else if (ordinal == ORD_KeQueryPerformanceFrequency) out = { XBOX_ACPI_FREQUENCY, false, 0 };
    else if (ordinal == ORD_KeQuerySystemTime) out = { heap.system_time(), true, 1 };   // through its argument
    else return false;
    return true;
}

bool default_hle_handler(Executor& exec, uint32_t ordinal, void* user) {
    auto* heap = static_cast<XbeHeap*>(user);
    heap->ram_view = exec.phys;
    heap->ram_view_size = exec.ram_size;
    // The call's cycles, from its arguments as the caller left them, charged
    // once it returns, not each time its stub runs again to wait (the
    // handler moved EIP back to the stub's start, the MOV EAX 7 bytes before
    // it): device time after the INT, as for port I/O (charge_io_steps).
    // Cycle time only: the step model prices no instruction in cycles.
    uint64_t cycles = 0;
    const uint32_t eip = exec.ctx.eip;
    if (ordinal < HLE_CALL_COST_ORDINALS && exec.ctx.cycle_time && call_time_on(*heap)) {
        const int arg = hle_cost_size_arg(ordinal);
        cycles = hle_call_cycles(ordinal, arg >= 0 ? stack_arg(exec, arg) : 0);
    }
    const bool r = hle_handler_body(exec, ordinal, user);
    if (cycles && r && exec.ctx.eip != eip - 7) exec.io_steps_ += cycles;
    const uint32_t count = (uint32_t)(heap->objects.size() + heap->fs.handle_count() + heap->symlinks.size());
    const uint32_t pa = KDATA_ObpObjectHandleTable();
    if (pa + 4 <= exec.ram_size) memcpy(exec.phys + pa, &count, 4);
    return r;
}

} // namespace xbe
