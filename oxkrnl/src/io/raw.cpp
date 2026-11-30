/*
* SPDX-License-Identifier: GPL-2.0+
*
* ergo720                Copyright (c) 2024
*
* This program is free software; you can redistribute it
* and/or modify it under the terms of the GNU General Public
* License as published by the Free Software Foundation; either
* version 2 of the License, or (at your option) any later version.
*
* This program is distributed in the hope that it will be useful,
* but WITHOUT ANY WARRANTY; without even the implied warranty
* of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
* GNU General Public License for more details.
*
* You should have received a copy of the GNU General Public License
* along with this program; if not, write to the Free Software Foundation, Inc.,
* 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.
*/

// Ported from nboxkrnl src/io/raw/raw.cpp @ 9c81dbfa358db6872d26652d9c6dc5988de87f58; see oxkrnl/NOTICE.
// Adapted: raw reads/writes go to the HDD partition via the real block helper
// (HddReadPartition/HddWritePartition), not a host hypercall.

#include "raw.hpp"
#include "hdd.hpp"
#include <assert.h>


static NTSTATUS XBOXAPI RawIrpCreate(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI RawIrpClose(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI RawIrpRead(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI RawIrpWrite(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI RawIrpDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI RawIrpFileSystemControl(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI RawIrpCleanup(PDEVICE_OBJECT DeviceObject, PIRP Irp);

static DRIVER_OBJECT RawDriverObject = {
	nullptr,                               // DriverStartIo
	nullptr,                               // DriverDeleteDevice
	IopUnimplementedDriverDismountVolume,  // DriverDismountVolume
	{
		RawIrpCreate,                   // IRP_MJ_CREATE
		RawIrpClose,                    // IRP_MJ_CLOSE
		RawIrpRead,                     // IRP_MJ_READ
		RawIrpWrite,                    // IRP_MJ_WRITE
		IopUnimplementedDeviceRequest,  // IRP_MJ_QUERY_INFORMATION
		IopUnimplementedDeviceRequest,  // IRP_MJ_SET_INFORMATION
		IopUnimplementedDeviceRequest,  // IRP_MJ_FLUSH_BUFFERS
		IopUnimplementedDeviceRequest,  // IRP_MJ_QUERY_VOLUME_INFORMATION
		IoInvalidDeviceRequest,         // IRP_MJ_DIRECTORY_CONTROL
		RawIrpFileSystemControl,        // IRP_MJ_FILE_SYSTEM_CONTROL
		RawIrpDeviceControl,            // IRP_MJ_DEVICE_CONTROL
		IoInvalidDeviceRequest,         // IRP_MJ_INTERNAL_DEVICE_CONTROL
		IoInvalidDeviceRequest,         // IRP_MJ_SHUTDOWN
		RawIrpCleanup,                  // IRP_MJ_CLEANUP
	}
};


static VOID RawVolumeLockExclusive(PRAW_VOLUME_EXTENSION VolumeExtension)
{
	KeEnterCriticalRegion();
	ExAcquireReadWriteLockExclusive(&VolumeExtension->VolumeMutex);
}

static VOID RawVolumeLockShared(PRAW_VOLUME_EXTENSION VolumeExtension)
{
	KeEnterCriticalRegion();
	ExAcquireReadWriteLockShared(&VolumeExtension->VolumeMutex);
}

static VOID RawVolumeUnlock(PRAW_VOLUME_EXTENSION VolumeExtension)
{
	ExReleaseReadWriteLock(&VolumeExtension->VolumeMutex);
	KeLeaveCriticalRegion();
}

static NTSTATUS RawCompleteRequest(PIRP Irp, NTSTATUS Status, PRAW_VOLUME_EXTENSION VolumeExtension)
{
	RawVolumeUnlock(VolumeExtension);
	Irp->IoStatus.Status = Status;
	IofCompleteRequest(Irp, IO_NO_INCREMENT);
	return Status;
}

static VOID RawDeleteVolume(PDEVICE_OBJECT DeviceObject)
{
	PRAW_VOLUME_EXTENSION VolumeExtension = (PRAW_VOLUME_EXTENSION)DeviceObject->DeviceExtension;

	// NOTE: we never delete the HDD TargetDeviceObject
	PDEVICE_OBJECT TargetDeviceObject = VolumeExtension->TargetDeviceObject;
	ULONG DeviceObjectHasName = DeviceObject->Flags & DO_DEVICE_HAS_NAME;
	assert(VolumeExtension->Dismounted);
	assert(VolumeExtension->TargetDeviceObject);

	// Set DeletePending flag so that new open requests in IoParseDevice will now fail
	IoDeleteDevice(DeviceObject);

	// (A dismount already left the partition, which may have a new volume now.)
	KIRQL OldIrql = KeRaiseIrqlToDpcLevel();
	if (TargetDeviceObject->MountedOrSelfDevice == DeviceObject) {
		TargetDeviceObject->MountedOrSelfDevice = nullptr;
	}
	KfLowerIrql(OldIrql);

	if (!DeviceObjectHasName) {
		ObfDereferenceObject(DeviceObject);
	}
}

// FSCTL_DISMOUNT_VOLUME (XAPI, after it formats a partition through this
// volume): refuse further requests and leave the partition, so the next
// open mounts the new file system.  The device goes when its last handle
// closes (RawIrpClose).
static NTSTATUS XBOXAPI RawIrpFileSystemControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PRAW_VOLUME_EXTENSION VolumeExtension = (PRAW_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	RawVolumeLockExclusive(VolumeExtension);
	PIO_STACK_LOCATION IrpStackPointer = IoGetCurrentIrpStackLocation(Irp);
	if (IrpStackPointer->Parameters.FileSystemControl.FsControlCode != FSCTL_DISMOUNT_VOLUME) {
		return RawCompleteRequest(Irp, STATUS_INVALID_DEVICE_REQUEST, VolumeExtension);
	}
	if (VolumeExtension->Dismounted) {
		return RawCompleteRequest(Irp, STATUS_VOLUME_DISMOUNTED, VolumeExtension);
	}
	VolumeExtension->Dismounted = TRUE;
	KIRQL OldIrql = KeRaiseIrqlToDpcLevel();
	if (VolumeExtension->TargetDeviceObject->MountedOrSelfDevice == DeviceObject) {
		VolumeExtension->TargetDeviceObject->MountedOrSelfDevice = nullptr;
	}
	KfLowerIrql(OldIrql);
	return RawCompleteRequest(Irp, STATUS_SUCCESS, VolumeExtension);
}

NTSTATUS RawCreateVolume(PDEVICE_OBJECT DeviceObject)
{
	// NOTE: This is called while holding DeviceObject->DeviceLock

	switch (DeviceObject->DeviceType)
	{
	default:
	case FILE_DEVICE_MEDIA_BOARD: // TODO
		xk_panic("RIP %s: Unimplemented DeviceType %u", __func__, DeviceObject->DeviceType);

	case FILE_DEVICE_DISK:
		break;
	}

	PDEVICE_OBJECT RawDeviceObject;
	NTSTATUS Status = IoCreateDevice(&RawDriverObject, sizeof(RAW_VOLUME_EXTENSION), nullptr, FILE_DEVICE_DISK_FILE_SYSTEM, FALSE, &RawDeviceObject);
	if (!NT_SUCCESS(Status)) {
		return Status;
	}

	RawDeviceObject->StackSize = RawDeviceObject->StackSize + DeviceObject->StackSize;
	RawDeviceObject->SectorSize = DeviceObject->SectorSize;

	if (RawDeviceObject->AlignmentRequirement < DeviceObject->AlignmentRequirement) {
		RawDeviceObject->AlignmentRequirement = DeviceObject->AlignmentRequirement;
	}

	if (DeviceObject->Flags & DO_SCATTER_GATHER_IO) {
		RawDeviceObject->Flags |= DO_SCATTER_GATHER_IO;
	}

	if (DeviceObject->Flags & DO_DIRECT_IO) {
		RawDeviceObject->Flags |= DO_DIRECT_IO;
	}

	PRAW_VOLUME_EXTENSION VolumeExtension = (PRAW_VOLUME_EXTENSION)RawDeviceObject->DeviceExtension;

	VolumeExtension->TargetDeviceObject = DeviceObject;
	ExInitializeReadWriteLock(&VolumeExtension->VolumeMutex);

	RawDeviceObject->Flags &= ~DO_DEVICE_INITIALIZING;

	DeviceObject->MountedOrSelfDevice = RawDeviceObject;

	return STATUS_SUCCESS;
}

static NTSTATUS XBOXAPI RawIrpCreate(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PRAW_VOLUME_EXTENSION VolumeExtension = (PRAW_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	RawVolumeLockExclusive(VolumeExtension);

	PIO_STACK_LOCATION IrpStackPointer = IoGetCurrentIrpStackLocation(Irp);
	POBJECT_STRING RemainingName = IrpStackPointer->Parameters.Create.RemainingName;
	PFILE_OBJECT FileObject = IrpStackPointer->FileObject;
	PFILE_OBJECT RelatedFileObject = FileObject->RelatedFileObject;
	ACCESS_MASK DesiredAccess = IrpStackPointer->Parameters.Create.DesiredAccess;
	USHORT ShareAccess = IrpStackPointer->Parameters.Create.ShareAccess;
	ULONG Disposition = (IrpStackPointer->Parameters.Create.Options >> 24) & 0xFF;
	ULONG CreateOptions = IrpStackPointer->Parameters.Create.Options & 0xFFFFFF;

	// Files and directories don't exist on a raw fs, so all relative operations are not supported
	if (VolumeExtension->Dismounted) {
		return RawCompleteRequest(Irp, STATUS_VOLUME_DISMOUNTED, VolumeExtension);
	}

	if (RelatedFileObject) {
		return RawCompleteRequest(Irp, STATUS_INVALID_PARAMETER, VolumeExtension);
	}

	if (RemainingName->Length) {
		return RawCompleteRequest(Irp, STATUS_OBJECT_PATH_NOT_FOUND, VolumeExtension);
	}

	if ((Disposition != FILE_OPEN) && (Disposition != FILE_OPEN_IF)) {
		return RawCompleteRequest(Irp, STATUS_ACCESS_DENIED, VolumeExtension);
	}

	if (CreateOptions & FILE_DIRECTORY_FILE) {
		return RawCompleteRequest(Irp, STATUS_NOT_A_DIRECTORY, VolumeExtension);
	}

	if (VolumeExtension->ShareAccess.OpenCount == 0) {
		IoSetShareAccess(DesiredAccess, ShareAccess, FileObject, &VolumeExtension->ShareAccess);
	}
	else {
		if (NTSTATUS Status = IoCheckShareAccess(DesiredAccess, ShareAccess, FileObject, &VolumeExtension->ShareAccess, TRUE); !NT_SUCCESS(Status)) {
			return RawCompleteRequest(Irp, Status, VolumeExtension);
		}
	}

	// No host I/O required: we read raw bytes straight from the device
	FileObject->Flags |= FO_NO_INTERMEDIATE_BUFFERING;
	Irp->IoStatus.Information = FILE_OPENED;

	return RawCompleteRequest(Irp, STATUS_SUCCESS, VolumeExtension);
}

static NTSTATUS XBOXAPI RawIrpClose(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PRAW_VOLUME_EXTENSION VolumeExtension = (PRAW_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	RawVolumeLockExclusive(VolumeExtension);

	if ((VolumeExtension->ShareAccess.OpenCount == 0) && VolumeExtension->Dismounted) {
		RawVolumeUnlock(VolumeExtension);
		RawDeleteVolume(DeviceObject);
	}
	else {
		RawVolumeUnlock(VolumeExtension);
	}

	Irp->IoStatus.Status = STATUS_SUCCESS;
	IofCompleteRequest(Irp, IO_NO_INCREMENT);

	return STATUS_SUCCESS;
}

static NTSTATUS XBOXAPI RawIrpRead(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PRAW_VOLUME_EXTENSION VolumeExtension = (PRAW_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	RawVolumeLockShared(VolumeExtension);

	PIO_STACK_LOCATION IrpStackPointer = IoGetCurrentIrpStackLocation(Irp);
	PFILE_OBJECT FileObject = IrpStackPointer->FileObject;
	ULONG Length = IrpStackPointer->Parameters.Read.Length;
	LARGE_INTEGER FileOffset = IrpStackPointer->Parameters.Read.ByteOffset;
	PVOID Buffer = Irp->UserBuffer;
	PDEVICE_OBJECT TargetDeviceObject = VolumeExtension->TargetDeviceObject;

	if (TargetDeviceObject->DeviceType != FILE_DEVICE_DISK) {
		xk_panic("RIP %s: Unimplemented DeviceType %u", __func__, TargetDeviceObject->DeviceType);
	}

	if (VolumeExtension->Dismounted) {
		return RawCompleteRequest(Irp, STATUS_VOLUME_DISMOUNTED, VolumeExtension);
	}

	if (FileObject->Flags & FO_CLEANUP_COMPLETE) {
		return RawCompleteRequest(Irp, STATUS_FILE_CLOSED, VolumeExtension);
	}

	if (FileObject->Flags & FO_NO_INTERMEDIATE_BUFFERING) {
		if ((FileOffset.u.LowPart & (DeviceObject->SectorSize - 1)) || (Length & (DeviceObject->SectorSize - 1))) {
			return RawCompleteRequest(Irp, STATUS_INVALID_PARAMETER, VolumeExtension);
		}
	}

	if (Length == 0) {
		Irp->IoStatus.Information = 0;
		return RawCompleteRequest(Irp, STATUS_SUCCESS, VolumeExtension);
	}

	NTSTATUS Status = HddReadPartition(TargetDeviceObject, (ULONGLONG)FileOffset.QuadPart, Length, Buffer);
	if (NT_SUCCESS(Status)) {
		if (FileObject->Flags & FO_SYNCHRONOUS_IO) {
			FileObject->CurrentByteOffset.QuadPart += Length;
		}
		Irp->IoStatus.Information = Length;
	}
	else {
		Irp->IoStatus.Information = 0;
	}

	return RawCompleteRequest(Irp, Status, VolumeExtension);
}

static NTSTATUS XBOXAPI RawIrpWrite(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PRAW_VOLUME_EXTENSION VolumeExtension = (PRAW_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	RawVolumeLockExclusive(VolumeExtension);

	PIO_STACK_LOCATION IrpStackPointer = IoGetCurrentIrpStackLocation(Irp);
	PFILE_OBJECT FileObject = IrpStackPointer->FileObject;
	ULONG Length = IrpStackPointer->Parameters.Write.Length;
	LARGE_INTEGER FileOffset = IrpStackPointer->Parameters.Write.ByteOffset;
	PVOID Buffer = Irp->UserBuffer;
	PDEVICE_OBJECT TargetDeviceObject = VolumeExtension->TargetDeviceObject;

	if (TargetDeviceObject->DeviceType != FILE_DEVICE_DISK) {
		xk_panic("RIP %s: Unimplemented DeviceType %u", __func__, TargetDeviceObject->DeviceType);
	}

	if (VolumeExtension->Dismounted) {
		return RawCompleteRequest(Irp, STATUS_VOLUME_DISMOUNTED, VolumeExtension);
	}

	if (FileObject->Flags & FO_CLEANUP_COMPLETE) {
		return RawCompleteRequest(Irp, STATUS_FILE_CLOSED, VolumeExtension);
	}

	if (FileOffset.QuadPart == -1) {
		return RawCompleteRequest(Irp, STATUS_INVALID_PARAMETER, VolumeExtension);
	}

	if (FileObject->Flags & FO_NO_INTERMEDIATE_BUFFERING) {
		if ((FileOffset.u.LowPart & (DeviceObject->SectorSize - 1)) || (Length & (DeviceObject->SectorSize - 1))) {
			return RawCompleteRequest(Irp, STATUS_INVALID_PARAMETER, VolumeExtension);
		}
	}

	if (Length == 0) {
		Irp->IoStatus.Information = 0;
		return RawCompleteRequest(Irp, STATUS_SUCCESS, VolumeExtension);
	}

	NTSTATUS Status = HddWritePartition(TargetDeviceObject, (ULONGLONG)FileOffset.QuadPart, Length, Buffer);
	if (NT_SUCCESS(Status)) {
		if (FileObject->Flags & FO_SYNCHRONOUS_IO) {
			FileObject->CurrentByteOffset.QuadPart += Length;
		}
		Irp->IoStatus.Information = Length;
	}
	else {
		Irp->IoStatus.Information = 0;
	}

	return RawCompleteRequest(Irp, Status, VolumeExtension);
}

NTSTATUS XBOXAPI RawIrpDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PRAW_VOLUME_EXTENSION VolumeExtension = (PRAW_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	RawVolumeLockShared(VolumeExtension);

	if (VolumeExtension->Dismounted) {
		return RawCompleteRequest(Irp, STATUS_VOLUME_DISMOUNTED, VolumeExtension);
	}

	PDEVICE_OBJECT TargetDeviceObject = VolumeExtension->TargetDeviceObject;

	if (TargetDeviceObject->DeviceType == FILE_DEVICE_MEDIA_BOARD) { // TODO
		xk_panic("RIP %s: Unimplemented DeviceType %u", __func__, TargetDeviceObject->DeviceType);
	}

	// Pass the control request down to the HDD device (it completes synchronously),
	// then release our lock.
	IoCopyCurrentIrpStackLocationToNext(Irp);
	NTSTATUS Status = IofCallDriver(TargetDeviceObject, Irp);
	RawVolumeUnlock(VolumeExtension);

	return Status;
}

static NTSTATUS XBOXAPI RawIrpCleanup(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PRAW_VOLUME_EXTENSION VolumeExtension = (PRAW_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	RawVolumeLockExclusive(VolumeExtension);

	PIO_STACK_LOCATION IrpStackPointer = IoGetCurrentIrpStackLocation(Irp);
	PFILE_OBJECT FileObject = IrpStackPointer->FileObject;
	IoRemoveShareAccess(FileObject, &VolumeExtension->ShareAccess);

	FileObject->Flags |= FO_CLEANUP_COMPLETE;

	return RawCompleteRequest(Irp, STATUS_SUCCESS, VolumeExtension);
}
