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
// IRQ 14, no bus-master DMA yet).
#include "idex.hpp"
#include "iop.hpp"

extern "C" VOID XBOXAPI KeInitializeTimerEx(KTIMER* timer, ULONG type);

namespace {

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
