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

// Ported from nboxkrnl src/nt/file.cpp @ 9c81dbfa358db6872d26652d9c6dc5988de87f58; see oxkrnl/NOTICE.
// Adapted: nboxkrnl's nt.hpp/ex.hpp/rtl.hpp includes fold into the I/O headers.

#include "io.hpp"
#include "iop.hpp"

// The Nt file exports use the C calling convention (stdcall, undecorated export
// names), like the rest of xboxkrnl.exe.
extern "C" {

NTSTATUS XBOXAPI NtCreateFile
(
	PHANDLE FileHandle,
	ACCESS_MASK DesiredAccess,
	POBJECT_ATTRIBUTES ObjectAttributes,
	PIO_STATUS_BLOCK IoStatusBlock,
	PLARGE_INTEGER AllocationSize,
	ULONG FileAttributes,
	ULONG ShareAccess,
	ULONG CreateDisposition,
	ULONG CreateOptions
)
{
	return IoCreateFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock, AllocationSize, FileAttributes, ShareAccess, CreateDisposition, CreateOptions, 0);
}
XK_EXPORT(NtCreateFile);

NTSTATUS XBOXAPI NtOpenFile
(
	PHANDLE FileHandle,
	ACCESS_MASK DesiredAccess,
	POBJECT_ATTRIBUTES ObjectAttributes,
	PIO_STATUS_BLOCK IoStatusBlock,
	ULONG ShareAccess,
	ULONG OpenOptions
)
{
	return IoCreateFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock, nullptr, 0, ShareAccess, FILE_OPEN, OpenOptions, 0);
}
XK_EXPORT(NtOpenFile);

NTSTATUS XBOXAPI NtQueryInformationFile
(
	HANDLE FileHandle,
	PIO_STATUS_BLOCK IoStatusBlock,
	PVOID FileInformation,
	ULONG Length,
	FILE_INFORMATION_CLASS FileInformationClass
)
{
	if (((ULONG)FileInformationClass >= FileMaximumInformation) || (IopQueryOperationLength[FileInformationClass] == 0)) {
		return STATUS_INVALID_INFO_CLASS;
	}

	if (Length < (ULONG)IopQueryOperationLength[FileInformationClass]) {
		return STATUS_INFO_LENGTH_MISMATCH;
	}

	PFILE_OBJECT FileObject;
	NTSTATUS Status = ObReferenceObjectByHandle(FileHandle, &IoFileObjectType, (PVOID *)&FileObject);
	if (!NT_SUCCESS(Status)) {
		return Status;
	}

	if ((IopQueryOperationAccess[FileInformationClass] & FILE_READ_DATA) && !FileObject->ReadAccess) {
		ObfDereferenceObject(FileObject);
		return STATUS_ACCESS_DENIED;
	}

	// The open mode is the I/O manager's to report (NT does the same): the
	// FILE_* create options the file object keeps as flags.
	if (FileInformationClass == FileModeInformation) {
		ULONG Mode = 0;
		if (FileObject->Flags & FO_SYNCHRONOUS_IO) {
			Mode |= (FileObject->Flags & FO_ALERTABLE_IO) ? FILE_SYNCHRONOUS_IO_ALERT : FILE_SYNCHRONOUS_IO_NONALERT;
		}
		if (FileObject->Flags & FO_SEQUENTIAL_ONLY) Mode |= FILE_SEQUENTIAL_ONLY;
		if (FileObject->Flags & FO_NO_INTERMEDIATE_BUFFERING) Mode |= FILE_NO_INTERMEDIATE_BUFFERING;
		PFILE_MODE_INFORMATION(FileInformation)->Mode = Mode;
		IoStatusBlock->Information = sizeof(FILE_MODE_INFORMATION);
		IoStatusBlock->Status = STATUS_SUCCESS;
		ObfDereferenceObject(FileObject);
		return STATUS_SUCCESS;
	}

	BOOLEAN IsSynchronousIo;
	if (FileObject->Flags & FO_SYNCHRONOUS_IO) {
		IopAcquireSynchronousFileLock(FileObject);

		if (FileInformationClass == FilePositionInformation) {
			PFILE_POSITION_INFORMATION(FileInformation)->CurrentByteOffset = FileObject->CurrentByteOffset;
			IoStatusBlock->Information = sizeof(FILE_POSITION_INFORMATION);
			IoStatusBlock->Status = STATUS_SUCCESS;
			IopReleaseSynchronousFileLock(FileObject);
			ObfDereferenceObject(FileObject);
			return STATUS_SUCCESS;
		}
		IsSynchronousIo = TRUE;
	}
	else {
		IsSynchronousIo = FALSE;   // asynchronous: completion through the event, the file object or an APC
	}

	PDEVICE_OBJECT DeviceObject = FileObject->DeviceObject;
	PIRP Irp = IoAllocateIrp(DeviceObject->StackSize);
	if (!Irp) {
		return IopCleanupFailedIrpAllocation(FileObject, nullptr);
	}
	Irp->Tail.Overlay.OriginalFileObject = FileObject;
	Irp->Tail.Overlay.Thread = (PETHREAD)KeGetCurrentThread();
	Irp->UserBuffer = FileInformation;
	Irp->Flags = IRP_DEFER_IO_COMPLETION;
	Irp->UserIosb = IoStatusBlock;
	if (!IsSynchronousIo) {
		Irp->Flags |= IRP_SYNCHRONOUS_API;
	}

	PIO_STACK_LOCATION IrpStackPointer = IoGetNextIrpStackLocation(Irp);
	IrpStackPointer->MajorFunction = IRP_MJ_QUERY_INFORMATION;
	IrpStackPointer->FileObject = FileObject;
	IrpStackPointer->Parameters.QueryFile.Length = Length;
	IrpStackPointer->Parameters.QueryFile.FileInformationClass = FileInformationClass;

	FileObject->Event.Header.SignalState = 0;

	IopQueueThreadIrp(Irp);
	Status = IofCallDriver(DeviceObject, Irp);

	if (!NT_ERROR(Status)) {
		IoStatusBlock->Information = Irp->IoStatus.Information;
		IoStatusBlock->Status = Irp->IoStatus.Status;

		if (FileObject->Synchronize && ((FileObject->Flags & FO_SYNCHRONOUS_IO) || (Irp->Flags & IRP_SYNCHRONOUS_API))) {
			KeSetEvent(&FileObject->Event, 0, FALSE);
		}
	}

	KIRQL OldIrql = KfRaiseIrql(APC_LEVEL);
	IopDequeueThreadIrp(Irp);
	IoFreeIrp(Irp);
	KfLowerIrql(OldIrql);
	if (IsSynchronousIo) {
		IopReleaseSynchronousFileLock(FileObject);
	}
	ObfDereferenceObject(FileObject);

	return Status;
}
XK_EXPORT(NtQueryInformationFile);

NTSTATUS XBOXAPI NtQueryVolumeInformationFile
(
	HANDLE FileHandle,
	PIO_STATUS_BLOCK IoStatusBlock,
	PFILE_FS_SIZE_INFORMATION FileInformation,
	ULONG Length,
	FS_INFORMATION_CLASS FileInformationClass
)
{
	if (((ULONG)FileInformationClass >= FileFsMaximumInformation) || (IopValidFsInformationQueries[FileInformationClass] == 0)) {
		return STATUS_INVALID_INFO_CLASS;
	}

	if (Length < (ULONG)IopValidFsInformationQueries[FileInformationClass]) {
		return STATUS_INFO_LENGTH_MISMATCH;
	}

	PFILE_OBJECT FileObject;
	NTSTATUS Status = ObReferenceObjectByHandle(FileHandle, &IoFileObjectType, (PVOID *)&FileObject);
	if (!NT_SUCCESS(Status)) {
		return Status;
	}

	if ((IopQueryFsOperationAccess[FileInformationClass] & FILE_READ_DATA) && !FileObject->ReadAccess) {
		ObfDereferenceObject(FileObject);
		return STATUS_ACCESS_DENIED;
	}

	BOOLEAN IsSynchronousIo;
	if (FileObject->Flags & FO_SYNCHRONOUS_IO) {
		IopAcquireSynchronousFileLock(FileObject);
		IsSynchronousIo = TRUE;
	}
	else {
		IsSynchronousIo = FALSE;   // asynchronous: completion through the event, the file object or an APC
	}

	PDEVICE_OBJECT DeviceObject = FileObject->DeviceObject;

	PIRP Irp = IoAllocateIrp(DeviceObject->StackSize);
	if (!Irp) {
		return IopCleanupFailedIrpAllocation(FileObject, nullptr);
	}
	Irp->Tail.Overlay.OriginalFileObject = FileObject;
	Irp->Tail.Overlay.Thread = (PETHREAD)KeGetCurrentThread();
	Irp->UserBuffer = FileInformation;
	Irp->UserIosb = IoStatusBlock;
	Irp->Flags |= (IRP_SYNCHRONOUS_API | IRP_DEFER_IO_COMPLETION);

	PIO_STACK_LOCATION IrpStackPointer = IoGetNextIrpStackLocation(Irp);
	IrpStackPointer->MajorFunction = IRP_MJ_QUERY_VOLUME_INFORMATION;
	IrpStackPointer->FileObject = FileObject;
	IrpStackPointer->Parameters.QueryVolume.Length = Length;
	IrpStackPointer->Parameters.QueryVolume.FsInformationClass = FileInformationClass;

	FileObject->Event.Header.SignalState = 0;

	return IopSynchronousService(DeviceObject, Irp, FileObject, TRUE, IsSynchronousIo);
}
XK_EXPORT(NtQueryVolumeInformationFile);

// NtReadFile and, with SegmentArray, NtReadFileScatter.
static NTSTATUS IopReadFile
(
	HANDLE FileHandle,
	HANDLE Event,
	PIO_APC_ROUTINE ApcRoutine,
	PVOID ApcContext,
	PIO_STATUS_BLOCK IoStatusBlock,
	PVOID Buffer,
	PFILE_SEGMENT_ELEMENT SegmentArray,
	ULONG Length,
	PLARGE_INTEGER ByteOffset
)
{
	PFILE_OBJECT FileObject;
	NTSTATUS Status = ObReferenceObjectByHandle(FileHandle, &IoFileObjectType, (PVOID *)&FileObject);
	if (!NT_SUCCESS(Status)) {
		return Status;
	}

	if (!FileObject->ReadAccess) {
		ObfDereferenceObject(FileObject);
		return STATUS_ACCESS_DENIED;
	}

	// Scatter/gather I/O takes a file opened without intermediate buffering.
	if (SegmentArray && !(FileObject->Flags & FO_NO_INTERMEDIATE_BUFFERING)) {
		ObfDereferenceObject(FileObject);
		return STATUS_INVALID_PARAMETER;
	}

	PKEVENT UserEvent = nullptr;
	if (Event) {
		NTSTATUS Status2 = ObReferenceObjectByHandle(Event, &ExEventObjectType, (PVOID *)&UserEvent);
		if (!NT_SUCCESS(Status2)) {
			ObfDereferenceObject(FileObject);
			return Status2;
		}
		UserEvent->Header.SignalState = 0;
	}

	LARGE_INTEGER FileOffset;
	if ((FileObject->Flags & FO_SYNCHRONOUS_IO) && (!ByteOffset || ((ByteOffset->u.HighPart == -1) && (ByteOffset->u.LowPart == FILE_USE_FILE_POINTER_POSITION)))) {
		FileOffset.QuadPart = FileObject->CurrentByteOffset.QuadPart;
	}
	else {
		if (!ByteOffset || (ByteOffset->QuadPart < 0)) {
			ObfDereferenceObject(FileObject);
			if (Event) {
				ObfDereferenceObject(UserEvent);
			}
			return STATUS_INVALID_PARAMETER;
		}
		FileOffset.QuadPart = ByteOffset->QuadPart;
	}

	BOOLEAN IsSynchronousIo;
	if (FileObject->Flags & FO_SYNCHRONOUS_IO) {
		IopAcquireSynchronousFileLock(FileObject);
		IsSynchronousIo = TRUE;
	}
	else {
		IsSynchronousIo = FALSE;   // asynchronous: completion through the event, the file object or an APC
	}

	// The segments (one page each) are mapped at consecutive system
	// addresses for the drivers, which work on one buffer; IoFreeIrp
	// removes the mapping.
	if (SegmentArray) {
		Buffer = Length ? (PVOID)xk_map_system_page_list((const PVOID *)SegmentArray, (Length + XK_PAGE_SIZE - 1) / XK_PAGE_SIZE) : nullptr;
		if (Length && !Buffer) {
			return IopCleanupFailedIrpAllocation(FileObject, UserEvent);
		}
	}

	PDEVICE_OBJECT DeviceObject = FileObject->DeviceObject;
	PIRP Irp = IoAllocateIrp(DeviceObject->StackSize);
	if (!Irp) {
		if (SegmentArray && Buffer) {
			xk_free_system_pages((ULONG)Buffer);
		}
		return IopCleanupFailedIrpAllocation(FileObject, UserEvent);
	}
	Irp->Tail.Overlay.OriginalFileObject = FileObject;
	Irp->Tail.Overlay.Thread = (PETHREAD)KeGetCurrentThread();
	Irp->Overlay.AsynchronousParameters.UserApcRoutine = ApcRoutine;
	Irp->Overlay.AsynchronousParameters.UserApcContext = ApcContext;
	Irp->UserBuffer = Buffer;
	Irp->UserEvent = UserEvent;
	Irp->UserIosb = IoStatusBlock;
	Irp->Flags |= (IRP_READ_OPERATION | IRP_DEFER_IO_COMPLETION);
	if (SegmentArray) {
		Irp->SegmentArray = SegmentArray;
		Irp->Flags |= IRP_SCATTER_GATHER_OPERATION;
	}

	PIO_STACK_LOCATION IrpStackPointer = IoGetNextIrpStackLocation(Irp);
	IrpStackPointer->MajorFunction = IRP_MJ_READ;
	IrpStackPointer->FileObject = FileObject;
	IrpStackPointer->Parameters.Read.Length = Length;
	IrpStackPointer->Parameters.Read.ByteOffset = FileOffset;

	FileObject->Event.Header.SignalState = 0;

	return IopSynchronousService(DeviceObject, Irp, FileObject, TRUE, IsSynchronousIo);
}

NTSTATUS XBOXAPI NtReadFile
(
	HANDLE FileHandle,
	HANDLE Event,
	PIO_APC_ROUTINE ApcRoutine,
	PVOID ApcContext,
	PIO_STATUS_BLOCK IoStatusBlock,
	PVOID Buffer,
	ULONG Length,
	PLARGE_INTEGER ByteOffset
)
{
	return IopReadFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, Buffer, nullptr, Length, ByteOffset);
}
XK_EXPORT(NtReadFile);

NTSTATUS XBOXAPI NtReadFileScatter
(
	HANDLE FileHandle,
	HANDLE Event,
	PIO_APC_ROUTINE ApcRoutine,
	PVOID ApcContext,
	PIO_STATUS_BLOCK IoStatusBlock,
	PFILE_SEGMENT_ELEMENT SegmentArray,
	ULONG Length,
	PLARGE_INTEGER ByteOffset
)
{
	if (!SegmentArray) {
		return STATUS_INVALID_PARAMETER;
	}
	return IopReadFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, nullptr, SegmentArray, Length, ByteOffset);
}
XK_EXPORT(NtReadFileScatter);

VOID XBOXAPI NtUserIoApcDispatcher
(
	PVOID ApcContext,
	PIO_STATUS_BLOCK IoStatusBlock,
	ULONG Reserved
)
{
	// The user APC of ReadFileEx/WriteFileEx: ApcContext is the title's
	// completion routine, the I/O status block the start of its OVERLAPPED
	// (as Cxbx-Reloaded's NtUserIoApcDispatcher).
	ULONG ErrorCode = 0, Transferred = 0;
	if (NT_SUCCESS(IoStatusBlock->Status)) {
		Transferred = (ULONG)IoStatusBlock->Information;
	}
	else {
		ErrorCode = RtlNtStatusToDosError(IoStatusBlock->Status);
	}
	using CompletionRoutine = VOID(XBOXAPI *)(ULONG, ULONG, PVOID);
	reinterpret_cast<CompletionRoutine>(ApcContext)(ErrorCode, Transferred, IoStatusBlock);
}
XK_EXPORT(NtUserIoApcDispatcher);

// NtWriteFile and, with SegmentArray, NtWriteFileGather.
static NTSTATUS IopWriteFile
(
	HANDLE FileHandle,
	HANDLE Event,
	PIO_APC_ROUTINE ApcRoutine,
	PVOID ApcContext,
	PIO_STATUS_BLOCK IoStatusBlock,
	PVOID Buffer,
	PFILE_SEGMENT_ELEMENT SegmentArray,
	ULONG Length,
	PLARGE_INTEGER ByteOffset
)
{
	PFILE_OBJECT FileObject;
	NTSTATUS Status = ObReferenceObjectByHandle(FileHandle, &IoFileObjectType, (PVOID *)&FileObject);
	if (!NT_SUCCESS(Status)) {
		return Status;
	}

	if (!FileObject->WriteAccess) {
		ObfDereferenceObject(FileObject);
		return STATUS_ACCESS_DENIED;
	}

	// Scatter/gather I/O takes a file opened without intermediate buffering.
	if (SegmentArray && !(FileObject->Flags & FO_NO_INTERMEDIATE_BUFFERING)) {
		ObfDereferenceObject(FileObject);
		return STATUS_INVALID_PARAMETER;
	}

	PKEVENT UserEvent = nullptr;
	if (Event) {
		NTSTATUS Status2 = ObReferenceObjectByHandle(Event, &ExEventObjectType, (PVOID *)&UserEvent);
		if (!NT_SUCCESS(Status2)) {
			ObfDereferenceObject(FileObject);
			return Status2;
		}
		UserEvent->Header.SignalState = 0;
	}

	LARGE_INTEGER FileOffset;
	if ((FileObject->Flags & FO_APPEND_ONLY) || (ByteOffset && (ByteOffset->u.HighPart == -1) && (ByteOffset->u.LowPart == FILE_WRITE_TO_END_OF_FILE))) {
		FileOffset.QuadPart = -1;
	}
	else if ((FileObject->Flags & FO_SYNCHRONOUS_IO) && (!ByteOffset || ((ByteOffset->u.HighPart == -1) && (ByteOffset->u.LowPart == FILE_USE_FILE_POINTER_POSITION)))) {
		FileOffset.QuadPart = FileObject->CurrentByteOffset.QuadPart;
	}
	else {
		if (!ByteOffset || (ByteOffset->QuadPart < 0)) {
			ObfDereferenceObject(FileObject);
			if (Event) {
				ObfDereferenceObject(UserEvent);
			}
			return STATUS_INVALID_PARAMETER;
		}
		FileOffset.QuadPart = ByteOffset->QuadPart;
	}

	BOOLEAN IsSynchronousIo;
	if (FileObject->Flags & FO_SYNCHRONOUS_IO) {
		IopAcquireSynchronousFileLock(FileObject);
		IsSynchronousIo = TRUE;
	}
	else {
		IsSynchronousIo = FALSE;   // asynchronous: completion through the event, the file object or an APC
	}

	// The segments (one page each) are mapped at consecutive system
	// addresses for the drivers, which work on one buffer; IoFreeIrp
	// removes the mapping.
	if (SegmentArray) {
		Buffer = Length ? (PVOID)xk_map_system_page_list((const PVOID *)SegmentArray, (Length + XK_PAGE_SIZE - 1) / XK_PAGE_SIZE) : nullptr;
		if (Length && !Buffer) {
			return IopCleanupFailedIrpAllocation(FileObject, UserEvent);
		}
	}

	PDEVICE_OBJECT DeviceObject = FileObject->DeviceObject;
	PIRP Irp = IoAllocateIrp(DeviceObject->StackSize);
	if (!Irp) {
		if (SegmentArray && Buffer) {
			xk_free_system_pages((ULONG)Buffer);
		}
		return IopCleanupFailedIrpAllocation(FileObject, UserEvent);
	}
	Irp->Tail.Overlay.OriginalFileObject = FileObject;
	Irp->Tail.Overlay.Thread = (PETHREAD)KeGetCurrentThread();
	Irp->Overlay.AsynchronousParameters.UserApcRoutine = ApcRoutine;
	Irp->Overlay.AsynchronousParameters.UserApcContext = ApcContext;
	Irp->UserBuffer = Buffer;
	Irp->UserEvent = UserEvent;
	Irp->UserIosb = IoStatusBlock;
	Irp->Flags |= (IRP_WRITE_OPERATION | IRP_DEFER_IO_COMPLETION);
	if (SegmentArray) {
		Irp->SegmentArray = SegmentArray;
		Irp->Flags |= IRP_SCATTER_GATHER_OPERATION;
	}

	PIO_STACK_LOCATION IrpStackPointer = IoGetNextIrpStackLocation(Irp);
	IrpStackPointer->MajorFunction = IRP_MJ_WRITE;
	IrpStackPointer->FileObject = FileObject;
	IrpStackPointer->Parameters.Write.Length = Length;
	IrpStackPointer->Parameters.Write.ByteOffset = FileOffset;

	FileObject->Event.Header.SignalState = 0;

	return IopSynchronousService(DeviceObject, Irp, FileObject, TRUE, IsSynchronousIo);
}

NTSTATUS XBOXAPI NtWriteFile
(
	HANDLE FileHandle,
	HANDLE Event,
	PIO_APC_ROUTINE ApcRoutine,
	PVOID ApcContext,
	PIO_STATUS_BLOCK IoStatusBlock,
	PVOID Buffer,
	ULONG Length,
	PLARGE_INTEGER ByteOffset
)
{
	return IopWriteFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, Buffer, nullptr, Length, ByteOffset);
}
XK_EXPORT(NtWriteFile);

NTSTATUS XBOXAPI NtWriteFileGather
(
	HANDLE FileHandle,
	HANDLE Event,
	PIO_APC_ROUTINE ApcRoutine,
	PVOID ApcContext,
	PIO_STATUS_BLOCK IoStatusBlock,
	PFILE_SEGMENT_ELEMENT SegmentArray,
	ULONG Length,
	PLARGE_INTEGER ByteOffset
)
{
	if (!SegmentArray) {
		return STATUS_INVALID_PARAMETER;
	}
	return IopWriteFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, nullptr, SegmentArray, Length, ByteOffset);
}
XK_EXPORT(NtWriteFileGather);


// NtFlushBuffersFile and NtQueryFullAttributesFile: from nboxkrnl (PatrickvL
// fork, branch xermu @ 34e7e7b) src/nt/file.cpp.

NTSTATUS XBOXAPI NtFlushBuffersFile
(
	HANDLE FileHandle,
	PIO_STATUS_BLOCK IoStatusBlock
)
{
	PFILE_OBJECT FileObject;
	NTSTATUS Status = ObReferenceObjectByHandle(FileHandle, &IoFileObjectType, (PVOID *)&FileObject);
	if (!NT_SUCCESS(Status)) {
		return Status;
	}

	BOOLEAN IsSynchronousIo;
	if (FileObject->Flags & FO_SYNCHRONOUS_IO) {
		IopAcquireSynchronousFileLock(FileObject);
		IsSynchronousIo = TRUE;
	}
	else {
		IsSynchronousIo = FALSE;   // asynchronous: completion through the event, the file object or an APC
	}

	PDEVICE_OBJECT DeviceObject = FileObject->DeviceObject;
	PIRP Irp = IoAllocateIrp(DeviceObject->StackSize);
	if (!Irp) {
		return IopCleanupFailedIrpAllocation(FileObject, nullptr);
	}

	Irp->Tail.Overlay.OriginalFileObject = FileObject;
	Irp->Tail.Overlay.Thread = (PETHREAD)KeGetCurrentThread();
	Irp->Flags = IRP_SYNCHRONOUS_API | IRP_DEFER_IO_COMPLETION;
	Irp->UserIosb = IoStatusBlock;

	PIO_STACK_LOCATION IrpStackPointer = IoGetNextIrpStackLocation(Irp);
	IrpStackPointer->MajorFunction = IRP_MJ_FLUSH_BUFFERS;
	IrpStackPointer->FileObject = FileObject;

	FileObject->Event.Header.SignalState = 0;

	return IopSynchronousService(DeviceObject, Irp, FileObject, TRUE, IsSynchronousIo);
}
XK_EXPORT(NtFlushBuffersFile);

NTSTATUS XBOXAPI NtQueryFullAttributesFile
(
	POBJECT_ATTRIBUTES ObjectAttributes,
	PFILE_NETWORK_OPEN_INFORMATION FileInformation
)
{
	HANDLE FileHandle;
	IO_STATUS_BLOCK IoStatusBlock;
	NTSTATUS Status = NtOpenFile(
		&FileHandle,
		FILE_READ_ATTRIBUTES | SYNCHRONIZE,
		ObjectAttributes,
		&IoStatusBlock,
		FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		FILE_SYNCHRONOUS_IO_NONALERT   // oxkrnl: the query below needs a synchronous handle
	);

	if (NT_SUCCESS(Status)) {
		Status = NtQueryInformationFile(
			FileHandle,
			&IoStatusBlock,
			FileInformation,
			sizeof(FILE_NETWORK_OPEN_INFORMATION),
			FileNetworkOpenInformation
		);
		NtClose(FileHandle);
	}

	return Status;
}
XK_EXPORT(NtQueryFullAttributesFile);

}  // extern "C"
