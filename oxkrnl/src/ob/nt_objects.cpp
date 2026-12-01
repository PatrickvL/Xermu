/*
* SPDX-License-Identifier: GPL-2.0+
*
* ergo720                Copyright (c) 2023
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

// Ported from nboxkrnl src/nt/objects.cpp @ 9c81dbfa358db6872d26652d9c6dc5988de87f58; see oxkrnl/NOTICE.

#include "../ob.h"
#include "obp.hpp"
#include <string.h>


NTSTATUS XBOXAPI NtClose
(
	HANDLE Handle
)
{
	KIRQL OldIrql = ObLock();

	if (PVOID Object = ObpDestroyObjectHandle(Handle); Object != NULL_HANDLE) {
		POBJECT_HEADER Obj = GetObjHeader(Object);
		LONG HandleCount = Obj->HandleCount;
		--Obj->HandleCount;

		if (Obj->Type->CloseProcedure) {
			ObUnlock(OldIrql);
			Obj->Type->CloseProcedure(Object, HandleCount);
			OldIrql = ObLock();
		}

		if ((Obj->HandleCount == 0) && (Obj->Flags & OB_FLAG_ATTACHED_OBJECT) && !(Obj->Flags & OB_FLAG_PERMANENT_OBJECT)) {
			ObpDetachNamedObject(Object, OldIrql);
		}
		else {
			ObUnlock(OldIrql);
		}

		ObfDereferenceObject(Object);

		return STATUS_SUCCESS;
	}

	ObUnlock(OldIrql);

	return STATUS_INVALID_HANDLE;
}
XK_EXPORT(NtClose);

// Port: oxkrnl's own (nboxkrnl lacks it), with Cxbx-Reloaded's semantics: a
// second handle to the source's object (NtCurrentThread() gives the calling
// thread), the source closed first with DUPLICATE_CLOSE_SOURCE.  The Xbox has
// no access masks per handle, so there is nothing else to copy.
NTSTATUS XBOXAPI NtDuplicateObject
(
	HANDLE SourceHandle,
	PHANDLE TargetHandle,
	ULONG Options
)
{
	constexpr ULONG DUPLICATE_CLOSE_SOURCE = 1;
	*TargetHandle = NULL_HANDLE;

	PVOID Object;
	NTSTATUS Status = ObReferenceObjectByHandle(SourceHandle, nullptr, &Object);
	if (!NT_SUCCESS(Status)) {
		return Status;
	}

	if (Options & DUPLICATE_CLOSE_SOURCE) {
		NtClose(SourceHandle);
	}

	Status = ObOpenObjectByPointer(Object, GetObjHeader(Object)->Type, TargetHandle);
	ObfDereferenceObject(Object);

	return Status;
}
XK_EXPORT(NtDuplicateObject);

NTSTATUS XBOXAPI NtCreateDirectoryObject
(
	PHANDLE DirectoryHandle,
	POBJECT_ATTRIBUTES ObjectAttributes
)
{
	*DirectoryHandle = NULL_HANDLE;
	PVOID Object;
	NTSTATUS Status = ObCreateObject(&ObDirectoryObjectType, ObjectAttributes, sizeof(OBJECT_DIRECTORY), &Object);

	if (NT_SUCCESS(Status)) {
		memset(Object, 0, sizeof(OBJECT_DIRECTORY));
		Status = ObInsertObject(Object, ObjectAttributes, 0, DirectoryHandle);
	}

	return Status;
}
XK_EXPORT(NtCreateDirectoryObject);

NTSTATUS XBOXAPI NtOpenDirectoryObject
(
	PHANDLE DirectoryHandle,
	POBJECT_ATTRIBUTES ObjectAttributes
)
{
	return ObOpenObjectByName(ObjectAttributes, &ObDirectoryObjectType, nullptr, DirectoryHandle);
}
XK_EXPORT(NtOpenDirectoryObject);

// One entry per call, the next after *Context (the entry's index in hash
// bucket order), as an OBJECT_DIRECTORY_INFORMATION {Name, Type} with the
// name's characters after it in the buffer; Type is the object type's pool
// tag.  The Xbox layout follows nxdk's header; the console's entry order and
// the type field have not been compared on hardware.
struct OBJECT_DIRECTORY_INFORMATION {
	OBJECT_STRING Name;
	ULONG Type;
};

NTSTATUS XBOXAPI NtQueryDirectoryObject
(
	HANDLE DirectoryHandle,
	PVOID Buffer,
	ULONG Length,
	BOOLEAN RestartScan,
	PULONG Context,
	PULONG ReturnLength
)
{
	PVOID Object;
	NTSTATUS Status = ObReferenceObjectByHandle(DirectoryHandle, &ObDirectoryObjectType, &Object);
	if (!NT_SUCCESS(Status)) {
		return Status;
	}

	const ULONG Wanted = RestartScan ? 0 : *Context;
	ULONG Index = 0;
	POBJECT_HEADER_NAME_INFO Found = nullptr;
	KIRQL OldIrql = ObLock();
	POBJECT_DIRECTORY Directory = (POBJECT_DIRECTORY)Object;
	for (ULONG Bucket = 0; Bucket < OB_NUMBER_HASH_BUCKETS && !Found; ++Bucket) {
		for (POBJECT_HEADER_NAME_INFO Entry = Directory->HashBuckets[Bucket]; Entry; Entry = Entry->ChainLink) {
			if (Index++ == Wanted) {
				Found = Entry;
				break;
			}
		}
	}

	if (!Found) {
		Status = STATUS_NO_MORE_ENTRIES;
	}
	else {
		const ULONG Needed = sizeof(OBJECT_DIRECTORY_INFORMATION) + Found->Name.Length;
		if (ReturnLength) {
			*ReturnLength = Needed;
		}
		if (Length < Needed) {
			Status = STATUS_BUFFER_TOO_SMALL;
		}
		else {
			auto Info = (OBJECT_DIRECTORY_INFORMATION *)Buffer;
			PCHAR Name = (PCHAR)(Info + 1);
			memcpy(Name, Found->Name.Buffer, Found->Name.Length);
			Info->Name.Length = Found->Name.Length;
			Info->Name.MaximumLength = Found->Name.Length;
			Info->Name.Buffer = Name;
			Info->Type = GetObjHeader(GetObjectFromDirInfoHeader(Found))->Type->PoolTag;
			*Context = Wanted + 1;
		}
	}
	ObUnlock(OldIrql);
	ObfDereferenceObject(Object);

	return Status;
}
XK_EXPORT(NtQueryDirectoryObject);

NTSTATUS XBOXAPI NtOpenSymbolicLinkObject
(
	PHANDLE LinkHandle,
	POBJECT_ATTRIBUTES ObjectAttributes
)
{
	return ObOpenObjectByName(ObjectAttributes, &ObSymbolicLinkObjectType, nullptr, LinkHandle);
}
XK_EXPORT(NtOpenSymbolicLinkObject);

NTSTATUS XBOXAPI NtQuerySymbolicLinkObject
(
	HANDLE LinkHandle,
	PSTRING LinkTarget,
	PULONG ReturnedLength
)
{
	POBJECT_SYMBOLIC_LINK SymbolicLink;
	NTSTATUS Status = ObReferenceObjectByHandle(LinkHandle, &ObSymbolicLinkObjectType, (PVOID *)&SymbolicLink);
	if (!NT_SUCCESS(Status)) {
		return Status;
	}

	ULONG LinkLength = SymbolicLink->LinkTarget.Length, BytesToCopy;
	if (LinkLength > LinkTarget->MaximumLength) {
		Status = STATUS_BUFFER_TOO_SMALL;
		BytesToCopy = LinkTarget->MaximumLength;
	}
	else {
		Status = STATUS_SUCCESS;
		BytesToCopy = LinkLength;
	}

	memcpy(LinkTarget->Buffer, SymbolicLink->LinkTarget.Buffer, BytesToCopy);
	LinkTarget->Length = BytesToCopy;
	ObfDereferenceObject(SymbolicLink);

	if (ReturnedLength) {
		*ReturnedLength = LinkLength;
	}

	return Status;
}
XK_EXPORT(NtQuerySymbolicLinkObject);

NTSTATUS XBOXAPI NtWaitForSingleObject
(
	HANDLE Handle,
	BOOLEAN Alertable,
	PLARGE_INTEGER Timeout
)
{
	return NtWaitForSingleObjectEx(Handle, KernelMode, Alertable, Timeout);
}
XK_EXPORT(NtWaitForSingleObject);

NTSTATUS XBOXAPI NtWaitForSingleObjectEx
(
	HANDLE Handle,
	KPROCESSOR_MODE WaitMode,
	BOOLEAN Alertable,
	PLARGE_INTEGER Timeout
)
{
	PVOID Object;
	NTSTATUS Status = ObReferenceObjectByHandle(Handle, nullptr, &Object);

	if (NT_SUCCESS(Status)) {
		// The following has to extract the member DISPATCHER_HEADER::Header of the object to be waited on. If Handle refers to an object that cannot be waited on,
		// then OBJECT_TYPE::DefaultObject holds the address of ObpDefaultObject, which is a global KEVENT always signalled, and thus the wait will be satisfied
		// immediately. Notice that, because the kernel has a fixed load address of 0x80010000, then &ObpDefaultObject will be interpreted as a negative number,
		// allowing us to distinguish the can't wait/can wait kinds of objects apart.

		POBJECT_HEADER Obj = GetObjHeader(Object); // get Ob header (NOT the same as DISPATCHER_HEADER)
		PVOID ObjectToWaitOn = Obj->Type->DefaultObject;

		if ((LONG_PTR)ObjectToWaitOn >= 0) {
			ObjectToWaitOn = (PCHAR)Object + (ULONG_PTR)ObjectToWaitOn; // DefaultObject is the offset of DISPATCHER_HEADER::Header
		}

		// KeWaitForSingleObject will raise an exception if the Handle is a mutant and its limit is exceeded
		// (port: no compiler SEH runtime here, so the exception goes to the caller's handlers)
		Status = KeWaitForSingleObject(ObjectToWaitOn, UserRequest, WaitMode, Alertable, Timeout);

		ObfDereferenceObject(Object);
	}

	return Status;
}
XK_EXPORT(NtWaitForSingleObjectEx);
