#pragma once
// ---------------------------------------------------------------------------
// xbox.hpp � Xbox physical address map + device stubs (umbrella header).
//
// Individual device headers live in src/systems/microsoft/xbox/.  This file includes them all
// so that existing consumers (test_runner.cpp, xbe_loader.hpp, main.cpp) can
// simply `#include "xbox.hpp"` and get everything.
// ---------------------------------------------------------------------------

#include "systems/microsoft/xbox/xbox_constants.hpp"
#include "systems/microsoft/xbox/nv2a.hpp"
#include "systems/microsoft/xbox/nv2a_thread.hpp"
#include "systems/microsoft/xbox/pgraph.hpp"
#include "chip/sound/mcpx_apu/mcpx_apu.hpp"
#include "devices/usb/xid_gamepad.hpp"
#include "systems/microsoft/xbox/ram_mirror.hpp"
#include "systems/microsoft/xbox/pci.hpp"
#include "systems/microsoft/xbox/smbus.hpp"
#include "systems/microsoft/xbox/chips.hpp"
#include "systems/microsoft/xbox/misc_io.hpp"
#include "systems/microsoft/xbox/xbox_system.hpp"
