// SPDX-License-Identifier: GPL-2.0-or-later
//
// oxkrnl - the open Xbox kernel.
//
// The Nt file services nboxkrnl does not have: NtDeleteFile,
// NtQueryDirectoryFile, NtSetInformationFile and NtFsControlFile (with
// NtDeviceIoControlFile, the same wrapper nboxkrnl has).  They
// follow NT semantics (Cxbx-Reloaded's EmuKrnlNt.cpp and ReactOS as
// references) and build their IRPs the way the ported file.cpp does
// (NtReadFile/NtQueryInformationFile), the I/O status block written through
// deferred completion.  Also IoQueryFileInformation and
// IoQueryVolumeInformation, the same queries on a file object.
#include "io.hpp"
#include "iop.hpp"

namespace {

// Smallest buffer for one record of a directory information class (its fixed
// part), 0 if the class is not a directory class.
ULONG NtpDirectoryRecordSize(FILE_INFORMATION_CLASS FileInformationClass)
{
	switch (FileInformationClass) {
	case FileDirectoryInformation:     return offsetof(FILE_DIRECTORY_INFORMATION, FileName);
	case FileFullDirectoryInformation: return offsetof(FILE_FULL_DIR_INFORMATION, FileName);
	case FileBothDirectoryInformation: return offsetof(FILE_BOTH_DIR_INFORMATION, FileName);
	case FileNamesInformation:         return offsetof(FILE_NAMES_INFORMATION, FileName);
	default:                           return 0;
	}
}

struct FILE_COMPLETION_INFORMATION {
	HANDLE Port;   // an I/O completion object
	PVOID Key;
};

// FileCompletionInformation: completions of the file's asynchronous requests
// that carry an APC context go to the I/O completion object as packets with
// the key.  Once per file, and not for a synchronous one (NT's rules).
NTSTATUS NtpSetCompletionPort(PFILE_OBJECT FileObject, const FILE_COMPLETION_INFORMATION *Info)
{
	PVOID Port;
	NTSTATUS Status = ObReferenceObjectByHandle(Info->Port, &IoCompletionObjectType, &Port);
	if (!NT_SUCCESS(Status)) {
		return Status;
	}
	if (FileObject->CompletionContext || (FileObject->Flags & FO_SYNCHRONOUS_IO)) {
		ObfDereferenceObject(Port);
		return STATUS_INVALID_PARAMETER;
	}
	auto Context = (PIO_COMPLETION_CONTEXT)ExAllocatePoolWithTag(sizeof(IO_COMPLETION_CONTEXT), 'cCoI');
	if (!Context) {
		ObfDereferenceObject(Port);
		return STATUS_INSUFFICIENT_RESOURCES;
	}
	Context->Port = Port;   // the reference is dropped when the file object is
	Context->Key = Info->Key;
	FileObject->CompletionContext = Context;
	return STATUS_SUCCESS;
}

// NtSetInformationFile: the record size and the access each class needs, 0 for
// classes the Xbox does not set.
struct NtpSetClass { ULONG Length; ULONG Access; };
NtpSetClass NtpSetInformationClass(FILE_INFORMATION_CLASS FileInformationClass)
{
	switch (FileInformationClass) {
	case FileBasicInformation:       return { sizeof(FILE_BASIC_INFORMATION), 0 };   // FILE_WRITE_ATTRIBUTES (not tracked)
	case FileRenameInformation:      return { sizeof(FILE_RENAME_INFORMATION), DELETE };
	case FileDispositionInformation: return { sizeof(FILE_DISPOSITION_INFORMATION), DELETE };
	case FilePositionInformation:    return { sizeof(FILE_POSITION_INFORMATION), 0 };
	case FileAllocationInformation:  return { sizeof(FILE_ALLOCATION_INFORMATION), FILE_WRITE_DATA };
	case FileEndOfFileInformation:   return { sizeof(FILE_END_OF_FILE_INFORMATION), FILE_WRITE_DATA };
	case FileCompletionInformation:  return { sizeof(FILE_COMPLETION_INFORMATION), 0 };
	default:                         return { 0, 0 };
	}
}

}  // namespace

extern "C" {

// Open with DELETE and FILE_DELETE_ON_CLOSE, then close: the file system
// deletes the file with its last handle (DeleteFile, RemoveDirectory).
NTSTATUS XBOXAPI NtDeleteFile
(
	POBJECT_ATTRIBUTES ObjectAttributes
)
{
	HANDLE Handle;
	IO_STATUS_BLOCK IoStatusBlock;
	NTSTATUS Status = IoCreateFile(&Handle, DELETE, ObjectAttributes, &IoStatusBlock, nullptr, 0,
		FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN, FILE_DELETE_ON_CLOSE, 0);
	if (NT_SUCCESS(Status)) {
		NtClose(Handle);
	}
	return Status;
}
XK_EXPORT(NtDeleteFile);

// One entry per call, as the Xbox's file systems return them.  FileMask (an
// ANSI wildcard pattern, * and ?) is taken on the first call on a handle, or
// with RestartScan; the file system keeps the scan position per open.
NTSTATUS XBOXAPI NtQueryDirectoryFile
(
	HANDLE FileHandle,
	HANDLE Event,
	PIO_APC_ROUTINE ApcRoutine,
	PVOID ApcContext,
	PIO_STATUS_BLOCK IoStatusBlock,
	PVOID FileInformation,
	ULONG Length,
	FILE_INFORMATION_CLASS FileInformationClass,
	POBJECT_STRING FileMask,
	BOOLEAN RestartScan
)
{
	ULONG RecordSize = NtpDirectoryRecordSize(FileInformationClass);
	if (RecordSize == 0) {
		return STATUS_INVALID_INFO_CLASS;
	}
	if (Length < RecordSize) {
		return STATUS_INFO_LENGTH_MISMATCH;
	}

	PFILE_OBJECT FileObject;
	NTSTATUS Status = ObReferenceObjectByHandle(FileHandle, &IoFileObjectType, (PVOID *)&FileObject);
	if (!NT_SUCCESS(Status)) {
		return Status;
	}
	if (!FileObject->ReadAccess) {   // FILE_LIST_DIRECTORY is FILE_READ_DATA
		ObfDereferenceObject(FileObject);
		return STATUS_ACCESS_DENIED;
	}

	PKEVENT UserEvent = nullptr;
	if (Event) {
		Status = ObReferenceObjectByHandle(Event, &ExEventObjectType, (PVOID *)&UserEvent);
		if (!NT_SUCCESS(Status)) {
			ObfDereferenceObject(FileObject);
			return Status;
		}
		UserEvent->Header.SignalState = 0;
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
		return IopCleanupFailedIrpAllocation(FileObject, UserEvent);
	}
	Irp->Tail.Overlay.OriginalFileObject = FileObject;
	Irp->Tail.Overlay.Thread = (PETHREAD)KeGetCurrentThread();
	Irp->Overlay.AsynchronousParameters.UserApcRoutine = ApcRoutine;
	Irp->Overlay.AsynchronousParameters.UserApcContext = ApcContext;
	Irp->UserBuffer = FileInformation;
	Irp->UserEvent = UserEvent;
	Irp->UserIosb = IoStatusBlock;
	Irp->Flags |= IRP_DEFER_IO_COMPLETION;

	PIO_STACK_LOCATION IrpStackPointer = IoGetNextIrpStackLocation(Irp);
	IrpStackPointer->MajorFunction = IRP_MJ_DIRECTORY_CONTROL;
	IrpStackPointer->MinorFunction = IRP_MN_QUERY_DIRECTORY;
	IrpStackPointer->Flags = RestartScan ? SL_RESTART_SCAN : 0;
	IrpStackPointer->FileObject = FileObject;
	IrpStackPointer->Parameters.QueryDirectory.Length = Length;
	IrpStackPointer->Parameters.QueryDirectory.FileName = (FileMask && FileMask->Length) ? FileMask : nullptr;
	IrpStackPointer->Parameters.QueryDirectory.FileInformationClass = FileInformationClass;

	FileObject->Event.Header.SignalState = 0;

	return IopSynchronousService(DeviceObject, Irp, FileObject, TRUE, IsSynchronousIo);
}
XK_EXPORT(NtQueryDirectoryFile);

// The I/O manager serves FilePositionInformation on synchronous handles itself
// (SetFilePointer); every other class goes to the file system.
NTSTATUS XBOXAPI NtSetInformationFile
(
	HANDLE FileHandle,
	PIO_STATUS_BLOCK IoStatusBlock,
	PVOID FileInformation,
	ULONG Length,
	FILE_INFORMATION_CLASS FileInformationClass
)
{
	NtpSetClass Class = NtpSetInformationClass(FileInformationClass);
	if (Class.Length == 0) {
		return STATUS_INVALID_INFO_CLASS;
	}
	if (Length < Class.Length) {
		return STATUS_INFO_LENGTH_MISMATCH;
	}

	PFILE_OBJECT FileObject;
	NTSTATUS Status = ObReferenceObjectByHandle(FileHandle, &IoFileObjectType, (PVOID *)&FileObject);
	if (!NT_SUCCESS(Status)) {
		return Status;
	}
	if (((Class.Access & FILE_WRITE_DATA) && !FileObject->WriteAccess) ||
		((Class.Access & DELETE) && !FileObject->DeleteAccess)) {
		ObfDereferenceObject(FileObject);
		return STATUS_ACCESS_DENIED;
	}
	if (FileInformationClass == FileCompletionInformation) {   // the I/O manager's own
		Status = NtpSetCompletionPort(FileObject, (const FILE_COMPLETION_INFORMATION *)FileInformation);
		if (NT_SUCCESS(Status)) {
			IoStatusBlock->Information = 0;
			IoStatusBlock->Status = Status;
		}
		ObfDereferenceObject(FileObject);
		return Status;
	}

	BOOLEAN IsSynchronousIo;
	if (FileObject->Flags & FO_SYNCHRONOUS_IO) {
		IopAcquireSynchronousFileLock(FileObject);
		IsSynchronousIo = TRUE;

		if (FileInformationClass == FilePositionInformation) {
			LARGE_INTEGER Position = PFILE_POSITION_INFORMATION(FileInformation)->CurrentByteOffset;
			if (Position.QuadPart < 0) {
				Status = STATUS_INVALID_PARAMETER;
			}
			else {
				FileObject->CurrentByteOffset = Position;
				IoStatusBlock->Information = 0;
				IoStatusBlock->Status = Status = STATUS_SUCCESS;
			}
			IopReleaseSynchronousFileLock(FileObject);
			ObfDereferenceObject(FileObject);
			return Status;
		}
	}
	else {
		IsSynchronousIo = FALSE;   // asynchronous: completion through the event, the file object or an APC
	}

	// A rename with a path: open the directory that is to hold the new name
	// (IO_OPEN_TARGET_DIRECTORY), which must be on the same volume; the file
	// system takes the last component from the record.  A bare name renames in
	// place.
	HANDLE TargetHandle = nullptr;
	PFILE_OBJECT TargetFileObject = nullptr;
	if (FileInformationClass == FileRenameInformation) {
		PFILE_RENAME_INFORMATION Rename = (PFILE_RENAME_INFORMATION)FileInformation;
		bool HasPath = Rename->RootDirectory != nullptr;
		for (USHORT i = 0; i < Rename->FileName.Length && !HasPath; ++i) {
			HasPath = Rename->FileName.Buffer[i] == '\\';
		}
		if (HasPath) {
			OBJECT_ATTRIBUTES TargetAttributes;
			InitializeObjectAttributes(&TargetAttributes, &Rename->FileName, OBJ_CASE_INSENSITIVE, Rename->RootDirectory);
			IO_STATUS_BLOCK TargetIoStatus;
			Status = IoCreateFile(&TargetHandle, FILE_WRITE_DATA | SYNCHRONIZE, &TargetAttributes, &TargetIoStatus, nullptr, 0,
				FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN, FILE_DIRECTORY_FILE, IO_OPEN_TARGET_DIRECTORY);
			if (NT_SUCCESS(Status)) {
				Status = ObReferenceObjectByHandle(TargetHandle, &IoFileObjectType, (PVOID *)&TargetFileObject);
				if (NT_SUCCESS(Status) && TargetFileObject->DeviceObject != FileObject->DeviceObject) {
					Status = STATUS_NOT_SAME_DEVICE;
				}
			}
			if (!NT_SUCCESS(Status)) {
				if (TargetFileObject) ObfDereferenceObject(TargetFileObject);
				if (TargetHandle) NtClose(TargetHandle);
				if (IsSynchronousIo) IopReleaseSynchronousFileLock(FileObject);
				ObfDereferenceObject(FileObject);
				return Status;
			}
		}
	}

	PDEVICE_OBJECT DeviceObject = FileObject->DeviceObject;
	PIRP Irp = IoAllocateIrp(DeviceObject->StackSize);
	if (!Irp) {
		if (TargetFileObject) ObfDereferenceObject(TargetFileObject);
		if (TargetHandle) NtClose(TargetHandle);
		return IopCleanupFailedIrpAllocation(FileObject, nullptr);
	}
	Irp->Tail.Overlay.OriginalFileObject = FileObject;
	Irp->Tail.Overlay.Thread = (PETHREAD)KeGetCurrentThread();
	Irp->UserBuffer = FileInformation;
	Irp->UserIosb = IoStatusBlock;
	Irp->Flags |= IRP_DEFER_IO_COMPLETION;

	PIO_STACK_LOCATION IrpStackPointer = IoGetNextIrpStackLocation(Irp);
	IrpStackPointer->MajorFunction = IRP_MJ_SET_INFORMATION;
	IrpStackPointer->FileObject = FileObject;
	IrpStackPointer->Parameters.SetFile.Length = Length;
	IrpStackPointer->Parameters.SetFile.FileInformationClass = FileInformationClass;
	IrpStackPointer->Parameters.SetFile.FileObject = TargetFileObject;

	FileObject->Event.Header.SignalState = 0;

	Status = IopSynchronousService(DeviceObject, Irp, FileObject, TRUE, IsSynchronousIo);
	if (TargetFileObject) {
		ObfDereferenceObject(TargetFileObject);
		NtClose(TargetHandle);
	}
	return Status;
}
XK_EXPORT(NtSetInformationFile);

// NtDeviceIoControlFile and NtFsControlFile: the IRP_MJ_DEVICE_CONTROL /
// IRP_MJ_FILE_SYSTEM_CONTROL requests, built by IopControlFile (iop.cpp), as
// nboxkrnl's nt/control.cpp does for the first.
NTSTATUS XBOXAPI NtDeviceIoControlFile
(
	HANDLE FileHandle,
	HANDLE Event,
	PIO_APC_ROUTINE ApcRoutine,
	PVOID ApcContext,
	PIO_STATUS_BLOCK IoStatusBlock,
	ULONG IoControlCode,
	PVOID InputBuffer,
	ULONG InputBufferLength,
	PVOID OutputBuffer,
	ULONG OutputBufferLength
)
{
	return IopControlFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, IoControlCode, InputBuffer, InputBufferLength, OutputBuffer,
		OutputBufferLength, IRP_MJ_DEVICE_CONTROL);
}
XK_EXPORT(NtDeviceIoControlFile);

NTSTATUS XBOXAPI NtFsControlFile
(
	HANDLE FileHandle,
	HANDLE Event,
	PIO_APC_ROUTINE ApcRoutine,
	PVOID ApcContext,
	PIO_STATUS_BLOCK IoStatusBlock,
	ULONG FsControlCode,
	PVOID InputBuffer,
	ULONG InputBufferLength,
	PVOID OutputBuffer,
	ULONG OutputBufferLength
)
{
	return IopControlFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, FsControlCode, InputBuffer, InputBufferLength, OutputBuffer,
		OutputBufferLength, IRP_MJ_FILE_SYSTEM_CONTROL);
}
XK_EXPORT(NtFsControlFile);

}  // extern "C"

// ---- Queries on a file object (kernel callers: XAPI, the D3D and DSound drivers) -----

namespace {

// IRP_MJ_QUERY_INFORMATION or IRP_MJ_QUERY_VOLUME_INFORMATION on a referenced
// file object, waited for here; the bytes returned in *ReturnedLength.
NTSTATUS IopQueryFileObject(PFILE_OBJECT FileObject, UCHAR MajorFunction, ULONG InformationClass, ULONG Length,
	PVOID Information, PULONG ReturnedLength)
{
	ObfReferenceObject(FileObject);   // the completion drops it
	BOOLEAN IsSynchronousIo = (FileObject->Flags & FO_SYNCHRONOUS_IO) != 0;
	if (IsSynchronousIo) {
		IopAcquireSynchronousFileLock(FileObject);
	}

	PDEVICE_OBJECT DeviceObject = FileObject->DeviceObject;
	PIRP Irp = IoAllocateIrp(DeviceObject->StackSize);
	if (!Irp) {
		return IopCleanupFailedIrpAllocation(FileObject, nullptr);
	}
	IO_STATUS_BLOCK IoStatusBlock = {};
	Irp->Tail.Overlay.OriginalFileObject = FileObject;
	Irp->Tail.Overlay.Thread = (PETHREAD)KeGetCurrentThread();
	Irp->UserBuffer = Information;
	Irp->UserIosb = &IoStatusBlock;
	Irp->Flags |= (IRP_SYNCHRONOUS_API | IRP_DEFER_IO_COMPLETION);

	PIO_STACK_LOCATION IrpStackPointer = IoGetNextIrpStackLocation(Irp);
	IrpStackPointer->MajorFunction = MajorFunction;
	IrpStackPointer->FileObject = FileObject;
	if (MajorFunction == IRP_MJ_QUERY_INFORMATION) {
		IrpStackPointer->Parameters.QueryFile.Length = Length;
		IrpStackPointer->Parameters.QueryFile.FileInformationClass = (FILE_INFORMATION_CLASS)InformationClass;
	}
	else {
		IrpStackPointer->Parameters.QueryVolume.Length = Length;
		IrpStackPointer->Parameters.QueryVolume.FsInformationClass = (FS_INFORMATION_CLASS)InformationClass;
	}

	FileObject->Event.Header.SignalState = 0;
	NTSTATUS Status = IopSynchronousService(DeviceObject, Irp, FileObject, TRUE, IsSynchronousIo);
	if ((Status == STATUS_PENDING) && !IsSynchronousIo) {
		KeWaitForSingleObject(&FileObject->Event, Executive, KernelMode, FALSE, nullptr);
		Status = FileObject->FinalStatus;
	}
	if (ReturnedLength) {
		*ReturnedLength = NT_SUCCESS(Status) ? IoStatusBlock.Information : 0;
	}
	return Status;
}

}  // namespace

extern "C" {

NTSTATUS XBOXAPI IoQueryFileInformation
(
	PFILE_OBJECT FileObject,
	FILE_INFORMATION_CLASS FileInformationClass,
	ULONG Length,
	PVOID FileInformation,
	PULONG ReturnedLength
)
{
	return IopQueryFileObject(FileObject, IRP_MJ_QUERY_INFORMATION, FileInformationClass, Length, FileInformation,
		ReturnedLength);
}
XK_EXPORT(IoQueryFileInformation);

NTSTATUS XBOXAPI IoQueryVolumeInformation
(
	PFILE_OBJECT FileObject,
	FS_INFORMATION_CLASS FsInformationClass,
	ULONG Length,
	PVOID FsInformation,
	PULONG ReturnedLength
)
{
	return IopQueryFileObject(FileObject, IRP_MJ_QUERY_VOLUME_INFORMATION, FsInformationClass, Length, FsInformation,
		ReturnedLength);
}
XK_EXPORT(IoQueryVolumeInformation);

}  // extern "C"
