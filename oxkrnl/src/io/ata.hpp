// SPDX-License-Identifier: GPL-2.0-or-later
//
// oxkrnl - the open Xbox kernel.
//
// ATA (IDE) programmed-I/O on the primary channel, master drive (the Xbox
// fixed disk).  LBA28, 512-byte sectors, multi-sector PIO, polled (no IRQ) for now.  The
// register model follows xemu / Xermu's IDE device.
#pragma once

#include "../nbox.hpp"

constexpr ULONG ATA_SECTOR_SIZE = 512;

// Read/write `count` 512-byte sectors starting at absolute LBA `lba` to/from
// `buffer`.  Return FALSE on a device error or timeout (e.g. no disk present).
bool AtaReadSectors(ULONG lba, ULONG count, void* buffer);
bool AtaWriteSectors(ULONG lba, ULONG count, const void* buffer);
