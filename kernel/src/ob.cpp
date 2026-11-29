// SPDX-License-Identifier: GPL-2.0-or-later
//
// Object manager, first part: headers and reference counts, the object
// types titles import, the handle table, NtClose and the waits by handle.
// Names (directories, symbolic links) come with the I/O manager.
#include "ob.h"

namespace {

constexpr ULONG MAX_HANDLES = 4096;
void* g_handles[MAX_HANDLES];   // handle = (index + 1) * 4

void* XBOXAPI default_allocate(ULONG size, ULONG tag) { return xk_pool_alloc(size, tag); }
void XBOXAPI default_free(void* p) { xk_pool_free(p); }

}  // namespace

// Waitable objects keep their DISPATCHER_HEADER at offset 0: DefaultObject 0.
#define XK_OBJECT_TYPE(name, tag)                                                                   \
    extern "C" OBJECT_TYPE name = {reinterpret_cast<void*>(default_allocate),                        \
                                   reinterpret_cast<void*>(default_free), nullptr, nullptr, nullptr, \
                                   nullptr, tag};

XK_OBJECT_TYPE(ExEventObjectType, 0x76657645);       // "Eve"
XK_EXPORT_DATA(ExEventObjectType);
XK_OBJECT_TYPE(ExMutantObjectType, 0x6174754D);      // "Muta"
XK_EXPORT_DATA(ExMutantObjectType);
XK_OBJECT_TYPE(ExSemaphoreObjectType, 0x616D6553);   // "Sema"
XK_EXPORT_DATA(ExSemaphoreObjectType);
XK_OBJECT_TYPE(ExTimerObjectType, 0x656D6954);       // "Time"
XK_EXPORT_DATA(ExTimerObjectType);
XK_OBJECT_TYPE(PsThreadObjectType, 0x65726854);      // "Thre"
XK_EXPORT_DATA(PsThreadObjectType);
XK_OBJECT_TYPE(ObDirectoryObjectType, 0x65726944);   // "Dire"
XK_EXPORT_DATA(ObDirectoryObjectType);
XK_OBJECT_TYPE(ObSymbolicLinkObjectType, 0x626D7953);   // "Symb"
XK_EXPORT_DATA(ObSymbolicLinkObjectType);

void* xk_ob_create(OBJECT_TYPE* type, ULONG body_size) {
    using Alloc = void*(XBOXAPI*)(ULONG, ULONG);
    ULONG size = sizeof(OBJECT_HEADER) + body_size;
    auto* h = static_cast<OBJECT_HEADER*>(reinterpret_cast<Alloc>(type->AllocateProcedure)(size, type->PoolTag));
    if (!h) return nullptr;
    memset(h, 0, size);
    h->PointerCount = 1;
    h->Type = type;
    return h + 1;
}

NTSTATUS xk_ob_insert(void* object, ULONG* handle) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    for (ULONG i = 0; i < MAX_HANDLES; ++i) {
        if (!g_handles[i]) {
            g_handles[i] = object;
            ++xk_ob_header(object)->HandleCount;
            xk_lower_irql(old);
            *handle = (i + 1) * 4;
            return X_STATUS_SUCCESS;
        }
    }
    xk_lower_irql(old);
    xk_ob_dereference(object);
    return X_STATUS_INSUFFICIENT_RESOURCES;
}

NTSTATUS xk_ob_reference_handle(ULONG handle, OBJECT_TYPE* type, void** object) {
    void* o = nullptr;
    if (handle == XK_CURRENT_THREAD_HANDLE) {
        o = xk_thread();
    } else {
        ULONG i = handle / 4 - 1;
        if ((handle & 3) || i >= MAX_HANDLES) return X_STATUS_INVALID_HANDLE;
        KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
        o = g_handles[i];
        if (o) xk_ob_reference(o);
        xk_lower_irql(old);
        if (!o) return X_STATUS_INVALID_HANDLE;
        if (type && xk_ob_header(o)->Type != type) {
            xk_ob_dereference(o);
            return X_STATUS_OBJECT_TYPE_MISMATCH;
        }
        *object = o;
        return X_STATUS_SUCCESS;
    }
    if (type && type != &PsThreadObjectType) return X_STATUS_OBJECT_TYPE_MISMATCH;
    xk_ob_reference(o);
    *object = o;
    return X_STATUS_SUCCESS;
}

void xk_ob_reference(void* object) { __atomic_add_fetch(&xk_ob_header(object)->PointerCount, 1, __ATOMIC_SEQ_CST); }

void xk_ob_dereference(void* object) {
    OBJECT_HEADER* h = xk_ob_header(object);
    if (__atomic_sub_fetch(&h->PointerCount, 1, __ATOMIC_SEQ_CST) > 0) return;
    if (h->Type->DeleteProcedure) reinterpret_cast<void(XBOXAPI*)(void*)>(h->Type->DeleteProcedure)(object);
    reinterpret_cast<void(XBOXAPI*)(void*)>(h->Type->FreeProcedure)(h);
}

// ---- Exports ------------------------------------------------------------------

extern "C" NTSTATUS XBOXAPI NtClose(ULONG handle) {
    ULONG i = handle / 4 - 1;
    if ((handle & 3) || i >= MAX_HANDLES) return X_STATUS_INVALID_HANDLE;
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    void* o = g_handles[i];
    g_handles[i] = nullptr;
    xk_lower_irql(old);
    if (!o) return X_STATUS_INVALID_HANDLE;
    OBJECT_HEADER* h = xk_ob_header(o);
    LONG left = __atomic_sub_fetch(&h->HandleCount, 1, __ATOMIC_SEQ_CST);
    if (h->Type->CloseProcedure) reinterpret_cast<void(XBOXAPI*)(void*, ULONG)>(h->Type->CloseProcedure)(o, left + 1);
    xk_ob_dereference(o);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(NtClose);

extern "C" NTSTATUS XBOXAPI ObReferenceObjectByHandle(ULONG handle, OBJECT_TYPE* type, void** object) {
    return xk_ob_reference_handle(handle, type, object);
}
XK_EXPORT(ObReferenceObjectByHandle);

extern "C" NTSTATUS XBOXAPI ObReferenceObjectByPointer(void* object, OBJECT_TYPE* type) {
    if (type && xk_ob_header(object)->Type != type) return X_STATUS_OBJECT_TYPE_MISMATCH;
    xk_ob_reference(object);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(ObReferenceObjectByPointer);

extern "C" VOID FASTCALL ObfReferenceObject(void* object) { xk_ob_reference(object); }
XK_EXPORT(ObfReferenceObject);

extern "C" VOID FASTCALL ObfDereferenceObject(void* object) { xk_ob_dereference(object); }
XK_EXPORT(ObfDereferenceObject);

// The object a wait on `object` waits on: itself, or what its type's
// DefaultObject names (an offset into it, or an object of its own).
static void* wait_object(void* object) {
    void* d = xk_ob_header(object)->Type->DefaultObject;
    if ((ULONG)d < 0x10000) return static_cast<char*>(object) + (ULONG)d;
    return d;
}

extern "C" NTSTATUS XBOXAPI NtWaitForSingleObjectEx(ULONG handle, CHAR mode, BOOLEAN alertable,
                                                    LARGE_INTEGER* timeout) {
    void* o;
    NTSTATUS s = xk_ob_reference_handle(handle, nullptr, &o);
    if (!XK_NT_SUCCESS(s)) return s;
    s = KeWaitForSingleObject(wait_object(o), 6 /* UserRequest */, mode, alertable, timeout);
    xk_ob_dereference(o);
    return s;
}
XK_EXPORT(NtWaitForSingleObjectEx);

extern "C" NTSTATUS XBOXAPI NtWaitForSingleObject(ULONG handle, BOOLEAN alertable, LARGE_INTEGER* timeout) {
    return NtWaitForSingleObjectEx(handle, 1, alertable, timeout);
}
XK_EXPORT(NtWaitForSingleObject);

extern "C" NTSTATUS XBOXAPI KeWaitForMultipleObjects(ULONG, void**, ULONG, ULONG, CHAR, BOOLEAN, LARGE_INTEGER*,
                                                     KWAIT_BLOCK*);

extern "C" NTSTATUS XBOXAPI NtWaitForMultipleObjectsEx(ULONG count, ULONG* handles, ULONG wait_type, CHAR mode,
                                                       BOOLEAN alertable, LARGE_INTEGER* timeout) {
    constexpr ULONG MAX_WAIT = 64;   // MAXIMUM_WAIT_OBJECTS
    if (count == 0 || count > MAX_WAIT) return X_STATUS_INVALID_PARAMETER;
    void* objects[MAX_WAIT];
    void* waits[MAX_WAIT];
    KWAIT_BLOCK blocks[MAX_WAIT];
    ULONG n = 0;
    NTSTATUS s = X_STATUS_SUCCESS;
    for (; n < count; ++n) {
        s = xk_ob_reference_handle(handles[n], nullptr, &objects[n]);
        if (!XK_NT_SUCCESS(s)) break;
        waits[n] = wait_object(objects[n]);
    }
    if (n == count) s = KeWaitForMultipleObjects(count, waits, wait_type, 6, mode, alertable, timeout, blocks);
    for (ULONG i = 0; i < n; ++i) xk_ob_dereference(objects[i]);
    return s;
}
XK_EXPORT(NtWaitForMultipleObjectsEx);
