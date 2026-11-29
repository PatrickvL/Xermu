// SPDX-License-Identifier: GPL-2.0-or-later
//
// Object manager: nboxkrnl's (ob/, ported) plus the object types the rest
// of this kernel defines, and small wrappers its Ke/Ps/Nt code uses.
#pragma once

#include "ob/ob.hpp"
#include "ob/obp.hpp"

inline OBJECT_HEADER* xk_ob_header(void* object) { return GetObjHeader(object); }

constexpr ULONG XK_CURRENT_THREAD_HANDLE = 0xFFFFFFFE;   // NtCurrentThread()

extern "C" OBJECT_TYPE ExEventObjectType, ExMutantObjectType, ExSemaphoreObjectType, ExTimerObjectType,
    PsThreadObjectType;

void* xk_ob_create(OBJECT_TYPE* type, ULONG body_size);         // zeroed body, one reference; null if no memory
NTSTATUS xk_ob_insert(void* object, ULONG* handle);              // unnamed; the creation reference moves to the handle
NTSTATUS xk_ob_reference_handle(ULONG handle, OBJECT_TYPE* type, void** object);   // type null = any
void xk_ob_reference(void* object);
void xk_ob_dereference(void* object);
