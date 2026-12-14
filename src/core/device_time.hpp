#pragma once
// device_time.hpp — device time, in the machine's device ticks (no
// dependencies: the machine sets the tick rate, device_events.hpp counts in it).
#include <cstdint>

using DeviceTime = uint64_t;
