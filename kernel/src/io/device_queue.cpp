// SPDX-License-Identifier: GPL-2.0-or-later
//
// oxkrnl - the open Xbox kernel.
//
// Ke device queues: the FIFO (optionally key-sorted) queues a driver uses to
// serialise I/O requests to a device (KeInsertDeviceQueue / KeRemoveDeviceQueue
// and StartIo).  Single processor: the queue is dispatcher state, so each
// operation runs at DISPATCH_LEVEL.  Semantics follow the NT/Cxbx-Reloaded
// device-queue model.
#include "../nbox.hpp"

extern "C" EXPORTNUM(106) VOID XBOXAPI KeInitializeDeviceQueue(PKDEVICE_QUEUE DeviceQueue)
{
	DeviceQueue->Type = DeviceQueueObject;
	DeviceQueue->Size = sizeof(KDEVICE_QUEUE);
	DeviceQueue->Busy = FALSE;
	InitializeListHead(&DeviceQueue->DeviceListHead);
}
XK_EXPORT(KeInitializeDeviceQueue);

extern "C" EXPORTNUM(115) BOOLEAN XBOXAPI KeInsertDeviceQueue(PKDEVICE_QUEUE DeviceQueue, PKDEVICE_QUEUE_ENTRY DeviceQueueEntry)
{
	KIRQL OldIrql = KfRaiseIrql(DISPATCH_LEVEL);
	BOOLEAN Inserted;
	if (!DeviceQueue->Busy) {
		DeviceQueue->Busy = TRUE;
		Inserted = FALSE;
	}
	else {
		InsertTailList(&DeviceQueue->DeviceListHead, &DeviceQueueEntry->DeviceListEntry);
		Inserted = TRUE;
	}
	DeviceQueueEntry->Inserted = Inserted;
	KfLowerIrql(OldIrql);
	return Inserted;
}
XK_EXPORT(KeInsertDeviceQueue);

extern "C" EXPORTNUM(114) BOOLEAN XBOXAPI KeInsertByKeyDeviceQueue(PKDEVICE_QUEUE DeviceQueue, PKDEVICE_QUEUE_ENTRY DeviceQueueEntry, ULONG SortKey)
{
	KIRQL OldIrql = KfRaiseIrql(DISPATCH_LEVEL);
	DeviceQueueEntry->SortKey = SortKey;
	BOOLEAN Inserted;
	if (!DeviceQueue->Busy) {
		DeviceQueue->Busy = TRUE;
		Inserted = FALSE;
	}
	else {
		// Insert so that the list stays ordered by ascending SortKey.  Walk from
		// the tail (as NT does) to keep entries with equal keys in FIFO order.
		PLIST_ENTRY Head = &DeviceQueue->DeviceListHead;
		PLIST_ENTRY Entry = Head->Blink;
		while (Entry != Head) {
			PKDEVICE_QUEUE_ENTRY Current = XK_CONTAINING(Entry, KDEVICE_QUEUE_ENTRY, DeviceListEntry);
			if (SortKey >= Current->SortKey) {
				break;
			}
			Entry = Entry->Blink;
		}
		// Insert after Entry (list_insert after a node: new->Flink = Entry->Flink ...).
		PLIST_ENTRY Next = Entry->Flink;
		DeviceQueueEntry->DeviceListEntry.Flink = Next;
		DeviceQueueEntry->DeviceListEntry.Blink = Entry;
		Next->Blink = &DeviceQueueEntry->DeviceListEntry;
		Entry->Flink = &DeviceQueueEntry->DeviceListEntry;
		Inserted = TRUE;
	}
	DeviceQueueEntry->Inserted = Inserted;
	KfLowerIrql(OldIrql);
	return Inserted;
}
XK_EXPORT(KeInsertByKeyDeviceQueue);

extern "C" EXPORTNUM(134) PKDEVICE_QUEUE_ENTRY XBOXAPI KeRemoveDeviceQueue(PKDEVICE_QUEUE DeviceQueue)
{
	KIRQL OldIrql = KfRaiseIrql(DISPATCH_LEVEL);
	PKDEVICE_QUEUE_ENTRY Entry = nullptr;
	if (IsListEmpty(&DeviceQueue->DeviceListHead)) {
		DeviceQueue->Busy = FALSE;
	}
	else {
		PLIST_ENTRY ListEntry = RemoveHeadList(&DeviceQueue->DeviceListHead);
		Entry = XK_CONTAINING(ListEntry, KDEVICE_QUEUE_ENTRY, DeviceListEntry);
		Entry->Inserted = FALSE;
	}
	KfLowerIrql(OldIrql);
	return Entry;
}
XK_EXPORT(KeRemoveDeviceQueue);

extern "C" EXPORTNUM(133) PKDEVICE_QUEUE_ENTRY XBOXAPI KeRemoveByKeyDeviceQueue(PKDEVICE_QUEUE DeviceQueue, ULONG SortKey)
{
	KIRQL OldIrql = KfRaiseIrql(DISPATCH_LEVEL);
	PKDEVICE_QUEUE_ENTRY Entry = nullptr;
	if (IsListEmpty(&DeviceQueue->DeviceListHead)) {
		DeviceQueue->Busy = FALSE;
	}
	else {
		// Return the first entry whose SortKey is >= the requested key, else the
		// head of the queue (NT semantics).
		PLIST_ENTRY Head = &DeviceQueue->DeviceListHead;
		PLIST_ENTRY ListEntry = Head->Flink;
		while (ListEntry != Head) {
			PKDEVICE_QUEUE_ENTRY Current = XK_CONTAINING(ListEntry, KDEVICE_QUEUE_ENTRY, DeviceListEntry);
			if (Current->SortKey >= SortKey) {
				break;
			}
			ListEntry = ListEntry->Flink;
		}
		if (ListEntry == Head) {
			ListEntry = Head->Flink;
		}
		list_remove(ListEntry);
		Entry = XK_CONTAINING(ListEntry, KDEVICE_QUEUE_ENTRY, DeviceListEntry);
		Entry->Inserted = FALSE;
	}
	KfLowerIrql(OldIrql);
	return Entry;
}
XK_EXPORT(KeRemoveByKeyDeviceQueue);

extern "C" EXPORTNUM(135) BOOLEAN XBOXAPI KeRemoveEntryDeviceQueue(PKDEVICE_QUEUE DeviceQueue, PKDEVICE_QUEUE_ENTRY DeviceQueueEntry)
{
	KIRQL OldIrql = KfRaiseIrql(DISPATCH_LEVEL);
	BOOLEAN WasInserted = DeviceQueueEntry->Inserted;
	if (WasInserted) {
		DeviceQueueEntry->Inserted = FALSE;
		list_remove(&DeviceQueueEntry->DeviceListEntry);
	}
	KfLowerIrql(OldIrql);
	return WasInserted;
}
XK_EXPORT(KeRemoveEntryDeviceQueue);
