// SPDX-License-Identifier: GPL-2.0-or-later
//
// oxkrnl - the open Xbox kernel.
//
// ATA (IDE) transfers on the primary channel, master drive (the Xbox
// fixed disk).  LBA28, 512-byte sectors, bus-master DMA (PIO as the fallback), polled.  The
// register model follows xemu / Xermu's IDE device.
#pragma once

#include "../ke.h"

constexpr ULONG ATA_SECTOR_SIZE = 512;

// Read/write `count` 512-byte sectors starting at absolute LBA `lba` to/from
// `buffer`.  Return false on a device error or timeout (e.g. no disk present).
bool AtaReadSectors(ULONG lba, ULONG count, void* buffer);
bool AtaWriteSectors(ULONG lba, ULONG count, const void* buffer);
bool AtaFlushCache();              // FLUSH CACHE: the drive's write cache to the media
bool AtaIdentify(USHORT* words);   // IDENTIFY DEVICE, 256 words
void AtaSelectTransferModes();     // at init: each drive's fastest Ultra DMA mode
