// SPDX-License-Identifier: GPL-2.0-or-later
//
// oxkrnl - the open Xbox kernel.
//
// IoStartPacket, IoStartNextPacket and IoStartNextPacketByKey: a driver's
// StartIo serialisation over the device queue (device_queue.cpp), with NT's
// semantics (ReactOS and Cxbx-Reloaded as references).  A request goes to
// DriverStartIo at once when the device is idle, else waits in the queue;
// the driver calls IoStartNextPacket(ByKey) when it finishes one.  No
// cancel routines (the Xbox's IRP has none).  Called at or below
// DISPATCH_LEVEL; StartIo runs at DISPATCH_LEVEL, as on NT.

#include "io.hpp"
#include "iop.hpp"

extern "C" {

BOOLEAN XBOXAPI KeInsertDeviceQueue(PKDEVICE_QUEUE DeviceQueue, PKDEVICE_QUEUE_ENTRY DeviceQueueEntry);
BOOLEAN XBOXAPI KeInsertByKeyDeviceQueue(PKDEVICE_QUEUE DeviceQueue, PKDEVICE_QUEUE_ENTRY DeviceQueueEntry, ULONG SortKey);
PKDEVICE_QUEUE_ENTRY XBOXAPI KeRemoveDeviceQueue(PKDEVICE_QUEUE DeviceQueue);
PKDEVICE_QUEUE_ENTRY XBOXAPI KeRemoveByKeyDeviceQueue(PKDEVICE_QUEUE DeviceQueue, ULONG SortKey);

static VOID IopStartIo(PDEVICE_OBJECT DeviceObject, PKDEVICE_QUEUE_ENTRY Entry)
{
	if (Entry) {
		PIRP Irp = CONTAINING_RECORD(Entry, IRP, Tail.Overlay.DeviceQueueEntry);
		DeviceObject->CurrentIrp = Irp;
		DeviceObject->DriverObject->DriverStartIo(DeviceObject, Irp);
	}
	else {
		DeviceObject->CurrentIrp = nullptr;
	}
}

VOID XBOXAPI IoStartPacket
(
	PDEVICE_OBJECT DeviceObject,
	PIRP Irp,
	PULONG Key
)
{
	KIRQL OldIrql = KfRaiseIrql(DISPATCH_LEVEL);
	PKDEVICE_QUEUE_ENTRY Entry = &Irp->Tail.Overlay.DeviceQueueEntry;
	BOOLEAN Queued = Key ? KeInsertByKeyDeviceQueue(&DeviceObject->DeviceQueue, Entry, *Key)
		: KeInsertDeviceQueue(&DeviceObject->DeviceQueue, Entry);
	if (!Queued) {   // the device was idle: start it now
		DeviceObject->CurrentIrp = Irp;
		DeviceObject->DriverObject->DriverStartIo(DeviceObject, Irp);
	}
	KfLowerIrql(OldIrql);
}
XK_EXPORT(IoStartPacket);

VOID XBOXAPI IoStartNextPacket
(
	PDEVICE_OBJECT DeviceObject
)
{
	KIRQL OldIrql = KfRaiseIrql(DISPATCH_LEVEL);
	IopStartIo(DeviceObject, KeRemoveDeviceQueue(&DeviceObject->DeviceQueue));
	KfLowerIrql(OldIrql);
}
XK_EXPORT(IoStartNextPacket);

VOID XBOXAPI IoStartNextPacketByKey
(
	PDEVICE_OBJECT DeviceObject,
	ULONG Key
)
{
	KIRQL OldIrql = KfRaiseIrql(DISPATCH_LEVEL);
	IopStartIo(DeviceObject, KeRemoveByKeyDeviceQueue(&DeviceObject->DeviceQueue, Key));
	KfLowerIrql(OldIrql);
}
XK_EXPORT(IoStartNextPacketByKey);

}  // extern "C"
