// SPDX-License-Identifier: GPL-2.0-or-later
//
// Object manager glue: the object types this kernel's own subsystems
// define, wrappers for its Ke/Ps/Nt code over nboxkrnl's object manager
// (ob/), and NtWaitForMultipleObjectsEx.
#include "ob.h"

// The types allocate and free through the exported pool functions: the
// Xbox kernel test suite checks AllocateProcedure / FreeProcedure against
// the ExAllocatePoolWithTag and ExFreePool exports on a console.  Mutants
// and timers have delete procedures (nt.cpp), as the suite finds there.
extern "C" VOID XBOXAPI xk_delete_mutant(PVOID object);
extern "C" VOID XBOXAPI xk_delete_timer(PVOID object);

// Waitable objects keep their DISPATCHER_HEADER at offset 0: DefaultObject 0.
#define XK_OBJECT_TYPE_DELETE(name, tag, del) \
    extern "C" OBJECT_TYPE name = {ExAllocatePoolWithTag, ExFreePool, nullptr, del, nullptr, nullptr, tag};
#define XK_OBJECT_TYPE(name, tag) XK_OBJECT_TYPE_DELETE(name, tag, nullptr)

XK_OBJECT_TYPE(ExEventObjectType, 0x76657645)       // "Eve"
XK_EXPORT_DATA(ExEventObjectType);
XK_OBJECT_TYPE_DELETE(ExMutantObjectType, 0x6174754D, xk_delete_mutant)      // "Muta"
XK_EXPORT_DATA(ExMutantObjectType);
XK_OBJECT_TYPE(ExSemaphoreObjectType, 0x616D6553)   // "Sema"
XK_EXPORT_DATA(ExSemaphoreObjectType);
XK_OBJECT_TYPE_DELETE(ExTimerObjectType, 0x656D6954, xk_delete_timer)       // "Time"
XK_EXPORT_DATA(ExTimerObjectType);
XK_OBJECT_TYPE(PsThreadObjectType, 0x65726854)      // "Thre"
XK_EXPORT_DATA(PsThreadObjectType);

void* xk_ob_create(OBJECT_TYPE* type, ULONG body_size) {
    void* object = nullptr;
    if (!NT_SUCCESS(ObCreateObject(type, nullptr, body_size, &object))) return nullptr;
    memset(object, 0, body_size);
    return object;
}

NTSTATUS xk_ob_insert(void* object, ULONG* handle) {
    HANDLE h = nullptr;
    NTSTATUS s = ObInsertObject(object, nullptr, 0, &h);
    *handle = (ULONG)h;
    return s;
}

NTSTATUS xk_ob_reference_handle(ULONG handle, OBJECT_TYPE* type, void** object) {
    return ObReferenceObjectByHandle((HANDLE)handle, type, object);
}

void xk_ob_reference(void* object) { ObfReferenceObject(object); }
void xk_ob_dereference(void* object) { ObfDereferenceObject(object); }

// ---- Exports ------------------------------------------------------------------

// Ported exports (ob/): checked against the export table here.
XK_EXPORT(ObCreateObject);
XK_EXPORT(ObInsertObject);
XK_EXPORT(ObMakeTemporaryObject);
XK_EXPORT(ObOpenObjectByName);
XK_EXPORT(ObOpenObjectByPointer);
XK_EXPORT(ObReferenceObjectByHandle);
XK_EXPORT(ObReferenceObjectByName);
XK_EXPORT(ObReferenceObjectByPointer);
XK_EXPORT(ObfDereferenceObject);
XK_EXPORT(ObfReferenceObject);
XK_EXPORT(NtClose);
XK_EXPORT_DATA(ObDirectoryObjectType);
XK_EXPORT_DATA(ObSymbolicLinkObjectType);
XK_EXPORT_DATA(ObpObjectHandleTable);

// The object a wait on `object` waits on: itself plus DefaultObject as an
// offset, or the object DefaultObject points to (a kernel address).
static void* wait_object(void* object) {
    void* d = xk_ob_header(object)->Type->DefaultObject;
    if ((LONG)(ULONG)d >= 0) return static_cast<char*>(object) + (ULONG)d;
    return d;
}


extern "C" NTSTATUS XBOXAPI NtWaitForMultipleObjectsEx(ULONG count, HANDLE* handles, ULONG wait_type, KPROCESSOR_MODE mode,
                                                       BOOLEAN alertable, LARGE_INTEGER* timeout) {
    constexpr ULONG MAX_WAIT = 64;   // MAXIMUM_WAIT_OBJECTS
    if (count == 0 || count > MAX_WAIT) return X_STATUS_INVALID_PARAMETER;
    void* objects[MAX_WAIT];
    void* waits[MAX_WAIT];
    KWAIT_BLOCK blocks[MAX_WAIT];
    ULONG n = 0;
    NTSTATUS s = X_STATUS_SUCCESS;
    for (; n < count; ++n) {
        s = xk_ob_reference_handle(reinterpret_cast<ULONG_PTR>(handles[n]), nullptr, &objects[n]);
        if (!XK_NT_SUCCESS(s)) break;
        waits[n] = wait_object(objects[n]);
    }
    if (n == count) s = KeWaitForMultipleObjects(count, waits, wait_type, 6, mode, alertable, timeout, blocks);
    for (ULONG i = 0; i < n; ++i) xk_ob_dereference(objects[i]);
    return s;
}
XK_EXPORT(NtWaitForMultipleObjectsEx);
