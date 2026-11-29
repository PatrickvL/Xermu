// SPDX-License-Identifier: GPL-2.0-or-later
//
// Object manager: reference-counted objects with a header, object types,
// and the handle table.
#pragma once

#include "ke.h"

struct OBJECT_TYPE {
    void* AllocateProcedure;   // PVOID (stdcall *)(SIZE_T, ULONG tag)
    void* FreeProcedure;       // VOID (stdcall *)(PVOID)
    void* CloseProcedure;      // VOID (stdcall *)(PVOID object, ULONG handle_count)
    void* DeleteProcedure;     // VOID (stdcall *)(PVOID object)
    void* ParseProcedure;
    void* DefaultObject;       // what a wait on the object waits on (an offset if small)
    ULONG PoolTag;
};

struct OBJECT_HEADER {
    LONG PointerCount;
    LONG HandleCount;
    OBJECT_TYPE* Type;
    ULONG Flags;
};
static_assert(sizeof(OBJECT_HEADER) == 0x10);

inline OBJECT_HEADER* xk_ob_header(void* object) { return static_cast<OBJECT_HEADER*>(object) - 1; }

constexpr ULONG XK_CURRENT_THREAD_HANDLE = 0xFFFFFFFE;   // NtCurrentThread()

extern "C" OBJECT_TYPE ExEventObjectType, ExMutantObjectType, ExSemaphoreObjectType, ExTimerObjectType,
    PsThreadObjectType, ObDirectoryObjectType, ObSymbolicLinkObjectType;

void* xk_ob_create(OBJECT_TYPE* type, ULONG body_size);         // zeroed body, one reference; null if no memory
NTSTATUS xk_ob_insert(void* object, ULONG* handle);              // the creation reference moves to the handle
NTSTATUS xk_ob_reference_handle(ULONG handle, OBJECT_TYPE* type, void** object);   // type null = any
void xk_ob_reference(void* object);
void xk_ob_dereference(void* object);
