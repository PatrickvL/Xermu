// SPDX-License-Identifier: GPL-2.0-or-later
//
// oxkrnl - the open Xbox kernel.
//
// The Nt file services nboxkrnl does not have: NtQueryDirectoryFile.  They
// follow NT semantics (Cxbx-Reloaded's EmuKrnlNt.cpp and ReactOS as
// references) and build their IRPs the way the ported file.cpp does
// (NtReadFile/NtQueryInformationFile): synchronous file objects only, the
// I/O status block written through deferred completion.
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

}  // namespace

extern "C" {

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
		IsSynchronousIo = FALSE;
		RIP_API_MSG("Asynchronous IO is not supported");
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
	if (IsSynchronousIo) {
		Irp->UserIosb = IoStatusBlock;
	}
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

}  // extern "C"
