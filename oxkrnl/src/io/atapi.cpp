// SPDX-License-Identifier: GPL-2.0-or-later
//
// oxkrnl - the open Xbox kernel.
//
// ATAPI packet-command driver for the Xbox DVD drive, the slave on the
// primary IDE channel (0x1F0-0x1F7, control 0x3F6) that it shares with the
// hard disk (the console's single IDE cable).  Each command is the ATA
// PACKET protocol, polled with nIEN set, with the channel held
// (IdexChannelObject) so it never overlaps a hard disk command:
//
//   select the slave, offer a byte count limit in the cylinder registers,
//   write PACKET (0xA0), wait for DRQ with CoD set, write the 12-byte CDB,
//   then per DRQ block read (or write) the byte count the drive puts in the
//   cylinder registers, until the drive drops DRQ; ERR in the status means
//   CHECK CONDITION, and REQUEST SENSE says why.
//
// Sector reads (AtapiReadSectors) take the data phase through the bus
// master instead (Features bit 0, then the bus master started after the
// packet), its end awaited through IRQ 14 where the caller may wait
// (WaitDmaDone), polled otherwise; a buffer the bus master cannot use falls
// back to PIO.  Only the emulated drive has run the DMA path so far.
//
// References: xemu hw/ide (the register model), Cromwell's ATAPI code (the
// real-hardware sequence).  nboxkrnl's CD-ROM driver forwards to its host,
// so nothing here comes from it.
#include "atapi.hpp"
#include "idex.hpp"
#include <string.h>

namespace {

constexpr USHORT ATAPI_IO_BASE  = 0x1F0;   // primary channel task file
constexpr USHORT ATAPI_CTL_PORT = 0x3F6;   // primary device control / alternate status

constexpr USHORT REG_DATA       = ATAPI_IO_BASE + 0;
constexpr USHORT REG_FEATURES   = ATAPI_IO_BASE + 1;   // write; error on read
constexpr USHORT REG_INT_REASON = ATAPI_IO_BASE + 2;   // sector count during PACKET
constexpr USHORT REG_BYTES_LOW  = ATAPI_IO_BASE + 4;   // cylinder low: byte count
constexpr USHORT REG_BYTES_HIGH = ATAPI_IO_BASE + 5;   // cylinder high
constexpr USHORT REG_DEVICE     = ATAPI_IO_BASE + 6;
constexpr USHORT REG_STATUS     = ATAPI_IO_BASE + 7;
constexpr USHORT REG_COMMAND    = ATAPI_IO_BASE + 7;

constexpr UCHAR CTL_NIEN = 0x02;   // no INTRQ: the driver polls

// Bus master registers of the primary channel (BAR4 0xFF60 + 0).
constexpr USHORT BM_COMMAND = 0xFF60;
constexpr USHORT BM_STATUS  = 0xFF62;
constexpr USHORT BM_PRDT    = 0xFF64;
constexpr UCHAR BM_CMD_START   = 0x01;
constexpr UCHAR BM_CMD_TO_RAM  = 0x08;   // the bus master writes memory
constexpr UCHAR BM_STAT_ACTIVE = 0x01;
constexpr UCHAR BM_STAT_ERROR  = 0x02;
constexpr UCHAR BM_STAT_IRQ    = 0x04;

constexpr UCHAR X_STATUS_ERR = 0x01;
constexpr UCHAR X_STATUS_DRQ = 0x08;
constexpr UCHAR X_STATUS_BSY = 0x80;

constexpr UCHAR IR_COD = 0x01;   // interrupt reason: command packet / status
constexpr UCHAR IR_IO  = 0x02;   // interrupt reason: to the host

constexpr UCHAR ATA_PACKET = 0xA0;
constexpr UCHAR DEVICE_SLAVE = 0xB0;   // DEV bit: device 1

// Largest DRQ block the driver offers: 31 whole sectors, even as ATAPI wants.
constexpr USHORT ATAPI_BYTE_LIMIT = 0xF800;

// How long a command may keep BSY set before the driver gives up: the IDE
// channel's command timeout (idex.cpp, IDE_TIMEOUT_SECONDS).  10 s is an
// estimate, not a measured retail value.  A bound in time, not in status
// reads: what one read costs depends on the bus model, and a drive that
// positions and reads for seconds (a long DMA read with accurate DVD timing)
// must not time out early.
constexpr ULONGLONG ATAPI_BUSY_TIMEOUT_SECONDS = 10;

// Wait until BSY clears; the status then, or 0xFF on a timeout or floating bus.
// Any IRQL: the performance counter (the ACPI PM timer) is read directly.
UCHAR WaitNotBusy()
{
	const ULONGLONG start = KeQueryPerformanceCounter();
	const ULONGLONG limit = ATAPI_BUSY_TIMEOUT_SECONDS * KeQueryPerformanceFrequency();
	for (;;) {
		const UCHAR status = inb(REG_STATUS);
		if (status == 0xFF) {
			return 0xFF;   // no device
		}
		if (!(status & X_STATUS_BSY)) {
			return status;
		}
		if (KeQueryPerformanceCounter() - start > limit) {
			return 0xFF;
		}
	}
}

// The bus-master data phase runs for milliseconds.  The drive's INTRQ (IRQ
// 14) is on for it (nIEN clear), so a caller that may wait blocks on an
// event the interrupt's DPC sets instead of spinning on the status port:
// other threads run meanwhile, or the CPU idles, and the end of the
// transfer wakes it at once, with the CD-ROM I/O boost (+1) an IRP
// completion would give: without it an equal-priority thread that is
// running keeps the processor until its quantum ends.  A short spin first catches a transfer that is
// already done; a lost interrupt costs a 10 ms timeout, then another status
// read.  At DISPATCH_LEVEL or above it spins as WaitNotBusy does.  The
// status as WaitNotBusy returns it.
constexpr ULONG ATAPI_DMA_SPIN = 64;
constexpr ULONG ATAPI_DMA_WAITS = 1'000;   // 10 ms each: a drive that never ends fails after ~10 s
constexpr ULONG IDE_IRQ = 14;
KDPC g_dma_dpc;
KEVENT g_dma_event;
bool g_dma_irq_ready;

VOID XBOXAPI DmaDpc(KDPC*, void*, void*, void*)
{
	KeSetEvent(&g_dma_event, 1 /* IO_CD_ROM_INCREMENT */, false);
}

void DmaIsr()
{
	inb(REG_STATUS);   // the drive drops INTRQ
	outb(BM_STATUS, inb(BM_STATUS) | BM_STAT_IRQ);
	KeInsertQueueDpc(&g_dma_dpc, nullptr, nullptr);
}

UCHAR WaitDmaDone(bool irq)
{
	for (ULONG i = 0; i < ATAPI_DMA_SPIN; ++i) {
		const UCHAR status = inb(REG_STATUS);
		if (status == 0xFF || !(status & X_STATUS_BSY)) {
			return status;
		}
	}
	if (!irq) {
		return WaitNotBusy();
	}
	for (ULONG i = 0; i < ATAPI_DMA_WAITS; ++i) {
		LARGE_INTEGER timeout;
		timeout.QuadPart = -100'000;   // 10 ms, relative
		KeWaitForSingleObject(&g_dma_event, 0 /*Executive*/, 0 /*KernelMode*/, false, &timeout);
		const UCHAR status = inb(REG_STATUS);
		if (status == 0xFF || !(status & X_STATUS_BSY)) {
			return status;
		}
	}
	return 0xFF;
}

// Status settles 400 ns after a device select: four alternate status reads.
VOID SelectDelay()
{
	for (int i = 0; i < 4; ++i) {
		inb(ATAPI_CTL_PORT);
	}
}

// The data-in phase of a packet command through the bus master, the
// descriptor table at physical Prdt describing Length bytes.  The drive is
// selected and idle.  Same results as AtapiPacket.
NTSTATUS AtapiPacketDma(const UCHAR Cdb[ATAPI_PACKET_SIZE], ULONG Prdt, ULONG Length, ULONG* Transferred)
{
	outb(BM_COMMAND, BM_CMD_TO_RAM);   // stopped
	outl(BM_PRDT, Prdt);
	outb(BM_STATUS, inb(BM_STATUS) | BM_STAT_ERROR | BM_STAT_IRQ);   // clear both, keep the capability bits
	outb(REG_FEATURES, 1);   // DMA data phase
	outb(REG_INT_REASON, 0);
	outb(REG_BYTES_LOW, 0);
	outb(REG_BYTES_HIGH, 0);
	outb(REG_COMMAND, ATA_PACKET);
	UCHAR status = WaitNotBusy();
	if (status == 0xFF || (status & X_STATUS_ERR) || !(status & X_STATUS_DRQ)) {
		return X_STATUS_IO_DEVICE_ERROR;
	}
	const USHORT* words = (const USHORT*)Cdb;
	for (ULONG i = 0; i < ATAPI_PACKET_SIZE / 2; ++i) {
		outw(REG_DATA, words[i]);
	}
	// The interrupt for the transfer's end, where the caller may wait.
	const bool irq = KeGetCurrentIrql() < DISPATCH_LEVEL;
	if (irq) {
		if (!g_dma_irq_ready) {
			KeInitializeDpc(&g_dma_dpc, (void*)DmaDpc, nullptr);
			KeInitializeEvent(&g_dma_event, xboxkrnl::object_type::EVENT_SYNCHRONIZATION, false);
			xk_set_irq_handler(IDE_IRQ, DmaIsr, (KIRQL)(26 - IDE_IRQ));
			g_dma_irq_ready = true;
		}
		KeResetEvent(&g_dma_event);
		outb(ATAPI_CTL_PORT, 0);   // INTRQ on
	}
	outb(BM_COMMAND, BM_CMD_TO_RAM | BM_CMD_START);
	status = WaitDmaDone(irq);
	if (irq) {
		outb(ATAPI_CTL_PORT, CTL_NIEN);
	}
	const UCHAR bm = inb(BM_STATUS);
	outb(BM_COMMAND, BM_CMD_TO_RAM);
	if (status == 0xFF) {
		return X_STATUS_IO_DEVICE_ERROR;
	}
	if (status & X_STATUS_ERR) {
		return X_STATUS_VERIFY_REQUIRED;   // CHECK CONDITION
	}
	// Still active: the drive sent less than the table describes.
	if ((status & X_STATUS_DRQ) || (bm & (BM_STAT_ERROR | BM_STAT_ACTIVE))) {
		return X_STATUS_IO_DEVICE_ERROR;
	}
	*Transferred = Length;
	return X_STATUS_SUCCESS;
}

// One packet command, without the lock and without fetching sense.  Returns
// X_STATUS_SUCCESS, X_STATUS_IO_DEVICE_ERROR for a protocol failure or missing
// drive, or X_STATUS_VERIFY_REQUIRED as the marker of a CHECK CONDITION (the
// caller fetches the sense data).
//
// With Dma, a data-in command whose buffer the bus master can use moves its
// data by DMA (Features bit 0); it must transfer exactly Length bytes.
NTSTATUS AtapiPacket(const UCHAR Cdb[ATAPI_PACKET_SIZE], AtapiDirection Direction, void* Buffer, ULONG Length,
	ULONG* Transferred, bool Dma = false)
{
	*Transferred = 0;
	if (WaitNotBusy() == 0xFF) {
		return X_STATUS_IO_DEVICE_ERROR;
	}
	outb(REG_DEVICE, DEVICE_SLAVE);
	SelectDelay();
	outb(ATAPI_CTL_PORT, CTL_NIEN);
	if (WaitNotBusy() == 0xFF) {
		return X_STATUS_IO_DEVICE_ERROR;
	}
	const bool dma_in = Dma && Direction == AtapiDirection::In && Length;
	const ULONG prdt = dma_in ? IdexBuildPrdt(Buffer, Length) : 0;
	if (prdt) {
		return AtapiPacketDma(Cdb, prdt, Length, Transferred);
	}
	UCHAR* bounce = dma_in && Length <= IDEX_BOUNCE_BYTES ? IdexBounceBuffer() : nullptr;
	if (bounce) {
		// An odd buffer: DMA through the channel's bounce buffer, then copy.
		if (const ULONG bprdt = IdexBuildPrdt(bounce, Length)) {
			const NTSTATUS Status = AtapiPacketDma(Cdb, bprdt, Length, Transferred);
			if (XK_NT_SUCCESS(Status)) {
				memcpy(Buffer, bounce, *Transferred);
			}
			return Status;
		}
	}
	outb(REG_FEATURES, 0);   // PIO data phase
	outb(REG_INT_REASON, 0);
	outb(REG_BYTES_LOW, (UCHAR)(ATAPI_BYTE_LIMIT & 0xFF));
	outb(REG_BYTES_HIGH, (UCHAR)(ATAPI_BYTE_LIMIT >> 8));
	outb(REG_COMMAND, ATA_PACKET);

	// The drive asks for the packet: DRQ with CoD set, I/O clear.
	UCHAR status = WaitNotBusy();
	if (status == 0xFF) {
		return X_STATUS_IO_DEVICE_ERROR;
	}
	if (status & X_STATUS_ERR) {
		return X_STATUS_IO_DEVICE_ERROR;   // PACKET itself refused: not an ATAPI device
	}
	if (!(status & X_STATUS_DRQ)) {
		return X_STATUS_IO_DEVICE_ERROR;
	}
	const USHORT* words = (const USHORT*)Cdb;
	for (ULONG i = 0; i < ATAPI_PACKET_SIZE / 2; ++i) {
		outw(REG_DATA, words[i]);
	}

	// Data phases until the drive drops DRQ.
	UCHAR* data = (UCHAR*)Buffer;
	ULONG done = 0;
	for (;;) {
		status = WaitNotBusy();
		if (status == 0xFF) {
			return X_STATUS_IO_DEVICE_ERROR;
		}
		if (!(status & X_STATUS_DRQ)) {
			break;
		}
		UCHAR reason = inb(REG_INT_REASON);
		ULONG count = inb(REG_BYTES_LOW) | ((ULONG)inb(REG_BYTES_HIGH) << 8);
		ULONG wordCount = (count + 1) / 2;
		if (reason & IR_COD) {
			return X_STATUS_IO_DEVICE_ERROR;   // the drive wants another packet: lost sync
		}
		if (reason & IR_IO) {
			if (Direction != AtapiDirection::In) {
				return X_STATUS_IO_DEVICE_ERROR;
			}
			// Whole words that fit go straight to the buffer.
			ULONG direct = 0;
			if (done < Length) {
				direct = (Length - done) / 2;
				if (direct > wordCount) {
					direct = wordCount;
				}
				insw(REG_DATA, data + done, direct);
				done += 2 * direct;
			}
			for (ULONG i = direct; i < wordCount; ++i) {
				USHORT w = inw(REG_DATA);
				if (done + 1 < Length) {
					data[done] = (UCHAR)w;
					data[done + 1] = (UCHAR)(w >> 8);
				}
				else if (done < Length) {
					data[done] = (UCHAR)w;
				}
				done += 2;
			}
		}
		else {
			if (Direction != AtapiDirection::Out) {
				return X_STATUS_IO_DEVICE_ERROR;
			}
			for (ULONG i = 0; i < wordCount; ++i) {
				USHORT w = 0;
				if (done < Length) {
					w = data[done];
				}
				if (done + 1 < Length) {
					w |= (USHORT)(data[done + 1] << 8);
				}
				outw(REG_DATA, w);
				done += 2;
			}
		}
	}
	*Transferred = done < Length ? done : Length;
	if (status & X_STATUS_ERR) {
		return X_STATUS_VERIFY_REQUIRED;   // CHECK CONDITION
	}
	return X_STATUS_SUCCESS;
}

}  // namespace

NTSTATUS AtapiSenseToStatus(const ATAPI_SENSE& Sense)
{
	switch (Sense.Key) {
	case SCSI_SENSE_NO_SENSE:
	case SCSI_SENSE_RECOVERED_ERROR:
		return X_STATUS_SUCCESS;
	case SCSI_SENSE_NOT_READY:
		return (Sense.Asc == SCSI_ADSENSE_NO_MEDIA_IN_DEVICE) ? X_STATUS_NO_MEDIA_IN_DEVICE : X_STATUS_DEVICE_NOT_READY;
	case SCSI_SENSE_MEDIUM_ERROR:
		return X_STATUS_DEVICE_DATA_ERROR;
	case SCSI_SENSE_ILLEGAL_REQUEST:
		return (Sense.Asc == SCSI_ADSENSE_LBA_OUT_OF_RANGE) ? X_STATUS_NONEXISTENT_SECTOR : X_STATUS_INVALID_DEVICE_REQUEST;
	case SCSI_SENSE_UNIT_ATTENTION:
		return X_STATUS_VERIFY_REQUIRED;
	default:
		return X_STATUS_IO_DEVICE_ERROR;
	}
}

static NTSTATUS AtapiExecuteMode(const UCHAR Cdb[ATAPI_PACKET_SIZE], AtapiDirection Direction, void* Buffer,
	ULONG Length, ULONG* Transferred, ATAPI_SENSE* Sense, bool Dma);

static volatile LONG g_media_generation;

ULONG AtapiMediaGeneration()
{
	return (ULONG)g_media_generation;
}

VOID AtapiNoteMediaChange()
{
	__atomic_add_fetch(&g_media_generation, 1, __ATOMIC_SEQ_CST);
}

NTSTATUS AtapiExecute(const UCHAR Cdb[ATAPI_PACKET_SIZE], AtapiDirection Direction, void* Buffer, ULONG Length,
	ULONG* Transferred, ATAPI_SENSE* Sense)
{
	return AtapiExecuteMode(Cdb, Direction, Buffer, Length, Transferred, Sense, false);
}

static NTSTATUS AtapiExecuteMode(const UCHAR Cdb[ATAPI_PACKET_SIZE], AtapiDirection Direction, void* Buffer,
	ULONG Length, ULONG* Transferred, ATAPI_SENSE* Sense, bool Dma)
{
	ULONG moved = 0;
	ATAPI_SENSE sense = {};
	if (!IdexAcquireChannel()) {
		return X_STATUS_DEVICE_NOT_READY;
	}
	NTSTATUS Status;
	for (int attempt = 0;; ++attempt) {
		sense = {};
		Status = AtapiPacket(Cdb, Direction, Buffer, Length, &moved, Dma);
		if (Status == (NTSTATUS)X_STATUS_VERIFY_REQUIRED) {
			// CHECK CONDITION: ask the drive why.
			UCHAR rs[ATAPI_PACKET_SIZE] = { SCSIOP_REQUEST_SENSE, 0, 0, 0, 18 };
			UCHAR data[18] = {};
			ULONG n = 0;
			if (XK_NT_SUCCESS(AtapiPacket(rs, AtapiDirection::In, data, sizeof(data), &n)) && n >= 14) {
				sense.Key = data[2] & 0x0F;
				sense.Asc = data[12];
				sense.Ascq = data[13];
				Status = AtapiSenseToStatus(sense);
				if (XK_NT_SUCCESS(Status)) {
					Status = X_STATUS_IO_DEVICE_ERROR;   // an error without a reason
				}
			}
			else {
				sense.Key = SCSI_SENSE_HARDWARE_ERROR;
				Status = X_STATUS_IO_DEVICE_ERROR;
			}
		}
		if (sense.Key != SCSI_SENSE_UNIT_ATTENTION || sense.Asc != SCSI_ADSENSE_MEDIUM_CHANGED) {
			break;
		}
		AtapiNoteMediaChange();   // a disc was put in
		if (Sense || attempt) {
			break;
		}
	}
	IdexReleaseChannel();
	if (Transferred) {
		*Transferred = moved;
	}
	if (Sense) {
		*Sense = sense;
	}
	return Status;
}

NTSTATUS AtapiTestUnitReady()
{
	UCHAR cdb[ATAPI_PACKET_SIZE] = { SCSIOP_TEST_UNIT_READY };
	return AtapiExecute(cdb, AtapiDirection::None, nullptr, 0, nullptr, nullptr);
}

NTSTATUS AtapiReadCapacity(ULONG* SectorCount)
{
	UCHAR cdb[ATAPI_PACKET_SIZE] = { SCSIOP_READ_CAPACITY };
	UCHAR data[8] = {};
	ULONG n = 0;
	NTSTATUS Status = AtapiExecute(cdb, AtapiDirection::In, data, sizeof(data), &n, nullptr);
	if (!XK_NT_SUCCESS(Status)) {
		return Status;
	}
	if (n < 8) {
		return X_STATUS_IO_DEVICE_ERROR;
	}
	// The reply is the last LBA (big endian), then the block length.
	ULONG last = ((ULONG)data[0] << 24) | ((ULONG)data[1] << 16) | ((ULONG)data[2] << 8) | data[3];
	*SectorCount = last + 1;
	return X_STATUS_SUCCESS;
}

NTSTATUS AtapiReadSectors(ULONG Lba, ULONG Count, void* Buffer)
{
	// READ(10) takes a 16-bit count; 32 sectors (64 KiB) per command.
	// An odd buffer goes through the channel's bounce page, a page at a time.
	const ULONG MAX_SECTORS = ((ULONG)Buffer & 1) ? IDEX_BOUNCE_BYTES / ATAPI_SECTOR_SIZE : 32;
	UCHAR* out = (UCHAR*)Buffer;
	while (Count) {
		ULONG n = Count < MAX_SECTORS ? Count : MAX_SECTORS;
		UCHAR cdb[ATAPI_PACKET_SIZE] = {
			SCSIOP_READ, 0,
			(UCHAR)(Lba >> 24), (UCHAR)(Lba >> 16), (UCHAR)(Lba >> 8), (UCHAR)Lba,
			0, (UCHAR)(n >> 8), (UCHAR)n,
		};
		ULONG moved = 0;
		NTSTATUS Status = AtapiExecuteMode(cdb, AtapiDirection::In, out, n * ATAPI_SECTOR_SIZE, &moved, nullptr, true);
		if (!XK_NT_SUCCESS(Status)) {
			return Status;
		}
		if (moved != n * ATAPI_SECTOR_SIZE) {
			return X_STATUS_IO_DEVICE_ERROR;
		}
		out += moved;
		Lba += n;
		Count -= n;
	}
	return X_STATUS_SUCCESS;
}
