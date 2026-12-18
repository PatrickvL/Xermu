// SPDX-License-Identifier: GPL-2.0-or-later
//
// oxkrnl - the open Xbox kernel.
//
// IdexChannelObject: the IDE channel that the hard disk and the DVD drive
// share.  The layout is IDE_CHANNEL_OBJECT as Cxbx-Reloaded declares it
// (src/core/kernel/common/types.h, GPL-2.0-or-later).  Titles touch it
// through XAPI, which holds the channel before it reboots or launches
// another image: at DISPATCH_LEVEL it replaces StartPacketRoutine with one
// that ignores requests and StartNextPacketRoutine with one that clears
// CurrentIrp and signals an event, then waits on that event while
// CurrentIrp is set.
//
// This kernel's drivers poll and run one command at a time, so the object
// is a gate rather than a queue: each command starts through
// StartPacketRoutine (which sets CurrentIrp) and ends through
// StartNextPacketRoutine (which clears it), both called at DISPATCH_LEVEL
// through the object as titles may have changed them.  The commands carry
// no IRP down to the channel; CurrentIrp holds a marker while one runs.
// The object's interrupt, DPC and timer members are initialised but unused;
// the end of a bus-master transfer is taken from IRQ 14 here
// (IdexDmaArm / IdexDmaWait).  The drivers' bus-master transfers share one
// descriptor table here, used with the channel held.
#include "idex.hpp"
#include "iop.hpp"

extern "C" VOID XBOXAPI HalReadWritePCISpace(ULONG bus, ULONG slot, ULONG reg, void* buffer, ULONG length,
                                              BOOLEAN write);



namespace {

// The primary channel's ports, as both drivers use them.
constexpr USHORT IDE_STATUS   = 0x1F7;    // status (reading it drops INTRQ)
constexpr USHORT IDE_CTL      = 0x3F6;    // device control
constexpr UCHAR  IDE_CTL_NIEN = 0x02;     // no INTRQ
constexpr UCHAR  IDE_STAT_BSY = 0x80;
constexpr USHORT IDE_BM_STATUS = 0xFF62;  // bus master status
constexpr UCHAR  IDE_BM_IRQ    = 0x04;
constexpr ULONG  IDE_IRQ       = 14;

// IdexDmaWait: a short spin first catches a transfer that is already done;
// a lost interrupt costs a 10 ms timeout, then another status read.  The
// DPC wakes the waiter with the disk / CD-ROM I/O increment (+1,
// IO_DISK_INCREMENT and IO_CD_ROM_INCREMENT alike), as an IRP completion
// would: without it an equal-priority thread that is running keeps the
// processor until its quantum ends.
constexpr ULONG DMA_SPIN  = 64;
constexpr ULONG DMA_WAITS = 1'000;   // 10 ms each: a drive that never ends fails after ~10 s
KDPC   g_dma_dpc;
KEVENT g_dma_event;
bool   g_dma_irq_ready;

VOID XBOXAPI DmaDpc(KDPC*, void*, void*, void*)
{
	KeSetEvent(&g_dma_event, 1 /* IO_DISK_INCREMENT, IO_CD_ROM_INCREMENT */, false);
}

void DmaIsr()
{
	inb(IDE_STATUS);   // the drive drops INTRQ
	outb(IDE_BM_STATUS, inb(IDE_BM_STATUS) | IDE_BM_IRQ);
	KeInsertQueueDpc(&g_dma_dpc, nullptr, nullptr);
}


// A physical region descriptor: a run of up to 64 KB that does not cross a
// 64 KB boundary (a byte count of 0 means 64 KB); bit 31 of the second word
// ends the table.  A 128 KB transfer spans at most 33 pages, so 34 entries;
// the table itself must not cross a 64 KB boundary, which the alignment
// guarantees.
struct Prd {
	ULONG Address;
	ULONG Control;
};
constexpr ULONG PRD_EOT = 0x80000000u;
constexpr ULONG PRDT_ENTRIES = IDEX_MAX_DMA_BYTES / 4096 + 2;
alignas(512) Prd g_prdt[PRDT_ENTRIES];   // used with the channel held
UCHAR* g_bounce;   // IDEX_BOUNCE_BYTES while a command needs it; likewise

// Describe [buffer, buffer + bytes) in g_prdt.  False if a page has no
// physical address or the buffer is not word aligned.
bool BuildPrdt(const void* buffer, ULONG bytes)
{
	ULONG va = (ULONG)buffer;
	if ((va | bytes) & 1) {
		return false;
	}
	ULONG n = 0, run = 0;   // run: bytes in entry n - 1
	while (bytes) {
		ULONG pa = MmGetPhysicalAddress((PVOID)va);
		if (!pa) {
			return false;
		}
		ULONG len = 4096 - (va & 4095);
		if (len > bytes) len = bytes;
		// A run continues while it stays physically contiguous within one
		// 64 KB block.
		if (n && g_prdt[n - 1].Address + run == pa && ((pa + len - 1) >> 16) == (g_prdt[n - 1].Address >> 16)) {
			run += len;
		}
		else {
			if (n) g_prdt[n - 1].Control = run & 0xFFFF;
			if (n == PRDT_ENTRIES) {
				return false;
			}
			g_prdt[n++].Address = pa;
			run = len;
		}
		va += len;
		bytes -= len;
	}
	if (!n) {
		return false;
	}
	g_prdt[n - 1].Control = (run & 0xFFFF) | PRD_EOT;
	return true;
}


using IdeInterruptRoutine = VOID(XBOXAPI*)();
using IdeFinishIoRoutine = VOID(XBOXAPI*)();
using IdePollResetCompleteRoutine = BOOLEAN(XBOXAPI*)();
using IdeTimeoutExpiredRoutine = VOID(XBOXAPI*)();
using IdeStartPacketRoutine = VOID(XBOXAPI*)(PDEVICE_OBJECT DeviceObject, PIRP Irp);
using IdeStartNextPacketRoutine = VOID(XBOXAPI*)();

}  // namespace

struct IDE_CHANNEL_OBJECT {
	IdeInterruptRoutine InterruptRoutine;                 // 0x00
	IdeFinishIoRoutine FinishIoRoutine;                   // 0x04
	IdePollResetCompleteRoutine PollResetCompleteRoutine; // 0x08
	IdeTimeoutExpiredRoutine TimeoutExpiredRoutine;       // 0x0C
	IdeStartPacketRoutine StartPacketRoutine;             // 0x10
	IdeStartNextPacketRoutine StartNextPacketRoutine;     // 0x14
	KIRQL InterruptIrql;                                  // 0x18
	BOOLEAN ExpectingBusMasterInterrupt;                  // 0x19
	BOOLEAN StartPacketBusy;                              // 0x1A
	BOOLEAN StartPacketRequested;                         // 0x1B
	UCHAR Timeout;                                        // 0x1C
	UCHAR IoRetries;                                      // 0x1D
	UCHAR MaximumIoRetries;                               // 0x1E
	PIRP CurrentIrp;                                      // 0x20
	KDEVICE_QUEUE DeviceQueue;                            // 0x24
	ULONG PhysicalRegionDescriptorTablePhysical;          // 0x30
	KDPC TimerDpc;                                        // 0x34
	KDPC FinishDpc;                                       // 0x50
	KTIMER Timer;                                         // 0x70 (8-aligned)
	UCHAR InterruptObject[0x70];                          // 0x98 KINTERRUPT
};
static_assert(offsetof(IDE_CHANNEL_OBJECT, StartPacketRoutine) == 0x10);
static_assert(offsetof(IDE_CHANNEL_OBJECT, CurrentIrp) == 0x20);
static_assert(offsetof(IDE_CHANNEL_OBJECT, Timer) == 0x70);
static_assert(offsetof(IDE_CHANNEL_OBJECT, InterruptObject) == 0x98);
static_assert(sizeof(IDE_CHANNEL_OBJECT) == 0x108);

extern "C" IDE_CHANNEL_OBJECT IdexChannelObject = {};
XK_EXPORT_DATA(IdexChannelObject);

namespace {

constexpr UCHAR IDE_TIMEOUT_SECONDS = 10;
constexpr UCHAR IDE_MAXIMUM_RETRIES = 4;

// Commands in flight have this as CurrentIrp; titles only test it for zero.
IRP g_command_marker;

// One command at a time: a synchronization event, signalled while free.
KEVENT g_channel_lock;

VOID XBOXAPI IdexStartPacket(PDEVICE_OBJECT, PIRP Irp)
{
	IdexChannelObject.CurrentIrp = Irp;
}

VOID XBOXAPI IdexStartNextPacket()
{
	IdexChannelObject.CurrentIrp = nullptr;
}

VOID XBOXAPI IdexUnusedDpc(KDPC*, void*, void*, void*) {}

}  // namespace

void IdexInitializeChannel()
{
	IDE_CHANNEL_OBJECT& channel = IdexChannelObject;
	channel.StartPacketRoutine = IdexStartPacket;
	channel.StartNextPacketRoutine = IdexStartNextPacket;
	channel.InterruptIrql = (KIRQL)(26 - IDE_IRQ);   // bus level n has IRQL 26 - n
	channel.Timeout = IDE_TIMEOUT_SECONDS;
	channel.MaximumIoRetries = IDE_MAXIMUM_RETRIES;
	KeInitializeDeviceQueue(&channel.DeviceQueue);
	KeInitializeDpc(&channel.TimerDpc, (void*)IdexUnusedDpc, &channel);
	KeInitializeDpc(&channel.FinishDpc, (void*)IdexUnusedDpc, &channel);
	KeInitializeTimerEx(&channel.Timer, 0 /*NotificationTimer*/);
	KeInitializeEvent(&g_channel_lock, xboxkrnl::object_type::EVENT_SYNCHRONIZATION, true);
	// PIO mode 4 timing for both drives in the IDE controller (PCI 0:9.0,
	// the AMD-756-style timing block at 0x50), as Linux's pata_amd programs
	// it: data port active 3 / recovery 1 clocks (0x20) in 0x5B (master)
	// and 0x5A (slave), the primary channel's 8-bit (task file) timing in
	// 0x5F likewise, address setup 1 clock (field 0) in 0x5C.  At power up
	// the registers give the slowest timing, which every remaining PIO
	// access (task file, ATAPI packets, IDENTIFY) would pay.
	UCHAR data_timing = 0x20;
	HalReadWritePCISpace(0, 9, 0x5B, &data_timing, 1, true);
	HalReadWritePCISpace(0, 9, 0x5A, &data_timing, 1, true);
	HalReadWritePCISpace(0, 9, 0x5F, &data_timing, 1, true);
	UCHAR setup = 0;   // all four drives' fields (the secondary channel has none)
	HalReadWritePCISpace(0, 9, 0x5C, &setup, 1, true);
}

bool IdexAcquireChannel()
{
	// An idle channel is taken without a wait: a wait, even one satisfied
	// at once, charges the caller's quantum and costs a reader its I/O boost
	// sooner.  Measured (Complex 4627 under Xermu): sequential 64 KB reads
	// lose the boost once per 6 reads, as one charge per read does.
	KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
	if (g_channel_lock.Header.SignalState) {
		g_channel_lock.Header.SignalState = 0;
	}
	else {
		xk_lower_irql(old);
		KeWaitForSingleObject(&g_channel_lock, 0 /*Executive*/, 0 /*KernelMode*/, false, nullptr);
		old = xk_raise_irql(DISPATCH_LEVEL);
	}
	IdexChannelObject.StartPacketRoutine(nullptr, &g_command_marker);
	bool started = IdexChannelObject.CurrentIrp == &g_command_marker;
	xk_lower_irql(old);
	if (!started) {
		KeSetEvent(&g_channel_lock, 0, false);
	}
	return started;
}

void IdexReleaseChannel()
{
	if (g_bounce) {
		xk_free_pages((ULONG)g_bounce - XK_CONTIGUOUS_VA);
		g_bounce = nullptr;
	}
	KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
	IdexChannelObject.StartNextPacketRoutine();
	xk_lower_irql(old);
	KeSetEvent(&g_channel_lock, 0, false);
}

// The bounce page is taken only while a command uses it, not kept: not
// in the kernel image (which must end below physical 0x61000, a title asks
// for that page) and not from free memory for good (titles allocate RAM to
// its last pages, D3D the top ones for instance memory).
UCHAR* IdexBounceBuffer()
{
	if (!g_bounce) {
		if (const ULONG pa = xk_alloc_pages(IDEX_BOUNCE_BYTES / XK_PAGE_SIZE, 0, 0xFFFFFFFF, 1)) {
			g_bounce = (UCHAR*)(XK_CONTIGUOUS_VA + pa);
		}
	}
	return g_bounce;
}

// The buffer of the transfer the PRDT describes stays locked until its
// IdexDmaWait (or the next PRDT): the bus master writes its pages by
// physical address, and contiguous memory moves unlocked pages.
static ULONG g_locked_va, g_locked_len;
static void UnlockDmaBuffer()
{
	if (g_locked_len) {
		xk_lock_buffer_pages(g_locked_va, g_locked_len, true);
		g_locked_len = 0;
	}
}

ULONG IdexBuildPrdt(const void* Buffer, ULONG Length)
{
	UnlockDmaBuffer();
	if (Length > IDEX_MAX_DMA_BYTES) {
		return 0;
	}
	xk_lock_buffer_pages((ULONG)Buffer, Length, false);
	g_locked_va = (ULONG)Buffer;
	g_locked_len = Length;
	if (!BuildPrdt(Buffer, Length)) {
		UnlockDmaBuffer();
		return 0;
	}
	return MmGetPhysicalAddress(g_prdt);
}

bool IdexDmaArm()
{
	if (KeGetCurrentIrql() >= DISPATCH_LEVEL || !xk_thread_may_wait()) {
		return false;
	}
	if (!g_dma_irq_ready) {
		KeInitializeDpc(&g_dma_dpc, (void*)DmaDpc, nullptr);
		KeInitializeEvent(&g_dma_event, xboxkrnl::object_type::EVENT_SYNCHRONIZATION, false);
		xk_set_irq_handler(IDE_IRQ, DmaIsr, (KIRQL)(26 - IDE_IRQ));
		g_dma_irq_ready = true;
	}
	KeResetEvent(&g_dma_event);
	outb(IDE_CTL, 0);   // INTRQ on
	return true;
}

UCHAR IdexDmaWait(bool Armed, UCHAR (*Poll)())
{
	UCHAR status = 0xFF;
	bool done = false;
	for (ULONG i = 0; i < DMA_SPIN && !done; ++i) {
		status = inb(IDE_STATUS);
		done = status == 0xFF || !(status & IDE_STAT_BSY);
	}
	if (!done && !Armed) {
		status = Poll();
		UnlockDmaBuffer();
		return status;
	}
	for (ULONG i = 0; i < DMA_WAITS && !done; ++i) {
		LARGE_INTEGER timeout;
		timeout.QuadPart = -100'000;   // 10 ms, relative
		KeWaitForSingleObject(&g_dma_event, 0 /*Executive*/, 0 /*KernelMode*/, false, &timeout);
		status = inb(IDE_STATUS);
		done = status == 0xFF || !(status & IDE_STAT_BSY);
	}
	if (Armed) {
		outb(IDE_CTL, IDE_CTL_NIEN);
	}
	UnlockDmaBuffer();
	return done ? status : 0xFF;
}
