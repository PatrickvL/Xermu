/*
* SPDX-License-Identifier: GPL-2.0+
*
* ergo720                Copyright (c) 2023
* PatrickvL              Copyright (c) 2017
* Fisherman166           Copyright (c) 2020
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

// Ported from nboxkrnl src/ex/rwlock.cpp @ 9c81dbfa358db6872d26652d9c6dc5988de87f58
// (which takes it from Cxbx-Reloaded): the open kernel's types and calls,
// otherwise unchanged.

#include "ke.h"

struct ERWLOCK {
	LONG LockCount;
	ULONG WritersWaitingCount;
	ULONG ReadersWaitingCount;
	ULONG ReadersEntryCount;
	KEVENT WriterEvent;
	KSEMAPHORE ReaderSemaphore;
};
using PERWLOCK = ERWLOCK *;

extern "C" VOID XBOXAPI KeInitializeSemaphore(KSEMAPHORE *, LONG, LONG);
extern "C" LONG XBOXAPI KeReleaseSemaphore(KSEMAPHORE *, KPRIORITY, LONG, BOOLEAN);

static inline void disable() { xk_cli(); }
static inline void enable() { xk_sti(); }

// Source: Cxbx-Reloaded
extern "C" VOID XBOXAPI ExAcquireReadWriteLockExclusive
(
	PERWLOCK ReadWriteLock
)
{
	disable();
	if (__atomic_add_fetch(&ReadWriteLock->LockCount, 1, __ATOMIC_SEQ_CST)) {
		ReadWriteLock->WritersWaitingCount++;
		enable();
		KeWaitForSingleObject(&ReadWriteLock->WriterEvent, 0 /* Executive */, 0 /* KernelMode */, 0, nullptr);
	}
	else {
		enable();
	}
}
XK_EXPORT(ExAcquireReadWriteLockExclusive);

// Source: Cxbx-Reloaded
extern "C" VOID XBOXAPI ExAcquireReadWriteLockShared
(
	PERWLOCK ReadWriteLock
)
{
	disable();
	bool MustWaitOnActiveWrite = ReadWriteLock->ReadersEntryCount == 0;
	bool MustWaitOnAQueuedWrite = (ReadWriteLock->ReadersEntryCount != 0) && (ReadWriteLock->WritersWaitingCount != 0);
	bool MustWait = MustWaitOnActiveWrite || MustWaitOnAQueuedWrite;
	if (__atomic_add_fetch(&ReadWriteLock->LockCount, 1, __ATOMIC_SEQ_CST) && MustWait) {
		ReadWriteLock->ReadersWaitingCount++;
		enable();
		KeWaitForSingleObject(&ReadWriteLock->ReaderSemaphore, 0 /* Executive */, 0 /* KernelMode */, 0, nullptr);
	}
	else {
		ReadWriteLock->ReadersEntryCount++;
		enable();
	}
}
XK_EXPORT(ExAcquireReadWriteLockShared);

// Source: Cxbx-Reloaded
extern "C" VOID XBOXAPI ExInitializeReadWriteLock
(
	PERWLOCK ReadWriteLock
)
{
	ReadWriteLock->LockCount = -1;
	ReadWriteLock->WritersWaitingCount = 0;
	ReadWriteLock->ReadersWaitingCount = 0;
	ReadWriteLock->ReadersEntryCount = 0;
	KeInitializeEvent(&ReadWriteLock->WriterEvent, xboxkrnl::object_type::EVENT_SYNCHRONIZATION, 0);
	KeInitializeSemaphore(&ReadWriteLock->ReaderSemaphore, 0, 0x7FFFFFFF);
}
XK_EXPORT(ExInitializeReadWriteLock);

// Source: Cxbx-Reloaded
extern "C" VOID XBOXAPI ExReleaseReadWriteLock
(
	PERWLOCK ReadWriteLock
)
{
	disable();
	if (__atomic_sub_fetch(&ReadWriteLock->LockCount, 1, __ATOMIC_SEQ_CST) == -1) {
		ReadWriteLock->ReadersEntryCount = 0;
		enable();
		return;
	}

	if (ReadWriteLock->ReadersEntryCount == 0) {
		if (ReadWriteLock->ReadersWaitingCount != 0) {
			ULONG OriReadersWaiting = ReadWriteLock->ReadersWaitingCount;
			ReadWriteLock->ReadersEntryCount = ReadWriteLock->ReadersWaitingCount;
			ReadWriteLock->ReadersWaitingCount = 0;
			enable();
			KeReleaseSemaphore(&ReadWriteLock->ReaderSemaphore, 1 /* PRIORITY_BOOST_SEMAPHORE */, OriReadersWaiting, 0);
			return;
		}
	}
	else {
		ReadWriteLock->ReadersEntryCount--;
		if (ReadWriteLock->ReadersEntryCount != 0) {
			enable();
			return;
		}
	}

	ReadWriteLock->WritersWaitingCount--;
	enable();
	KeSetEvent(&ReadWriteLock->WriterEvent, 1 /* PRIORITY_BOOST_EVENT */, 0);
}
XK_EXPORT(ExReleaseReadWriteLock);
