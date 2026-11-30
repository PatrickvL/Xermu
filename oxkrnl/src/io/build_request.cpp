// SPDX-License-Identifier: GPL-2.0-or-later
//
// oxkrnl - the open Xbox kernel.
//
// IRPs built for kernel-mode callers (XAPI's and the titles' drivers talk to
// a device object directly): IoBuildAsynchronousFsdRequest,
// IoBuildSynchronousFsdRequest, IoBuildDeviceIoControlRequest, and the
// Xbox's own shorthands that also send them and wait,
// IoSynchronousFsdRequest and IoSynchronousDeviceIoControlRequest.  NT
// semantics (ReactOS and Cxbx-Reloaded's declarations as references): no
// file object; the synchronous ones signal the caller's KEVENT (which is
// not an object to dereference, IRP_SYNCHRONOUS_API) and belong to the
// calling thread; buffers are the callers' own (UserBuffer), as the
// kernel's drivers take them.
#include "io.hpp"
#include "iop.hpp"

extern "C" {

PIRP XBOXAPI IoBuildAsynchronousFsdRequest
(
	ULONG MajorFunction,
	PDEVICE_OBJECT DeviceObject,
	PVOID Buffer,
	ULONG Length,
	PLARGE_INTEGER StartingOffset,
	PIO_STATUS_BLOCK IoStatusBlock
)
{
	PIRP Irp = IoAllocateIrp(DeviceObject->StackSize);
	if (!Irp) {
		return nullptr;
	}
	Irp->Tail.Overlay.Thread = (PETHREAD)KeGetCurrentThread();
	Irp->UserIosb = IoStatusBlock;

	PIO_STACK_LOCATION IrpStackPointer = IoGetNextIrpStackLocation(Irp);
	IrpStackPointer->MajorFunction = (UCHAR)MajorFunction;
	if ((MajorFunction == IRP_MJ_READ) || (MajorFunction == IRP_MJ_WRITE)) {
		Irp->UserBuffer = Buffer;
		Irp->Flags = (MajorFunction == IRP_MJ_READ) ? IRP_READ_OPERATION : 0;
		IrpStackPointer->Parameters.Read.Length = Length;
		if (StartingOffset) {
			IrpStackPointer->Parameters.Read.ByteOffset = *StartingOffset;
		}
	}
	return Irp;
}
XK_EXPORT(IoBuildAsynchronousFsdRequest);

PIRP XBOXAPI IoBuildSynchronousFsdRequest
(
	ULONG MajorFunction,
	PDEVICE_OBJECT DeviceObject,
	PVOID Buffer,
	ULONG Length,
	PLARGE_INTEGER StartingOffset,
	PKEVENT Event,
	PIO_STATUS_BLOCK IoStatusBlock
)
{
	PIRP Irp = IoBuildAsynchronousFsdRequest(MajorFunction, DeviceObject, Buffer, Length, StartingOffset, IoStatusBlock);
	if (Irp) {
		Irp->UserEvent = Event;
		Irp->Flags |= IRP_SYNCHRONOUS_API;
		IopQueueThreadIrp(Irp);
	}
	return Irp;
}
XK_EXPORT(IoBuildSynchronousFsdRequest);

PIRP XBOXAPI IoBuildDeviceIoControlRequest
(
	ULONG IoControlCode,
	PDEVICE_OBJECT DeviceObject,
	PVOID InputBuffer,
	ULONG InputBufferLength,
	PVOID OutputBuffer,
	ULONG OutputBufferLength,
	BOOLEAN InternalDeviceIoControl,
	PKEVENT Event,
	PIO_STATUS_BLOCK IoStatusBlock
)
{
	PIRP Irp = IoAllocateIrp(DeviceObject->StackSize);
	if (!Irp) {
		return nullptr;
	}
	Irp->Tail.Overlay.Thread = (PETHREAD)KeGetCurrentThread();
	Irp->UserBuffer = OutputBuffer;
	Irp->UserEvent = Event;
	Irp->UserIosb = IoStatusBlock;
	Irp->Flags = IRP_SYNCHRONOUS_API;

	PIO_STACK_LOCATION IrpStackPointer = IoGetNextIrpStackLocation(Irp);
	IrpStackPointer->MajorFunction = InternalDeviceIoControl ? IRP_MJ_INTERNAL_DEVICE_CONTROL : IRP_MJ_DEVICE_CONTROL;
	IrpStackPointer->Parameters.DeviceIoControl.OutputBufferLength = OutputBufferLength;
	IrpStackPointer->Parameters.DeviceIoControl.InputBufferLength = InputBufferLength;
	IrpStackPointer->Parameters.DeviceIoControl.IoControlCode = IoControlCode;
	IrpStackPointer->Parameters.DeviceIoControl.InputBuffer = InputBuffer;

	IopQueueThreadIrp(Irp);
	return Irp;
}
XK_EXPORT(IoBuildDeviceIoControlRequest);

}  // extern "C"

namespace {

// Send a built synchronous IRP and wait for it; its status block's status.
NTSTATUS IopSendSynchronousRequest(PDEVICE_OBJECT DeviceObject, PIRP Irp, KEVENT *Event, IO_STATUS_BLOCK *IoStatusBlock)
{
	NTSTATUS Status = IofCallDriver(DeviceObject, Irp);
	if (Status == STATUS_PENDING) {
		KeWaitForSingleObject(Event, Executive, KernelMode, FALSE, nullptr);
		Status = IoStatusBlock->Status;
	}
	return Status;
}

}  // namespace

extern "C" {

NTSTATUS XBOXAPI IoSynchronousFsdRequest
(
	ULONG MajorFunction,
	PDEVICE_OBJECT DeviceObject,
	PVOID Buffer,
	ULONG Length,
	PLARGE_INTEGER StartingOffset
)
{
	KEVENT Event;
	KeInitializeEvent(&Event, NotificationEvent, FALSE);
	IO_STATUS_BLOCK IoStatusBlock = {};
	PIRP Irp = IoBuildSynchronousFsdRequest(MajorFunction, DeviceObject, Buffer, Length, StartingOffset, &Event, &IoStatusBlock);
	if (!Irp) {
		return STATUS_INSUFFICIENT_RESOURCES;
	}
	return IopSendSynchronousRequest(DeviceObject, Irp, &Event, &IoStatusBlock);
}
XK_EXPORT(IoSynchronousFsdRequest);

NTSTATUS XBOXAPI IoSynchronousDeviceIoControlRequest
(
	ULONG IoControlCode,
	PDEVICE_OBJECT DeviceObject,
	PVOID InputBuffer,
	ULONG InputBufferLength,
	PVOID OutputBuffer,
	ULONG OutputBufferLength,
	PULONG ReturnedOutputBufferLength,
	BOOLEAN InternalDeviceIoControl
)
{
	KEVENT Event;
	KeInitializeEvent(&Event, NotificationEvent, FALSE);
	IO_STATUS_BLOCK IoStatusBlock = {};
	PIRP Irp = IoBuildDeviceIoControlRequest(IoControlCode, DeviceObject, InputBuffer, InputBufferLength, OutputBuffer,
		OutputBufferLength, InternalDeviceIoControl, &Event, &IoStatusBlock);
	if (!Irp) {
		return STATUS_INSUFFICIENT_RESOURCES;
	}
	NTSTATUS Status = IopSendSynchronousRequest(DeviceObject, Irp, &Event, &IoStatusBlock);
	if (ReturnedOutputBufferLength) {
		*ReturnedOutputBufferLength = IoStatusBlock.Information;
	}
	return Status;
}
XK_EXPORT(IoSynchronousDeviceIoControlRequest);

}  // extern "C"
