// SPDX-License-Identifier: GPL-2.0-or-later
//
// oxkrnl - the open Xbox kernel.
//
// Ex: pool, interlocked operations and the read/write lock (ex_rwlock.cpp).
#pragma once

#include "ke.h"

struct ERWLOCK {
    LONG LockCount;
    ULONG WritersWaitingCount;
    ULONG ReadersWaitingCount;
    ULONG ReadersEntryCount;
    KEVENT WriterEvent;
    KSEMAPHORE ReaderSemaphore;
};
using PERWLOCK = ERWLOCK*;

extern "C" {
LONG FASTCALL InterlockedIncrement(volatile LONG* addend);
LONG FASTCALL InterlockedDecrement(volatile LONG* addend);
void* XBOXAPI ExAllocatePoolWithTag(ULONG bytes, ULONG tag);
VOID XBOXAPI ExFreePool(void* p);
VOID XBOXAPI ExAcquireReadWriteLockExclusive(ERWLOCK* lock);
VOID XBOXAPI ExAcquireReadWriteLockShared(ERWLOCK* lock);
VOID XBOXAPI ExReleaseReadWriteLock(ERWLOCK* lock);
VOID XBOXAPI ExInitializeReadWriteLock(ERWLOCK* lock);
}
