// SPDX-License-Identifier: GPL-2.0-or-later
//
// oxkrnl - the open Xbox kernel.
//
// The IDE channel object (data export IdexChannelObject) and the channel
// ownership the ATA and ATAPI drivers take around each command.
#pragma once

#include "../ke.h"

// Owns the channel for one command: waits for the other drivers' commands
// to finish, then starts the request through the channel object's
// StartPacketRoutine.  False if that routine did not take the request (a
// title replaced it to hold the channel, as XAPI does before it reboots):
// then the channel is not owned and the command must fail.
bool IdexAcquireChannel();
// Ends the command through the channel object's StartNextPacketRoutine and
// lets the next one start.
void IdexReleaseChannel();

void IdexInitializeChannel();   // once, before the first command

// The most one bus-master transfer moves (256 ATA sectors).
constexpr ULONG IDEX_MAX_DMA_BYTES = 128u << 10;

// Describes [Buffer, Buffer + Length) for the IDE bus master in the
// channel's descriptor table (call with the channel held) and returns the
// table's physical address; 0 if the buffer cannot be used: longer than
// IDEX_MAX_DMA_BYTES, not word aligned, or a page without a physical address.
ULONG IdexBuildPrdt(const void* Buffer, ULONG Length);

// A page-aligned buffer of IDEX_BOUNCE_BYTES the bus master can use, for
// transfers whose own buffer it cannot (an odd address): the drivers move
// those by DMA through it in pieces of that size and copy.  Allocated on
// first use with the channel held, freed when the channel is released;
// null if no page is free (PIO then).
constexpr ULONG IDEX_BOUNCE_BYTES = 4096;
UCHAR* IdexBounceBuffer();

// The end of a bus-master transfer (both drives, with the channel held).
// A data phase runs for milliseconds, so a caller that may wait (IRQL below
// DISPATCH_LEVEL, a thread that is neither the boot nor the idle thread) blocks on IRQ 14 instead of spinning on the status port:
// other threads run meanwhile, or the CPU idles.  IdexDmaArm before the bus
// master starts: INTRQ on, true when the caller may wait.  IdexDmaWait after:
// the status register once BSY is clear, 0xFF for no drive or a timeout;
// unarmed it runs Poll (the driver's own status spin) instead.  It turns
// INTRQ off again.
bool  IdexDmaArm();
UCHAR IdexDmaWait(bool Armed, UCHAR (*Poll)());
