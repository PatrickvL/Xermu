#pragma once
// device_clock.hpp — the device clock's units (no dependencies: device
// models and their host tests include it alone).
#include "core/device_time.hpp"
#include <cstdint>

namespace systems::inline microsoft::xbox {

// Device ticks per second of device time (the clock KeTickCount follows:
// 716 ticks per ms).
static constexpr uint32_t DEVICE_TICKS_PER_SECOND = 716'000;

// Cycles of a `hz` clock in device time `t` (exact, no drift; a clock that
// counts from this keeps time with the device clock, whatever its rate).
constexpr uint64_t device_time_cycles(DeviceTime t, uint64_t hz) {
    return (t / DEVICE_TICKS_PER_SECOND) * hz + (t % DEVICE_TICKS_PER_SECOND) * hz / DEVICE_TICKS_PER_SECOND;
}

// Within a tick the CPU counts device clock steps (Executor::tick_counter,
// tick_period of them per tick, about one 733 MHz cycle each).  A timer read
// by the CPU sees the time to the step: device time t and `sub` steps into
// the next tick.
static constexpr uint32_t DEVICE_STEPS_PER_TICK = 1024;
static constexpr uint64_t DEVICE_STEPS_PER_SECOND = uint64_t(DEVICE_TICKS_PER_SECOND) * DEVICE_STEPS_PER_TICK;
// Cycles of a `hz` clock at that point (device_time_cycles(t, hz) at sub 0).
constexpr uint64_t device_step_cycles(DeviceTime t, uint32_t sub, uint64_t hz) {
    const uint64_t s = t * DEVICE_STEPS_PER_TICK + (sub < DEVICE_STEPS_PER_TICK ? sub : DEVICE_STEPS_PER_TICK - 1);
    return (s / DEVICE_STEPS_PER_SECOND) * hz + (s % DEVICE_STEPS_PER_SECOND) * hz / DEVICE_STEPS_PER_SECOND;
}

// The device clock as a chip's `Clock` (chip_link.hpp): device time and the
// CPU's steps into the next tick (Executor::tick_counter), read in cycles
// of the chip's own clock, to the step.
struct DeviceClockRef {
    static constexpr uint64_t TICK_HZ = DEVICE_TICKS_PER_SECOND;
    static constexpr uint32_t STEPS   = DEVICE_STEPS_PER_TICK;
    const DeviceTime* time = nullptr;
    const uint32_t*   sub  = nullptr;
    explicit operator bool() const { return time != nullptr; }
    uint64_t cycles(uint64_t hz) const { return device_step_cycles(*time, sub ? *sub : 0, hz); }
    uint32_t step() const { return sub ? (*sub < STEPS ? *sub : STEPS - 1) : 0; }
};

} // namespace systems::xbox
