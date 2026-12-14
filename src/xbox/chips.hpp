#pragma once
// chips.hpp — the generic chip models as the Xbox instantiates them: each
// bound to the device clock (device_clock.hpp).
#include "device_clock.hpp"
#include "acpi.hpp"
#include "ohci.hpp"
#include "pit.hpp"

namespace xbox {

using PitState  = Pit8254<DeviceClockRef>;
using AcpiState = McpxAcpi<DeviceClockRef>;
using OhciState = Ohci<DeviceClockRef>;
static_assert(OhciState::BIT_UNITS == 179 * 1024 && OhciState::STEP_UNITS == 3000 && OhciState::FRAME_TICKS == 716);

} // namespace xbox
