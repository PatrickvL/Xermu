// Disc and hard disk bytes moved, for the frontend's activity overlay:
// counted where the data moves, the HLE file calls (hle_fs.hpp) and the
// IDE drives under a guest kernel (ata_controller.hpp).  S0Counter: a relaxed load
// and store, one writer at a time (the machine's CPU or IDE thread); only
// rates are read from them.
#pragma once

#include "core/s0_counter.hpp"

namespace systems::inline microsoft::xbox::io_activity {

inline S0Counter dvd_read, hdd_read, hdd_write;

} // namespace systems::xbox::io_activity
