/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * ergo720                Copyright (c) 2018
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

// Ported from nboxkrnl (PatrickvL fork, branch xermu @ 34e7e7b): NtFlushBuffersFile
// and NtQueryFullAttributesFile from src/nt/file.cpp, IoDismountVolumeByName and
// IoMarkIrpMustComplete from src/io/io.cpp; see oxkrnl/NOTICE.

#include "io.hpp"
#include "iop.hpp"

extern "C" {

NTSTATUS XBOXAPI NtQueryInformationFile(HANDLE FileHandle, PIO_STATUS_BLOCK IoStatusBlock, PVOID FileInformation,
	ULONG Length, FILE_INFORMATION_CLASS FileInformationClass);   // file.cpp

EXPORTNUM(198) NTSTATUS XBOXAPI NtFlushBuffersFile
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
		IsSynchronousIo = FALSE;
		RIP_API_MSG("Asynchronous IO is not supported");
	}

	PDEVICE_OBJECT DeviceObject = FileObject->DeviceObject;
	PIRP Irp = IoAllocateIrp(DeviceObject->StackSize);
	if (!Irp) {
		return IopCleanupFailedIrpAllocation(FileObject, nullptr);
	}

	Irp->Tail.Overlay.OriginalFileObject = FileObject;
	Irp->Tail.Overlay.Thread = (PETHREAD)KeGetCurrentThread();
	Irp->Flags = IRP_SYNCHRONOUS_API | IRP_DEFER_IO_COMPLETION;
	if (IsSynchronousIo) {
		Irp->UserIosb = IoStatusBlock;
	}

	PIO_STACK_LOCATION IrpStackPointer = IoGetNextIrpStackLocation(Irp);
	IrpStackPointer->MajorFunction = IRP_MJ_FLUSH_BUFFERS;
	IrpStackPointer->FileObject = FileObject;

	FileObject->Event.Header.SignalState = 0;

	return IopSynchronousService(DeviceObject, Irp, FileObject, TRUE, IsSynchronousIo);
}
XK_EXPORT(NtFlushBuffersFile);

EXPORTNUM(210) NTSTATUS XBOXAPI NtQueryFullAttributesFile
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

EXPORTNUM(91) NTSTATUS XBOXAPI IoDismountVolumeByName
(
	PSTRING VolumeName
)
{
	// Stub: the file systems keep no cached state to write back, and none
	// implements DriverDismountVolume yet
	return STATUS_SUCCESS;
}
XK_EXPORT(IoDismountVolumeByName);

EXPORTNUM(359) BOOLEAN XBOXAPI IoMarkIrpMustComplete
(
	PIRP Irp
)
{
	// Stub
	return TRUE;
}
XK_EXPORT(IoMarkIrpMustComplete);

}  // extern "C"
