#pragma once
// chips.hpp — the generic chip models as the Xbox instantiates them: each
// bound to the device clock (device_clock.hpp).
#include "device_clock.hpp"
#include "acpi.hpp"
#include "pit.hpp"

namespace xbox {

using PitState  = Pit8254<DeviceClockRef>;
using AcpiState = McpxAcpi<DeviceClockRef>;

} // namespace xbox
