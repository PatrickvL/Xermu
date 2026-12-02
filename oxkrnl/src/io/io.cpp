/*
* SPDX-License-Identifier: GPL-2.0+
*
* ergo720                Copyright (c) 2023
* PatrickvL              Copyright (c) 2026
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

// Ported from nboxkrnl src/io/io.cpp @ 9c81dbfa358db6872d26652d9c6dc5988de87f58; see oxkrnl/NOTICE.
// Adapted: the host-hypercall drivers become real ones (HddInitDriver, below);
// IoInitSystem no longer re-reads the EEPROM (the kernel does that at boot);
// IoDeleteSymbolicLink is this kernel's own; KeInitializeApc takes our KTHREAD
// directly (no ETHREAD.Tcb member).

#include "io.hpp"
#include "ata.hpp"
#include "idex.hpp"
#include "iop.hpp"

// Requests marked with IoMarkIrpMustComplete and not yet completed.
static volatile LONG g_must_complete_pending;

LONG xk_must_complete_irps() { return g_must_complete_pending; }

// Before a shutdown or quick reboot: lets marked requests finish (up to
// `ms` milliseconds of waiting); returns how many are still pending.
LONG xk_wait_must_complete_irps(ULONG ms)
{
	for (ULONG waited = 0; g_must_complete_pending > 0 && waited < ms; ++waited) {
		LARGE_INTEGER t;
		t.QuadPart = -10000;
		KeDelayExecutionThread(0, 0, &t);
	}
	return g_must_complete_pending;
}
#include <string.h>


// RtlMapGenericMask (ordinal 297): maps the generic access bits of a mask onto
// the object type's specific rights.  Implemented here, where GENERIC_MAPPING is
// a complete type.
extern "C" VOID XBOXAPI RtlMapGenericMask(PACCESS_MASK AccessMask, PGENERIC_MAPPING GenericMapping)
{
	if (*AccessMask & GENERIC_READ) {
		*AccessMask |= GenericMapping->GenericRead;
	}
	if (*AccessMask & GENERIC_WRITE) {
		*AccessMask |= GenericMapping->GenericWrite;
	}
	if (*AccessMask & GENERIC_EXECUTE) {
		*AccessMask |= GenericMapping->GenericExecute;
	}
	if (*AccessMask & GENERIC_ALL) {
		*AccessMask |= GenericMapping->GenericAll;
	}
	*AccessMask &= ~(GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE | GENERIC_ALL);
}
XK_EXPORT(RtlMapGenericMask);

OBJECT_TYPE IoDeviceObjectType = {
	ExAllocatePoolWithTag,
	ExFreePool,
	nullptr,
	nullptr,
	IoParseDevice,
	&ObpDefaultObject,
	'iveD'
};
XK_EXPORT_DATA(IoDeviceObjectType);

OBJECT_TYPE IoFileObjectType = {
	ExAllocatePoolWithTag,
	ExFreePool,
	IopCloseFile,
	IopDeleteFile,
	IopParseFile,
	(PVOID)offsetof(FILE_OBJECT, Event.Header),
	'eliF'
};
XK_EXPORT_DATA(IoFileObjectType);

BOOLEAN IoInitSystem()
{
	// The EEPROM is already cached by the kernel at boot (smbus.cpp), so unlike
	// nboxkrnl we do not re-read it here.
	IdexInitializeChannel();
	AtaSelectTransferModes();
	if (!HddInitDriver()) {
		return FALSE;
	}

	if (!CdromInitDriver()) {
		return FALSE;
	}

	return TRUE;
}

// Called from main.cpp during start-up.
void xk_io_init()
{
	if (!IoInitSystem()) {
		xk_panic("I/O manager initialisation failed");
	}
}

PIRP XBOXAPI IoAllocateIrp
(
	CCHAR StackSize
)
{
	USHORT PacketSize = USHORT(sizeof(IRP) + StackSize * sizeof(IO_STACK_LOCATION));
	PIRP Irp = (PIRP)ExAllocatePoolWithTag(PacketSize, ' prI');
	if (Irp == nullptr) {
		return Irp;
	}

	IoInitializeIrp(Irp, PacketSize, StackSize);

	return Irp;
}
XK_EXPORT(IoAllocateIrp);

NTSTATUS XBOXAPI IoCheckShareAccess
(
	ACCESS_MASK DesiredAccess,
	ULONG DesiredShareAccess,
	PFILE_OBJECT FileObject,
	PSHARE_ACCESS ShareAccess,
	BOOLEAN Update
)
{
	FileObject->ReadAccess = !!(DesiredAccess & (FILE_EXECUTE | FILE_READ_DATA));
	FileObject->WriteAccess = !!(DesiredAccess & (FILE_WRITE_DATA | FILE_APPEND_DATA));
	FileObject->DeleteAccess = !!(DesiredAccess & DELETE);
	FileObject->Synchronize = !!(DesiredAccess & SYNCHRONIZE);

	if (FileObject->ReadAccess || FileObject->WriteAccess || FileObject->DeleteAccess) {
		FileObject->SharedRead = !!(DesiredShareAccess & FILE_SHARE_READ);
		FileObject->SharedWrite = !!(DesiredShareAccess & FILE_SHARE_WRITE);
		FileObject->SharedDelete = !!(DesiredShareAccess & FILE_SHARE_DELETE);

		UCHAR OpenCount = ShareAccess->OpenCount;
		if ((OpenCount == 255) ||
			(FileObject->ReadAccess && (ShareAccess->SharedRead < OpenCount)) ||
			(FileObject->WriteAccess && (ShareAccess->SharedWrite < OpenCount)) ||
			(FileObject->DeleteAccess && (ShareAccess->SharedDelete < OpenCount)) ||
			((ShareAccess->ReadAccess != 0) && !FileObject->SharedRead) ||
			((ShareAccess->WriteAccess != 0) && !FileObject->SharedWrite) ||
			((ShareAccess->DeleteAccess != 0) && !FileObject->SharedDelete)
			) {
			return STATUS_SHARING_VIOLATION;
		}
		else if (Update) {
			++ShareAccess->OpenCount;
			ShareAccess->ReadAccess += FileObject->ReadAccess;
			ShareAccess->WriteAccess += FileObject->WriteAccess;
			ShareAccess->DeleteAccess += FileObject->DeleteAccess;
			ShareAccess->SharedRead += FileObject->SharedRead;
			ShareAccess->SharedWrite += FileObject->SharedWrite;
			ShareAccess->SharedDelete += FileObject->SharedDelete;
		}
	}

	return STATUS_SUCCESS;
}
XK_EXPORT(IoCheckShareAccess);

NTSTATUS XBOXAPI IoCreateDevice
(
	PDRIVER_OBJECT DriverObject,
	ULONG DeviceExtensionSize,
	PSTRING DeviceName,
	ULONG DeviceType,
	BOOLEAN Exclusive,
	PDEVICE_OBJECT *DeviceObject
)
{
	*DeviceObject = nullptr;

	ULONG Attributes = 0;
	if (DeviceName) {
		Attributes |= OBJ_PERMANENT;
	}
	if (Exclusive) {
		Attributes |= OBJ_EXCLUSIVE;
	}

	OBJECT_ATTRIBUTES ObjectAttributes;
	InitializeObjectAttributes(&ObjectAttributes, DeviceName, Attributes, nullptr);
	ULONG ObjectSize = sizeof(DEVICE_OBJECT) + DeviceExtensionSize;
	PDEVICE_OBJECT CreatedDeviceObject;
	NTSTATUS Status = ObCreateObject(&IoDeviceObjectType, &ObjectAttributes, ObjectSize, (PVOID *)&CreatedDeviceObject);

	if (!NT_SUCCESS(Status)) {
		return Status;
	}

	memset(CreatedDeviceObject, 0, ObjectSize);
	CreatedDeviceObject->Type = IO_TYPE_DEVICE;
	CreatedDeviceObject->Size = (USHORT)ObjectSize;
	CreatedDeviceObject->DeviceType = (UCHAR)DeviceType;

	if ((DeviceType == FILE_DEVICE_DISK) || (DeviceType == FILE_DEVICE_MEMORY_UNIT) || (DeviceType == FILE_DEVICE_CD_ROM) || (DeviceType == FILE_DEVICE_MEDIA_BOARD)) {
		KeInitializeEvent(&CreatedDeviceObject->DeviceLock, SynchronizationEvent, TRUE);
		CreatedDeviceObject->MountedOrSelfDevice = nullptr;
	}
	else {
		CreatedDeviceObject->MountedOrSelfDevice = CreatedDeviceObject;
	}

	CreatedDeviceObject->AlignmentRequirement = 0;
	CreatedDeviceObject->Flags = DO_DEVICE_INITIALIZING;
	if (DeviceName) {
		CreatedDeviceObject->Flags |= DO_DEVICE_HAS_NAME;
	}
	if (Exclusive) {
		CreatedDeviceObject->Flags |= DO_EXCLUSIVE;
	}
	CreatedDeviceObject->DeviceExtension = DeviceExtensionSize ? CreatedDeviceObject + 1 : nullptr;
	CreatedDeviceObject->StackSize = 1;
	KeInitializeDeviceQueue(&CreatedDeviceObject->DeviceQueue);

	HANDLE Handle;
	Status = ObInsertObject(CreatedDeviceObject, &ObjectAttributes, 1, &Handle);
	if (NT_SUCCESS(Status)) {
		*DeviceObject = CreatedDeviceObject;
		CreatedDeviceObject->DriverObject = DriverObject;
		NtClose(Handle);
	}

	return Status;
}
XK_EXPORT(IoCreateDevice);

NTSTATUS XBOXAPI IoCreateFile
(
	PHANDLE FileHandle,
	ACCESS_MASK DesiredAccess,
	POBJECT_ATTRIBUTES ObjectAttributes,
	PIO_STATUS_BLOCK IoStatusBlock,
	PLARGE_INTEGER AllocationSize,
	ULONG FileAttributes,
	ULONG ShareAccess,
	ULONG Disposition,
	ULONG CreateOptions,
	ULONG Options
)
{
	if (Options & IO_CHECK_CREATE_PARAMETERS) {
		/* Validate parameters */

		if (FileAttributes & ~FILE_ATTRIBUTE_VALID_FLAGS) {
			return STATUS_INVALID_PARAMETER;
		}

		if (ShareAccess & ~FILE_SHARE_VALID_FLAGS) {
			return STATUS_INVALID_PARAMETER;
		}

		if (Disposition > FILE_MAXIMUM_DISPOSITION) {
			return STATUS_INVALID_PARAMETER;
		}

		if (CreateOptions & ~FILE_VALID_OPTION_FLAGS) {
			return STATUS_INVALID_PARAMETER;
		}

		if ((CreateOptions & (FILE_SYNCHRONOUS_IO_ALERT | FILE_SYNCHRONOUS_IO_NONALERT)) && (!(DesiredAccess & SYNCHRONIZE))) {
			return STATUS_INVALID_PARAMETER;
		}

		if ((CreateOptions & FILE_DELETE_ON_CLOSE) && (!(DesiredAccess & DELETE))) {
			return STATUS_INVALID_PARAMETER;
		}

		if ((CreateOptions & (FILE_SYNCHRONOUS_IO_NONALERT | FILE_SYNCHRONOUS_IO_ALERT)) == (FILE_SYNCHRONOUS_IO_NONALERT | FILE_SYNCHRONOUS_IO_ALERT)){
			return STATUS_INVALID_PARAMETER;
		}

		// A directory open may only carry directory options and a disposition that
		// opens or creates (NT's IopCreateFile): both tests apply to
		// FILE_DIRECTORY_FILE requests only, hence the parentheses around the ||.
		if ((CreateOptions & FILE_DIRECTORY_FILE) && !(CreateOptions & FILE_NON_DIRECTORY_FILE) && ((CreateOptions & ~(FILE_DIRECTORY_FILE |
				FILE_SYNCHRONOUS_IO_ALERT |
				FILE_SYNCHRONOUS_IO_NONALERT |
				FILE_WRITE_THROUGH |
				FILE_COMPLETE_IF_OPLOCKED |
				FILE_OPEN_FOR_BACKUP_INTENT |
				FILE_DELETE_ON_CLOSE |
				FILE_OPEN_FOR_FREE_SPACE_QUERY |
				FILE_OPEN_BY_FILE_ID |
				FILE_OPEN_REPARSE_POINT))
			|| ((Disposition != FILE_CREATE)
				&& (Disposition != FILE_OPEN)
				&& (Disposition != FILE_OPEN_IF)))
			) {
			return STATUS_INVALID_PARAMETER;
		}

		if ((CreateOptions & FILE_COMPLETE_IF_OPLOCKED) && (CreateOptions & FILE_RESERVE_OPFILTER)) {
			return STATUS_INVALID_PARAMETER;
		}

		if ((CreateOptions & FILE_NO_INTERMEDIATE_BUFFERING) && (DesiredAccess & FILE_APPEND_DATA)) {
			return STATUS_INVALID_PARAMETER;
		}
	}

	LARGE_INTEGER CapturedAllocationSize;
	CapturedAllocationSize.QuadPart = AllocationSize ? AllocationSize->QuadPart : 0;

	OPEN_PACKET OpenPacket;
	OpenPacket.Type = IO_TYPE_OPEN_PACKET;
	OpenPacket.Size = sizeof(OPEN_PACKET);
	OpenPacket.ParseCheck = 0;
	OpenPacket.AllocationSize = CapturedAllocationSize;
	OpenPacket.CreateOptions = CreateOptions;
	OpenPacket.FileAttributes = (USHORT)FileAttributes;
	OpenPacket.ShareAccess = (USHORT)ShareAccess;
	OpenPacket.Disposition = Disposition;
	OpenPacket.QueryOnly = FALSE;
	OpenPacket.DeleteOnly = FALSE;
	OpenPacket.Options = Options;
	OpenPacket.RelatedFileObject = nullptr;
	OpenPacket.DesiredAccess = DesiredAccess;
	OpenPacket.FinalStatus = STATUS_SUCCESS;
	OpenPacket.FileObject = nullptr;
	OpenPacket.ObjectAttributes = ObjectAttributes;

	HANDLE Handle;
	NTSTATUS Status = ObOpenObjectByName(ObjectAttributes, nullptr, &OpenPacket, &Handle);

	BOOL SuccessfulIoParse = (BOOLEAN)(OpenPacket.ParseCheck == OPEN_PACKET_PATTERN);
	if (!NT_SUCCESS(Status) || !SuccessfulIoParse) {
		if (NT_SUCCESS(Status)) {
			NtClose(Handle);
			Status = STATUS_OBJECT_TYPE_MISMATCH;
		}

		if (!NT_SUCCESS(OpenPacket.FinalStatus)) {
			Status = OpenPacket.FinalStatus;

			if (NT_WARNING(Status)) {
				IoStatusBlock->Status = OpenPacket.FinalStatus;
				IoStatusBlock->Information = OpenPacket.Information;
			}
		}
		else if (OpenPacket.FileObject && !SuccessfulIoParse) {
			OpenPacket.FileObject->DeviceObject = nullptr;
			ObfDereferenceObject(OpenPacket.FileObject);
		}
	}
	else {
		OpenPacket.FileObject->Flags |= FO_HANDLE_CREATED;
		*FileHandle = Handle;
		IoStatusBlock->Information = OpenPacket.Information;
		IoStatusBlock->Status = OpenPacket.FinalStatus;
		Status = OpenPacket.FinalStatus;
	}

	if (SuccessfulIoParse && OpenPacket.FileObject) {
		ObfDereferenceObject(OpenPacket.FileObject);
	}

	return Status;
}
XK_EXPORT(IoCreateFile);

NTSTATUS XBOXAPI IoCreateSymbolicLink
(
	PSTRING SymbolicLinkName,
	PSTRING DeviceName
)
{
	// Must be an absolute path because the search below always starts from the root directory
	if (!DeviceName->Length || (DeviceName->Buffer[0] != OB_PATH_DELIMITER)) {
		return STATUS_INVALID_PARAMETER;
	}

	KIRQL OldIrql = ObLock();

	// Sanity check: ensure that the target object exists
	NTSTATUS Status;
	PVOID FoundObject, TargetObject;
	POBJECT_DIRECTORY Directory = ObpRootDirectoryObject;
	OBJECT_STRING FirstName, RemainingName, OriName = *DeviceName;
	while (true) {
		ObpParseName(&OriName, &FirstName, &RemainingName);

		if (RemainingName.Length && (RemainingName.Buffer[0] == OB_PATH_DELIMITER)) {
			// Another delimiter in the name is invalid
			Status = STATUS_INVALID_PARAMETER;
			ObUnlock(OldIrql);
			break;
		}

		if (FoundObject = ObpFindObjectInDirectory(Directory, &FirstName, TRUE); FoundObject == NULL_HANDLE) {
			Status = STATUS_INVALID_PARAMETER;
			ObUnlock(OldIrql);
			break;
		}

		POBJECT_HEADER Obj = GetObjHeader(FoundObject);
		if (RemainingName.Length == 0) {
			Status = STATUS_SUCCESS;
			++Obj->PointerCount;
			TargetObject = FoundObject;
			ObUnlock(OldIrql);
			break;
		}

		if (Obj->Type != &ObDirectoryObjectType) {
			// NOTE: ParseProcedure is supposed to parse the remaining part of the name

			if (Obj->Type->ParseProcedure == nullptr) {
				Status = STATUS_INVALID_PARAMETER;
				ObUnlock(OldIrql);
				break;
			}

			++Obj->PointerCount;
			ObUnlock(OldIrql);

			Status = Obj->Type->ParseProcedure(FoundObject, nullptr, OBJ_CASE_INSENSITIVE, DeviceName, &RemainingName, nullptr, &TargetObject);

			if (Status == STATUS_OBJECT_TYPE_MISMATCH) {
				OBJECT_ATTRIBUTES ObjectAttributes;
				InitializeObjectAttributes(&ObjectAttributes, DeviceName, OBJ_CASE_INSENSITIVE, nullptr);

				HANDLE Handle;
				IO_STATUS_BLOCK IoStatusBlock;
				Status = NtOpenFile(&Handle, 0, &ObjectAttributes, &IoStatusBlock, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_DIRECTORY_FILE);

				if (NT_SUCCESS(Status)) {
					Status = ObReferenceObjectByHandle(Handle, &IoFileObjectType, &TargetObject);
					NtClose(Handle);
				}
			}

			ObfDereferenceObject(FoundObject);

			break;
		}

		// Reset Directory to the FoundObject, which we know it's a directory object if we reach here. Otherwise, the code will keep looking for the objects specified
		// in RemainingName in the root directory that was set when this loop first started
		Directory = (POBJECT_DIRECTORY)FoundObject;
		OriName = RemainingName;
	}

	// If the check succeeded, create the sym link object and insert it into OB
	if (!NT_SUCCESS(Status)) {
		return Status;
	}

	ULONG DeviceNameLength = DeviceName->Length;
	OBJECT_ATTRIBUTES ObjectAttributes;
	InitializeObjectAttributes(&ObjectAttributes, SymbolicLinkName, OBJ_PERMANENT | OBJ_CASE_INSENSITIVE, nullptr);

	POBJECT_SYMBOLIC_LINK SymbolicObject;
	Status = ObCreateObject(&ObSymbolicLinkObjectType, &ObjectAttributes, sizeof(OBJECT_SYMBOLIC_LINK) + DeviceNameLength, (PVOID *)&SymbolicObject);

	if (NT_SUCCESS(Status)) {
		PCHAR LinkTargetBuffer = (PCHAR)(SymbolicObject + 1);
		strncpy(LinkTargetBuffer, DeviceName->Buffer, DeviceNameLength);

		SymbolicObject->LinkTargetObject = TargetObject;
		SymbolicObject->LinkTarget.Buffer = LinkTargetBuffer;
		SymbolicObject->LinkTarget.Length = (USHORT)DeviceNameLength;
		SymbolicObject->LinkTarget.MaximumLength = (USHORT)DeviceNameLength;

		HANDLE Handle;
		Status = ObInsertObject(SymbolicObject, &ObjectAttributes, 0, &Handle);
		if (NT_SUCCESS(Status)) {
			NtClose(Handle);
		}
	}
	else {
		ObfDereferenceObject(TargetObject);
	}

	return Status;
}
XK_EXPORT(IoCreateSymbolicLink);

VOID XBOXAPI IoDeleteDevice
(
	PDEVICE_OBJECT DeviceObject
)
{
	// Named devices use the permanent flag, so remove it so that we can actually delete it
	if (DeviceObject->Flags & DO_DEVICE_HAS_NAME) {
		ObMakeTemporaryObject(DeviceObject);
	}

	// Mark the device s being deleted so that IoParseDevice doesn't allow the opening/creation of new files with the device
	KIRQL OldIrql = IoLock();
	DeviceObject->DeletePending = TRUE;

	// When ReferenceCount is zero, no more files are open for this DeviceObject
	if (DeviceObject->ReferenceCount == 0) {
		IoUnlock(OldIrql);
		if (DeviceObject->DriverObject->DriverDeleteDevice) {
			DeviceObject->DriverObject->DriverDeleteDevice(DeviceObject);
		}
		else {
			ObfDereferenceObject(DeviceObject);
		}
	}
	else {
		IoUnlock(OldIrql);
	}
}
XK_EXPORT(IoDeleteDevice);

// This kernel's own IoDeleteSymbolicLink (nboxkrnl leaves it unimplemented).
NTSTATUS XBOXAPI IoDeleteSymbolicLink
(
	PSTRING SymbolicLinkName
)
{
	OBJECT_ATTRIBUTES ObjectAttributes;
	InitializeObjectAttributes(&ObjectAttributes, SymbolicLinkName, OBJ_CASE_INSENSITIVE, nullptr);
	HANDLE Handle;
	NTSTATUS Status = ObOpenObjectByName(&ObjectAttributes, &ObSymbolicLinkObjectType, nullptr, &Handle);
	if (!NT_SUCCESS(Status)) {
		return Status;
	}
	PVOID Object;
	Status = ObReferenceObjectByHandle(Handle, &ObSymbolicLinkObjectType, &Object);
	if (NT_SUCCESS(Status)) {
		ObMakeTemporaryObject(Object);   // the last close removes it from the name space
		ObfDereferenceObject(Object);
	}
	NtClose(Handle);
	return Status;
}
XK_EXPORT(IoDeleteSymbolicLink);

VOID XBOXAPI IoFreeIrp
(
	PIRP Irp
)
{
	// The system mapping of a scatter/gather IRP's segments (IopReadFile/IopWriteFile).
	if ((Irp->Flags & IRP_SCATTER_GATHER_OPERATION) && Irp->SegmentArray && xk_is_system_va((ULONG)Irp->UserBuffer)) {
		xk_free_system_pages((ULONG)Irp->UserBuffer);
	}
	ExFreePool(Irp);
}
XK_EXPORT(IoFreeIrp);

VOID XBOXAPI IoInitializeIrp
(
	PIRP Irp,
	USHORT PacketSize,
	CCHAR StackSize
)
{
	memset(Irp, 0, PacketSize);
	Irp->Type = (CSHORT)IO_TYPE_IRP;
	Irp->Size = PacketSize;
	Irp->StackCount = StackSize;
	Irp->CurrentLocation = StackSize + 1;
	InitializeListHead(&Irp->ThreadListEntry);
	Irp->Tail.Overlay.CurrentStackLocation = (PIO_STACK_LOCATION)((UCHAR *)Irp + sizeof(IRP) + (StackSize * sizeof(IO_STACK_LOCATION)));
}
XK_EXPORT(IoInitializeIrp);

NTSTATUS XBOXAPI IoInvalidDeviceRequest
(
	PDEVICE_OBJECT DeviceObject,
	PIRP Irp
)
{
	Irp->IoStatus.Status = STATUS_INVALID_DEVICE_REQUEST;
	IofCompleteRequest(Irp, IO_NO_INCREMENT);
	return STATUS_INVALID_DEVICE_REQUEST;
}
XK_EXPORT(IoInvalidDeviceRequest);

VOID XBOXAPI IoRemoveShareAccess
(
	PFILE_OBJECT FileObject,
	PSHARE_ACCESS ShareAccess
)
{
	if (FileObject->ReadAccess || FileObject->WriteAccess || FileObject->DeleteAccess) {
		--ShareAccess->OpenCount;

		if (FileObject->ReadAccess) {
			--ShareAccess->ReadAccess;
		}

		if (FileObject->WriteAccess) {
			--ShareAccess->WriteAccess;
		}

		if (FileObject->DeleteAccess) {
			--ShareAccess->DeleteAccess;
		}

		if (FileObject->SharedRead) {
			--ShareAccess->SharedRead;
		}

		if (FileObject->SharedWrite) {
			--ShareAccess->SharedWrite;
		}

		if (FileObject->SharedDelete) {
			--ShareAccess->SharedDelete;
		}
	}
}
XK_EXPORT(IoRemoveShareAccess);

VOID XBOXAPI IoSetShareAccess
(
	ULONG DesiredAccess,
	ULONG DesiredShareAccess,
	PFILE_OBJECT FileObject,
	PSHARE_ACCESS ShareAccess
)
{
	FileObject->ReadAccess = !!(DesiredAccess & (FILE_EXECUTE | FILE_READ_DATA));
	FileObject->WriteAccess = !!(DesiredAccess & (FILE_WRITE_DATA | FILE_APPEND_DATA));
	FileObject->DeleteAccess = !!(DesiredAccess & DELETE);
	FileObject->Synchronize = !!(DesiredAccess & SYNCHRONIZE);

	if (FileObject->ReadAccess || FileObject->WriteAccess || FileObject->DeleteAccess) {
		FileObject->SharedRead = !!(DesiredShareAccess & FILE_SHARE_READ);
		FileObject->SharedWrite = !!(DesiredShareAccess & FILE_SHARE_WRITE);
		FileObject->SharedDelete = !!(DesiredShareAccess & FILE_SHARE_DELETE);

		ShareAccess->OpenCount = 1;
		ShareAccess->ReadAccess = FileObject->ReadAccess;
		ShareAccess->WriteAccess = FileObject->WriteAccess;
		ShareAccess->DeleteAccess = FileObject->DeleteAccess;
		ShareAccess->SharedRead = FileObject->SharedRead;
		ShareAccess->SharedWrite = FileObject->SharedWrite;
		ShareAccess->SharedDelete = FileObject->SharedDelete;

	}
	else {
		ShareAccess->OpenCount = 0;
		ShareAccess->ReadAccess = 0;
		ShareAccess->WriteAccess = 0;
		ShareAccess->DeleteAccess = 0;
		ShareAccess->SharedRead = 0;
		ShareAccess->SharedWrite = 0;
		ShareAccess->SharedDelete = 0;
	}
}
XK_EXPORT(IoSetShareAccess);

NTSTATUS FASTCALL IofCallDriver
(
	PDEVICE_OBJECT DeviceObject,
	PIRP Irp
)
{
	// This passes the Irp to the next lower level driver in the chain and calls it

	--Irp->CurrentLocation;
	PIO_STACK_LOCATION IrpStackPointer = IoGetNextIrpStackLocation(Irp);
	Irp->Tail.Overlay.CurrentStackLocation = IrpStackPointer;
	IrpStackPointer->DeviceObject = DeviceObject;

	return DeviceObject->DriverObject->MajorFunction[IrpStackPointer->MajorFunction](DeviceObject, Irp);
}
XK_EXPORT(IofCallDriver);

VOID FASTCALL IofCompleteRequest
(
	PIRP Irp,
	CCHAR PriorityBoost
)
{
	if (Irp->CurrentLocation > (Irp->StackCount + 1) || // StackCount + 1 because IoInitializeIrp sets CurrentLocation as StackCount + 1
		(Irp->Type != IO_TYPE_IRP)) {
		KeBugCheckEx(MULTIPLE_IRP_COMPLETE_REQUESTS, (ULONG_PTR)Irp, __LINE__, 0, 0);
	}

	// This pops all PIO_STACK_LOCATIONs to see if a driver wants to be notified about the IO that just completed by calling its CompletionRoutine. Note that the CompletionRoutine
	// of a driver is stored in the PIO_STACK_LOCATION of the next driver, not on its own PIO_STACK_LOCATION
	PIO_STACK_LOCATION IrpStackPointer = IoGetCurrentIrpStackLocation(Irp);
	for (++Irp->CurrentLocation, ++Irp->Tail.Overlay.CurrentStackLocation;
		Irp->CurrentLocation <= (CCHAR)(Irp->StackCount + 1);
		++IrpStackPointer, ++Irp->CurrentLocation, ++Irp->Tail.Overlay.CurrentStackLocation) {

		if (IrpStackPointer->Control & SL_MUST_COMPLETE) {
			IrpStackPointer->Control &= ~SL_MUST_COMPLETE;
			__atomic_fetch_sub(&g_must_complete_pending, 1, __ATOMIC_SEQ_CST);
		}

		Irp->PendingReturned = (BOOLEAN)(IrpStackPointer->Control & SL_PENDING_RETURNED);

		if ((NT_SUCCESS(Irp->IoStatus.Status) && (IrpStackPointer->Control & SL_INVOKE_ON_SUCCESS)) ||
			(!NT_SUCCESS(Irp->IoStatus.Status) && (IrpStackPointer->Control & SL_INVOKE_ON_ERROR))) {

			ZeroIrpStackLocation(IrpStackPointer);

			NTSTATUS Status = IrpStackPointer->CompletionRoutine((PDEVICE_OBJECT)(Irp->CurrentLocation == (CCHAR)(Irp->StackCount + 1) ?
				nullptr : IoGetCurrentIrpStackLocation(Irp)->DeviceObject),
				Irp,
				IrpStackPointer->Context);

			if (Status == STATUS_MORE_PROCESSING_REQUIRED) {
				return;
			}
		}
		else {
			if (Irp->PendingReturned && (Irp->CurrentLocation <= Irp->StackCount)) {
				IoMarkIrpPending(Irp);
			}
			ZeroIrpStackLocation(IrpStackPointer);
		}
	}

	if (Irp->Flags & (IRP_MOUNT_COMPLETION)) {
		xk_panic("RIP %s: SL_MUST_COMPLETE not implemented", __func__);
	}

	if (Irp->Flags & IRP_CLOSE_OPERATION) {
		// This is a close request from NtClose when the last handle is closed. The caller will already dequeue the packet and free the IRP, and there's no user event for
		// this request. So basically, we only need to copy back the final IoStatus of the operation here
		*Irp->UserIosb = Irp->IoStatus;
		return;
	}

	if (Irp->Flags & IRP_UNLOCK_USER_BUFFER) {
		xk_panic("RIP %s: IRP_UNLOCK_USER_BUFFER not implemented", __func__);
	}
	// A scatter/gather IRP's segment pages need no unlocking (pages never
	// move here); their system mapping goes with the IRP (IoFreeIrp).

	if (Irp->Flags & IRP_DEFER_IO_COMPLETION && !Irp->PendingReturned) {
		return;
	}

	PETHREAD Thread = Irp->Tail.Overlay.Thread;
	PFILE_OBJECT FileObject = Irp->Tail.Overlay.OriginalFileObject;

	// Finally, inform the thread that originally requested this IO about its completion
	if (!Irp->Cancel) {
		KeInitializeApc(&Irp->Tail.Apc,
			Thread,
			(PVOID)IopCompleteRequest,
			nullptr,
			nullptr,
			KernelMode,
			nullptr);

		KeInsertQueueApc(&Irp->Tail.Apc,
			FileObject,
			nullptr,
			PriorityBoost);
	}
	else {
		KIRQL OldIrql = KeRaiseIrqlToDpcLevel();
		Thread = Irp->Tail.Overlay.Thread;

		if (Thread) {
			KeInitializeApc(&Irp->Tail.Apc,
				Thread,
				(PVOID)IopCompleteRequest,
				nullptr,
				nullptr,
				KernelMode,
				nullptr);

			KeInsertQueueApc(&Irp->Tail.Apc,
				FileObject,
				nullptr,
				PriorityBoost);

			KfLowerIrql(OldIrql);
		}
		else {
			// The original thread is gone already, so just destroy this IRP
			KfLowerIrql(OldIrql);
			IopDropIrp(Irp, FileObject);
		}
	}
}
XK_EXPORT(IofCompleteRequest);

NTSTATUS XBOXAPI IoParseDevice(PVOID ParseObject, POBJECT_TYPE ObjectType, ULONG Attributes, POBJECT_STRING Name, POBJECT_STRING RemainingName,
	PVOID Context, PVOID *Object)
{
	*Object = NULL_HANDLE;

	// This function is supposed to be called for create/open request from NtCreate/OpenFile, so the context is an OPEN_PACKET
	POPEN_PACKET OpenPacket = (POPEN_PACKET)Context;

	if ((OpenPacket == nullptr) && (RemainingName->Length == 0)) {
		ObfReferenceObject(ParseObject);
		*Object = ParseObject;
		return STATUS_SUCCESS;
	}

	// Sanity check: ensure that the request is really open/create
	// INFO: the case OpenPacket == nullptr is triggered by IoCreateSymbolicLink when the target object is a HDD path and it invokes the ParseProcedure with a nullptr ParseContext
	if ((OpenPacket == nullptr) || ((OpenPacket->Type != IO_TYPE_OPEN_PACKET) || (OpenPacket->Size != sizeof(OPEN_PACKET)))) {
		NTSTATUS Status = STATUS_OBJECT_TYPE_MISMATCH;
		if (OpenPacket) {
			OpenPacket->FinalStatus = Status;
		}
		return Status;
	}

	PDEVICE_OBJECT ParsedDeviceObject = (PDEVICE_OBJECT)ParseObject;

	if (OpenPacket->RelatedFileObject) {
		ParsedDeviceObject = OpenPacket->RelatedFileObject->DeviceObject;
	}

	KIRQL OldIrql = IoLock();
	if (ParsedDeviceObject->DeletePending || (ParsedDeviceObject->Flags & DO_DEVICE_INITIALIZING)) {
		// Device is going away or being initialized, fail the request
		IoUnlock(OldIrql);
		OpenPacket->FinalStatus = STATUS_NO_SUCH_DEVICE;
		return OpenPacket->FinalStatus;
	}
	else if ((ParsedDeviceObject->Flags & DO_EXCLUSIVE) && ParsedDeviceObject->ReferenceCount) {
		// Device has exclusive access and somebody else already opened it, fail the request
		IoUnlock(OldIrql);
		OpenPacket->FinalStatus = STATUS_ACCESS_DENIED;
		return OpenPacket->FinalStatus;
	}

	PDEVICE_OBJECT MountedDeviceObject = ParsedDeviceObject->MountedOrSelfDevice;
	while (MountedDeviceObject == nullptr) {
		IoUnlock(OldIrql);
		// Raw device access can only be supported if the access is not relative to another file/dir and there isn't more path to process
		if (NTSTATUS Status = IopMountDevice(ParsedDeviceObject, (RemainingName->Length == 0) && !OpenPacket->RelatedFileObject); !NT_SUCCESS(Status)) {
			OpenPacket->FinalStatus = Status;
			return Status;
		}
		OldIrql = IoLock();
		MountedDeviceObject = ParsedDeviceObject->MountedOrSelfDevice;
	}

	// Increase ReferenceCount for every file that's opened/created with this MountedDeviceObject
	++MountedDeviceObject->ReferenceCount;
	IoUnlock(OldIrql);

	RtlMapGenericMask(&OpenPacket->DesiredAccess, &IoFileMapping);

	// Create the IRP to submit the I/O request
	PIRP Irp = IoAllocateIrp(MountedDeviceObject->StackSize);
	if (Irp == nullptr) {
		IopDereferenceDeviceObject(MountedDeviceObject);
		return STATUS_INSUFFICIENT_RESOURCES;
	}

	IO_STATUS_BLOCK IoStatus;
	Irp->Tail.Overlay.Thread = (PETHREAD)KeGetCurrentThread();
	Irp->Flags = IRP_CREATE_OPERATION | IRP_SYNCHRONOUS_API | IRP_DEFER_IO_COMPLETION;
	Irp->Overlay.AllocationSize = OpenPacket->AllocationSize;
	Irp->UserIosb = &IoStatus;

	PIO_STACK_LOCATION IrpStackPointer = IoGetNextIrpStackLocation(Irp);
	IrpStackPointer->MajorFunction = IRP_MJ_CREATE;
	IrpStackPointer->Flags = (UCHAR)OpenPacket->Options;
	if ((Attributes & OBJ_CASE_INSENSITIVE) == 0) {
		IrpStackPointer->Flags |= SL_CASE_SENSITIVE;
	}

	IrpStackPointer->Parameters.Create.Options = (OpenPacket->Disposition << 24) | (OpenPacket->CreateOptions & 0x00ffffff);
	IrpStackPointer->Parameters.Create.FileAttributes = OpenPacket->FileAttributes;
	IrpStackPointer->Parameters.Create.ShareAccess = OpenPacket->ShareAccess;
	IrpStackPointer->Parameters.Create.DesiredAccess = OpenPacket->DesiredAccess;
	IrpStackPointer->Parameters.Create.RemainingName = RemainingName;

	BOOL FileObjectRequired = !(OpenPacket->QueryOnly || OpenPacket->DeleteOnly);
	PFILE_OBJECT FileObject;

	if (FileObjectRequired) {
		OBJECT_ATTRIBUTES objectAttributes;
		InitializeObjectAttributes(&objectAttributes, Name, Attributes, nullptr);

		if (NTSTATUS Status = ObCreateObject(&IoFileObjectType, &objectAttributes, sizeof(FILE_OBJECT), (PVOID *)&FileObject); !NT_SUCCESS(Status)) {
			IoFreeIrp(Irp);
			IopDereferenceDeviceObject(MountedDeviceObject);
			OpenPacket->FinalStatus = Status;
			return Status;
		}

		memset(FileObject, 0, sizeof(FILE_OBJECT));
		FileObject->Type = IO_TYPE_FILE;
		if (OpenPacket->CreateOptions & (FILE_SYNCHRONOUS_IO_ALERT | FILE_SYNCHRONOUS_IO_NONALERT)) {
			FileObject->Flags = FO_SYNCHRONOUS_IO;
			if (OpenPacket->CreateOptions & FILE_SYNCHRONOUS_IO_ALERT) {
				FileObject->Flags |= FO_ALERTABLE_IO;
			}
		}
		if (FileObject->Flags & FO_SYNCHRONOUS_IO) {
			FileObject->LockCount = -1;
			KeInitializeEvent(&FileObject->Lock, SynchronizationEvent, FALSE);
		}
		if ((OpenPacket->DesiredAccess & FILE_APPEND_DATA) && !(OpenPacket->DesiredAccess & FILE_WRITE_DATA)) {
			FileObject->Flags |= FO_APPEND_ONLY;
		}

		if (OpenPacket->CreateOptions & FILE_NO_INTERMEDIATE_BUFFERING) {
			FileObject->Flags |= FO_NO_INTERMEDIATE_BUFFERING;
		}

		if (OpenPacket->CreateOptions & FILE_SEQUENTIAL_ONLY) {
			FileObject->Flags |= FO_SEQUENTIAL_ONLY;
		}
	}
	else {
		xk_panic("RIP %s: QueryOnly and DeleteOnly flags in OpenPacket are not implemented", __func__);
	}

	FileObject->Type = IO_TYPE_FILE;
	FileObject->RelatedFileObject = OpenPacket->RelatedFileObject;
	FileObject->DeviceObject = MountedDeviceObject;

	Irp->Tail.Overlay.DriverContext[0] = OpenPacket->ObjectAttributes;
	Irp->Tail.Overlay.OriginalFileObject = FileObject;
	IrpStackPointer->FileObject = FileObject;

	KeInitializeEvent(&FileObject->Event, NotificationEvent, FALSE);
	OpenPacket->FileObject = FileObject;

	IopQueueThreadIrp(Irp);

	// Current irp setup:
	// stack location 1 -> fs/raw driver (fatx/xdvdfs/udf or raw disk)
	// stack location 0 -> device driver (hdd/mu/...)
	NTSTATUS Status = IofCallDriver(MountedDeviceObject, Irp);

	if (Status == STATUS_PENDING) {
		KeWaitForSingleObject(&FileObject->Event, Executive, KernelMode, FALSE, nullptr);
		Status = IoStatus.Status;
	}
	else {
		KIRQL OldIrql2 = KfRaiseIrql(APC_LEVEL);

		IoStatus = Irp->IoStatus;
		Status = IoStatus.Status;
		FileObject->Event.Header.SignalState = 1;
		IopDequeueThreadIrp(Irp);
		IoFreeIrp(Irp);

		KfLowerIrql(OldIrql2);
	}

	OpenPacket->Information = IoStatus.Information;

	if (!NT_SUCCESS(Status)) {
		FileObject->DeviceObject = nullptr;
		if (FileObjectRequired) {
			ObfDereferenceObject(FileObject);
		}
		OpenPacket->FileObject = nullptr;
		IopDereferenceDeviceObject(MountedDeviceObject);

		// The volume left the device while the request ran (the disc in the
		// drive changed): open again on what is mounted now.
		if ((Status == STATUS_VOLUME_DISMOUNTED) && !OpenPacket->RelatedFileObject &&
			(ParsedDeviceObject->MountedOrSelfDevice != MountedDeviceObject)) {
			return IoParseDevice(ParseObject, ObjectType, Attributes, Name, RemainingName, Context, Object);
		}
		return OpenPacket->FinalStatus = Status;
	}

	if (FileObjectRequired) {
		*Object = FileObject;
		OpenPacket->ParseCheck = OPEN_PACKET_PATTERN;
		ObfReferenceObject(FileObject);

		return OpenPacket->FinalStatus = IoStatus.Status;
	}
	else {
		xk_panic("RIP %s: QueryOnly and DeleteOnly flags in OpenPacket are not implemented", __func__);
	}
}

PIRP IoAllocateIrpNoFail(CCHAR StackSize)
{
	while (true) {
		PIRP Irp = IoAllocateIrp(StackSize);
		if (Irp) {
			return Irp;
		}

		LARGE_INTEGER Timeout{ .QuadPart = -50 * 10000 };
		KeDelayExecutionThread(KernelMode, FALSE, &Timeout);
	}
}

// IoDismountVolumeByName and IoMarkIrpMustComplete: from nboxkrnl (PatrickvL
// fork, branch xermu @ 34e7e7b) src/io/io.cpp.
extern "C" {

// The file system's dismount routine for its volume device; FATX volumes
// leave their partition, so the next open mounts it again.
NTSTATUS XBOXAPI IoDismountVolume
(
	PDEVICE_OBJECT DeviceObject
)
{
	PDRIVER_DISMOUNTVOLUME Dismount = DeviceObject->DriverObject->DriverDismountVolume;
	return Dismount ? Dismount(DeviceObject) : STATUS_SUCCESS;
}
XK_EXPORT(IoDismountVolume);

// The volume mounted on the named device (e.g. \Device\Harddisk0\Partition1),
// if any, is dismounted; a device with none mounted succeeds.
NTSTATUS XBOXAPI IoDismountVolumeByName
(
	PSTRING VolumeName
)
{
	PDEVICE_OBJECT Device;
	NTSTATUS Status = ObReferenceObjectByName(VolumeName, OBJ_CASE_INSENSITIVE, &IoDeviceObjectType, nullptr, (PVOID *)&Device);
	if (!NT_SUCCESS(Status)) {
		return Status;
	}
	KIRQL OldIrql = KeRaiseIrqlToDpcLevel();
	PDEVICE_OBJECT Mounted = Device->MountedOrSelfDevice;
	KfLowerIrql(OldIrql);
	if (Mounted && Mounted != Device) {
		Status = IoDismountVolume(Mounted);
	}
	ObfDereferenceObject(Device);
	return Status;
}
XK_EXPORT(IoDismountVolumeByName);

// The request has to complete before a shutdown or quick reboot goes ahead:
// its stack location is marked and counted until IofCompleteRequest passes
// it (xk_wait_must_complete_irps).  FALSE once a shutdown has begun.
BOOLEAN XBOXAPI IoMarkIrpMustComplete
(
	PIRP Irp
)
{
	if (HalIsResetOrShutdownPending()) {
		return FALSE;
	}
	IoGetCurrentIrpStackLocation(Irp)->Control |= SL_MUST_COMPLETE;
	__atomic_fetch_add(&g_must_complete_pending, 1, __ATOMIC_SEQ_CST);
	return TRUE;
}
XK_EXPORT(IoMarkIrpMustComplete);

}  // extern "C"

// Self-test (selftest.cpp): a request a driver holds is marked, counted, and
// uncounted when it completes.
bool xk_selftest_must_complete()
{
	PIRP Irp = IoAllocateIrp(1);
	if (!Irp) {
		return false;
	}
	--Irp->CurrentLocation;   // as IoCallDriver hands it to the driver
	--Irp->Tail.Overlay.CurrentStackLocation;
	const LONG before = g_must_complete_pending;
	bool ok = IoMarkIrpMustComplete(Irp) && g_must_complete_pending == before + 1 &&
		(IoGetCurrentIrpStackLocation(Irp)->Control & SL_MUST_COMPLETE);
	IO_STATUS_BLOCK Iosb = {};
	Irp->UserIosb = &Iosb;
	Irp->Flags |= IRP_CLOSE_OPERATION;   // completion stops after the status (no thread or file)
	Irp->IoStatus.Status = STATUS_SUCCESS;
	IofCompleteRequest(Irp, 0);
	ok = ok && g_must_complete_pending == before && xk_wait_must_complete_irps(10) == before;
	IoFreeIrp(Irp);
	return ok;
}
