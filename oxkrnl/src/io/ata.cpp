// SPDX-License-Identifier: GPL-2.0-or-later
//
// oxkrnl - the open Xbox kernel.
//
// ATA programmed-I/O driver for the Xbox hard disk (primary IDE channel,
// master).  This replaces nboxkrnl's host-hypercall disk back end with real
// register access on 0x1F0-0x1F7 and the control port 0x3F6, as the console's
// southbridge presents them.  Reference: xemu hw/ide and Cromwell's IDE driver.
//
// One LBA28 command moves up to 256 sectors.  Transfers go through the IDE
// bus master (BAR4 at 0xFF60, primary channel at +0) with READ DMA / WRITE
// DMA: a physical region descriptor table built from the buffer's pages,
// then the command, then the bus master started.  Its end is awaited through
// IRQ 14 where the caller may wait (IdexDmaWait), polled (BSY clear)
// otherwise; PIO commands poll.  A buffer that is not word aligned or has
// a page without a physical address falls back to PIO (READ/WRITE SECTORS,
// a DRQ block per 512-byte sector).  At init each drive on the channel gets
// its fastest Ultra DMA mode (AtaSelectTransferModes); only the emulated
// drives have run this so far.
#include "ata.hpp"
#include "idex.hpp"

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

constexpr UCHAR X_STATUS_ERR = 0x01;
constexpr UCHAR X_STATUS_DRQ = 0x08;
constexpr UCHAR X_STATUS_DF  = 0x20;
constexpr UCHAR X_STATUS_BSY = 0x80;

constexpr UCHAR CMD_READ_SECTORS  = 0x20;
constexpr UCHAR CMD_WRITE_SECTORS = 0x30;
constexpr UCHAR CMD_FLUSH_CACHE   = 0xE7;
constexpr UCHAR CMD_READ_DMA      = 0xC8;
constexpr UCHAR CMD_IDENTIFY      = 0xEC;
constexpr UCHAR CMD_WRITE_DMA     = 0xCA;

// Bus master registers of the primary channel.
constexpr USHORT BM_COMMAND = 0xFF60;
constexpr USHORT BM_STATUS  = 0xFF62;
constexpr USHORT BM_PRDT    = 0xFF64;
constexpr UCHAR BM_CMD_START   = 0x01;
constexpr UCHAR BM_CMD_TO_RAM  = 0x08;   // the bus master writes memory (a disk read)
constexpr UCHAR BM_STAT_ERROR  = 0x02;
constexpr UCHAR BM_STAT_IRQ    = 0x04;

constexpr ULONG ATA_SPIN_LIMIT = 10'000'000;
constexpr ULONG ATA_MAX_SECTORS = 256;   // per command (a sector count of 0)   // bound polling so a missing drive fails

// Wait until BSY clears.  Returns false on timeout (no drive).
bool WaitNotBusy()
{
	for (ULONG i = 0; i < ATA_SPIN_LIMIT; ++i) {
		UCHAR status = inb(REG_STATUS);
		if (status == 0xFF) {
			return false;   // floating bus: no device
		}
		if (!(status & X_STATUS_BSY)) {
			return true;
		}
	}
	return false;
}

// Wait until the drive asserts DRQ (data ready) with BSY clear.  Returns false
// on an error bit or timeout.
bool WaitDataRequest()
{
	for (ULONG i = 0; i < ATA_SPIN_LIMIT; ++i) {
		UCHAR status = inb(REG_STATUS);
		if (status == 0xFF) {
			return false;
		}
		if (status & X_STATUS_BSY) {
			continue;
		}
		if (status & (X_STATUS_ERR | X_STATUS_DF)) {
			return false;
		}
		if (status & X_STATUS_DRQ) {
			return true;
		}
	}
	return false;
}

// Program the task file for an LBA28 transfer of `count` sectors (1-256;
// 256 is written as 0) and issue `command`.
bool IssueCommand(ULONG lba, ULONG count, UCHAR command)
{
	if (!WaitNotBusy()) {
		return false;
	}
	outb(REG_DEVICE, (UCHAR)(0xE0 | ((lba >> 24) & 0x0F)));   // LBA, master
	outb(ATA_CTL_PORT, CTL_NIEN);   // polled: keep IRQ 14, which nothing acknowledges, quiet
	outb(REG_FEATURES, 0);
	outb(REG_SECTCOUNT, (UCHAR)(count & 0xFF));
	outb(REG_LBA_LOW, (UCHAR)(lba & 0xFF));
	outb(REG_LBA_MID, (UCHAR)((lba >> 8) & 0xFF));
	outb(REG_LBA_HIGH, (UCHAR)((lba >> 16) & 0xFF));
	outb(REG_COMMAND, command);
	return true;
}

// One READ DMA or WRITE DMA of `count` sectors (1-256).  Returns 1 on
// success, 0 on a device error, -1 when the buffer cannot be described (the
// caller uses PIO then).
int DmaTransfer(ULONG lba, ULONG count, const void* buffer, bool write)
{
	const ULONG bytes = count * ATA_SECTOR_SIZE;
	ULONG prdt = IdexBuildPrdt(buffer, bytes);
	UCHAR* bounce = !prdt && bytes <= IDEX_BOUNCE_BYTES ? IdexBounceBuffer() : nullptr;
	if (bounce) {
		// An odd buffer: DMA through the channel's bounce buffer.
		if (write) {
			memcpy(bounce, buffer, bytes);
		}
		if (!(prdt = IdexBuildPrdt(bounce, bytes))) {
			return -1;
		}
		const int r = DmaTransfer(lba, count, bounce, write);
		if (r > 0 && !write) {
			memcpy(const_cast<void*>(buffer), bounce, bytes);
		}
		return r;
	}
	if (!prdt) {
		return -1;
	}
	const UCHAR dir = write ? 0 : BM_CMD_TO_RAM;
	outb(BM_COMMAND, dir);   // stopped
	outl(BM_PRDT, prdt);
	outb(BM_STATUS, inb(BM_STATUS) | BM_STAT_ERROR | BM_STAT_IRQ);   // clear both, keep the capability bits
	if (!IssueCommand(lba, count, write ? CMD_WRITE_DMA : CMD_READ_DMA)) {
		return 0;
	}
	const bool armed = IdexDmaArm();
	outb(BM_COMMAND, dir | BM_CMD_START);
	const UCHAR status = IdexDmaWait(armed, [] { return WaitNotBusy() ? inb(REG_STATUS) : (UCHAR)0xFF; });
	const bool ok = status != 0xFF;
	const UCHAR bm = inb(BM_STATUS);
	outb(BM_COMMAND, dir);
	return ok && !(status & (X_STATUS_ERR | X_STATUS_DF | X_STATUS_DRQ)) && !(bm & BM_STAT_ERROR) ? 1 : 0;
}

bool ReadSectors(ULONG lba, ULONG count, void* buffer)
{
	// One command per 256 sectors: READ DMA, or READ SECTORS (the drive
	// raises DRQ once per sector) when the buffer cannot be used for DMA.
	USHORT* out = (USHORT*)buffer;
	// An odd buffer goes through the bounce page, a page at a time.
	const ULONG most = ((ULONG)buffer & 1) ? IDEX_BOUNCE_BYTES / ATA_SECTOR_SIZE : ATA_MAX_SECTORS;
	while (count) {
		ULONG n = count < most ? count : most;
		int dma = DmaTransfer(lba, n, out, false);
		if (dma == 0) {
			return false;
		}
		if (dma > 0) {
			out += n * (ATA_SECTOR_SIZE / 2);
			lba += n;
			count -= n;
			continue;
		}
		if (!IssueCommand(lba, n, CMD_READ_SECTORS)) {
			return false;
		}
		for (ULONG s = 0; s < n; ++s) {
			if (!WaitDataRequest()) {
				return false;
			}
			insw(REG_DATA, out, ATA_SECTOR_SIZE / 2);
			out += ATA_SECTOR_SIZE / 2;
		}
		lba += n;
		count -= n;
	}
	return true;
}

bool WriteSectors(ULONG lba, ULONG count, const void* buffer)
{
	// One command per 256 sectors: WRITE DMA, or WRITE SECTORS (a DRQ block
	// per sector, then the drive takes it (BSY) and asks for the next).
	const USHORT* in = (const USHORT*)buffer;
	const ULONG most = ((ULONG)buffer & 1) ? IDEX_BOUNCE_BYTES / ATA_SECTOR_SIZE : ATA_MAX_SECTORS;
	while (count) {
		ULONG n = count < most ? count : most;
		int dma = DmaTransfer(lba, n, in, true);
		if (dma == 0) {
			return false;
		}
		if (dma > 0) {
			in += n * (ATA_SECTOR_SIZE / 2);
			lba += n;
			count -= n;
			continue;
		}
		if (!IssueCommand(lba, n, CMD_WRITE_SECTORS)) {
			return false;
		}
		for (ULONG s = 0; s < n; ++s) {
			if (!WaitDataRequest()) {
				return false;
			}
			outsw(REG_DATA, in, ATA_SECTOR_SIZE / 2);
			in += ATA_SECTOR_SIZE / 2;
		}
		// The last sector written: wait for the drive to finish and check it.
		if (!WaitNotBusy() || (inb(REG_STATUS) & (X_STATUS_ERR | X_STATUS_DF))) {
			return false;
		}
		lba += n;
		count -= n;
	}
	return true;
}

}  // namespace

// One command at a time on the channel the DVD drive shares (idex.cpp).
bool AtaReadSectors(ULONG lba, ULONG count, void* buffer)
{
	if (!IdexAcquireChannel()) {
		return false;
	}
	bool ok = ReadSectors(lba, count, buffer);
	IdexReleaseChannel();
	return ok;
}

// IDENTIFY DEVICE: the drive's 256-word identification block (PIO).
bool AtaIdentify(USHORT* words)
{
	if (!IdexAcquireChannel()) {
		return false;
	}
	bool ok = IssueCommand(0, 0, CMD_IDENTIFY) && WaitDataRequest();
	if (ok) {
		insw(REG_DATA, words, 256);
	}
	IdexReleaseChannel();
	return ok;
}

bool AtaWriteSectors(ULONG lba, ULONG count, const void* buffer)
{
	if (!IdexAcquireChannel()) {
		return false;
	}
	bool ok = WriteSectors(lba, count, buffer);
	IdexReleaseChannel();
	return ok;
}

// FLUSH CACHE: the drive writes what its write cache holds to the media.
// Asked for by a flush request (NtFlushBuffersFile) and at shutdown, not
// after every write: a write completes once the drive has taken it.
bool AtaFlushCache()
{
	if (!IdexAcquireChannel()) {
		return false;
	}
	bool ok = WaitNotBusy();
	if (ok) {
		outb(REG_COMMAND, CMD_FLUSH_CACHE);
		ok = WaitNotBusy() && !(inb(REG_STATUS) & (X_STATUS_ERR | X_STATUS_DF));
	}
	IdexReleaseChannel();
	return ok;
}

// ---- Transfer modes ------------------------------------------------------------------
//
// As Linux negotiates them (libata, pata_amd for the nForce IDE the MCPX
// is, 10de:01bc, a UDMA/100 part): IDENTIFY (PACKET) DEVICE, the highest
// Ultra DMA mode in word 88 (valid with word 53 bit 2) up to mode 5, SET
// FEATURES 0x03 (transfer mode) 0x40 | n, and the controller's UDMA timing
// byte for the drive at 0x60 + (3 - drive) in the 0x50 timing block:
// 0xC0 (enable, UDMA clock) | the cycle code pata_amd's timing_setup
// computes with clock 3 (UDMA cycle in 15 ns units through its
// amd_cyc2udma table; mode 5 as one unit).  Which modes the retail kernel
// selects is not known.
extern "C" VOID XBOXAPI HalReadWritePCISpace(ULONG bus, ULONG slot, ULONG reg, void* buffer, ULONG length,
                                             BOOLEAN write);

namespace {

constexpr UCHAR CMD_IDENTIFY_PACKET = 0xA1;
constexpr UCHAR CMD_SET_FEATURES    = 0xEF;
constexpr UCHAR SF_TRANSFER_MODE    = 0x03;
constexpr UCHAR UDMA_TIMING[6] = { 0xC2, 0xC1, 0xC0, 0xC4, 0xC5, 0xC6 };   // modes 0-5

// Select drive `device` (0 master, 1 slave) and wait for it.
bool SelectDrive(int device)
{
	if (!WaitNotBusy()) {
		return false;
	}
	outb(REG_DEVICE, (UCHAR)(device ? 0xF0 : 0xE0));
	for (int i = 0; i < 4; ++i) {
		inb(ATA_CTL_PORT);   // 400 ns for the selection
	}
	outb(ATA_CTL_PORT, CTL_NIEN);
	return WaitNotBusy();
}

// The drive's fastest Ultra DMA mode, set; -1 if none (no drive, no word 88,
// or the drive refused).
int SelectUdma(int device, UCHAR identify)
{
	USHORT w[256];
	if (!SelectDrive(device)) {
		return -1;
	}
	outb(REG_COMMAND, identify);
	if (!WaitDataRequest()) {
		return -1;
	}
	insw(REG_DATA, w, 256);
	if (!(w[53] & 0x0004) || !(w[88] & 0x003F)) {
		return -1;
	}
	int mode = 5;
	while (!(w[88] & (1u << mode))) {
		--mode;
	}
	if (!SelectDrive(device)) {
		return -1;
	}
	outb(REG_FEATURES, SF_TRANSFER_MODE);
	outb(REG_SECTCOUNT, (UCHAR)(0x40 | mode));
	outb(REG_COMMAND, CMD_SET_FEATURES);
	if (!WaitNotBusy() || (inb(REG_STATUS) & (X_STATUS_ERR | X_STATUS_DF))) {
		return -1;
	}
	UCHAR timing = UDMA_TIMING[mode];
	HalReadWritePCISpace(0, 9, 0x60 + (3 - device), &timing, 1, true);
	return mode;
}

}  // namespace

void AtaSelectTransferModes()
{
	if (!IdexAcquireChannel()) {
		return;
	}
	const int disk = SelectUdma(0, CMD_IDENTIFY);
	const int dvd = SelectUdma(1, CMD_IDENTIFY_PACKET);
	IdexReleaseChannel();
	xk_printf("[ide] Ultra DMA: hard disk mode %d, DVD mode %d (-1: none)\n", disk, dvd);
}
