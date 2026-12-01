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
// The interrupt, DPC and timer members are initialised but unused (no
// IRQ 14).  The drivers' bus-master transfers share one descriptor table
// here, used with the channel held.
#include "idex.hpp"
#include "iop.hpp"

extern "C" ULONG_PTR XBOXAPI MmGetPhysicalAddress(PVOID BaseAddress);

extern "C" VOID XBOXAPI KeInitializeTimerEx(KTIMER* timer, ULONG type);

namespace {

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

constexpr ULONG IDE_IRQ = 14;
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
}

bool IdexAcquireChannel()
{
	KeWaitForSingleObject(&g_channel_lock, 0 /*Executive*/, 0 /*KernelMode*/, false, nullptr);
	KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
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
	KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
	IdexChannelObject.StartNextPacketRoutine();
	xk_lower_irql(old);
	KeSetEvent(&g_channel_lock, 0, false);
}

ULONG IdexBuildPrdt(const void* Buffer, ULONG Length)
{
	if (Length > IDEX_MAX_DMA_BYTES || !BuildPrdt(Buffer, Length)) {
		return 0;
	}
	return MmGetPhysicalAddress(g_prdt);
}
