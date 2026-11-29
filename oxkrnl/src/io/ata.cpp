// SPDX-License-Identifier: GPL-2.0-or-later
//
// oxkrnl - the open Xbox kernel.
//
// ATA programmed-I/O driver for the Xbox hard disk (primary IDE channel,
// master).  This replaces nboxkrnl's host-hypercall disk back end with real
// register access on 0x1F0-0x1F7 and the control port 0x3F6, as the console's
// southbridge presents them.  Reference: xemu hw/ide and Cromwell's IDE driver.
//
// The transfer is poll-based: each sector is read/written as its own LBA28
// command, so it does not depend on the drive's multi-sector sequencing.  An
// IRQ-driven path (IRQ 14) can replace the polling later.
#include "ata.hpp"

namespace {

constexpr USHORT ATA_IO_BASE  = 0x1F0;   // primary channel task-file registers
constexpr USHORT ATA_CTL_PORT = 0x3F6;   // primary channel device control / alt status

constexpr USHORT REG_DATA      = ATA_IO_BASE + 0;
constexpr USHORT REG_FEATURES  = ATA_IO_BASE + 1;
constexpr USHORT REG_SECTCOUNT = ATA_IO_BASE + 2;
constexpr USHORT REG_LBA_LOW   = ATA_IO_BASE + 3;
constexpr USHORT REG_LBA_MID   = ATA_IO_BASE + 4;
constexpr USHORT REG_LBA_HIGH  = ATA_IO_BASE + 5;
constexpr USHORT REG_DEVICE    = ATA_IO_BASE + 6;
constexpr USHORT REG_STATUS    = ATA_IO_BASE + 7;   // read
constexpr USHORT REG_COMMAND   = ATA_IO_BASE + 7;   // write

constexpr UCHAR CTL_NIEN = 0x02;   // device control: no INTRQ (this driver polls)

constexpr UCHAR STATUS_ERR = 0x01;
constexpr UCHAR STATUS_DRQ = 0x08;
constexpr UCHAR STATUS_DF  = 0x20;
constexpr UCHAR STATUS_BSY = 0x80;

constexpr UCHAR CMD_READ_SECTORS  = 0x20;
constexpr UCHAR CMD_WRITE_SECTORS = 0x30;
constexpr UCHAR CMD_FLUSH_CACHE   = 0xE7;

constexpr ULONG ATA_SPIN_LIMIT = 10'000'000;   // bound polling so a missing drive fails

// Wait until BSY clears.  Returns FALSE on timeout (no drive).
bool WaitNotBusy()
{
	for (ULONG i = 0; i < ATA_SPIN_LIMIT; ++i) {
		UCHAR status = inb(REG_STATUS);
		if (status == 0xFF) {
			return false;   // floating bus: no device
		}
		if (!(status & STATUS_BSY)) {
			return true;
		}
	}
	return false;
}

// Wait until the drive asserts DRQ (data ready) with BSY clear.  Returns FALSE
// on an error bit or timeout.
bool WaitDataRequest()
{
	for (ULONG i = 0; i < ATA_SPIN_LIMIT; ++i) {
		UCHAR status = inb(REG_STATUS);
		if (status == 0xFF) {
			return false;
		}
		if (status & STATUS_BSY) {
			continue;
		}
		if (status & (STATUS_ERR | STATUS_DF)) {
			return false;
		}
		if (status & STATUS_DRQ) {
			return true;
		}
	}
	return false;
}

// Program the task file for a one-sector LBA28 transfer and issue `command`.
bool IssueOneSector(ULONG lba, UCHAR command)
{
	if (!WaitNotBusy()) {
		return false;
	}
	outb(REG_DEVICE, (UCHAR)(0xE0 | ((lba >> 24) & 0x0F)));   // LBA, master
	outb(ATA_CTL_PORT, CTL_NIEN);   // polled: keep IRQ 14, which nothing acknowledges, quiet
	outb(REG_FEATURES, 0);
	outb(REG_SECTCOUNT, 1);
	outb(REG_LBA_LOW, (UCHAR)(lba & 0xFF));
	outb(REG_LBA_MID, (UCHAR)((lba >> 8) & 0xFF));
	outb(REG_LBA_HIGH, (UCHAR)((lba >> 16) & 0xFF));
	outb(REG_COMMAND, command);
	return true;
}

}  // namespace

bool AtaReadSectors(ULONG lba, ULONG count, void* buffer)
{
	USHORT* out = (USHORT*)buffer;
	for (ULONG s = 0; s < count; ++s) {
		if (!IssueOneSector(lba + s, CMD_READ_SECTORS)) {
			return false;
		}
		if (!WaitDataRequest()) {
			return false;
		}
		for (ULONG w = 0; w < ATA_SECTOR_SIZE / 2; ++w) {
			*out++ = inw(REG_DATA);
		}
	}
	return true;
}

bool AtaWriteSectors(ULONG lba, ULONG count, const void* buffer)
{
	const USHORT* in = (const USHORT*)buffer;
	for (ULONG s = 0; s < count; ++s) {
		if (!IssueOneSector(lba + s, CMD_WRITE_SECTORS)) {
			return false;
		}
		if (!WaitDataRequest()) {
			return false;
		}
		for (ULONG w = 0; w < ATA_SECTOR_SIZE / 2; ++w) {
			outw(REG_DATA, *in++);
		}
	}
	// Flush the drive's write cache; ignore the result (model is synchronous).
	if (WaitNotBusy()) {
		outb(REG_COMMAND, CMD_FLUSH_CACHE);
		WaitNotBusy();
	}
	return true;
}
