// SPDX-License-Identifier: GPL-2.0-or-later
//
// I/O manager, first part: the symbolic links of the object name space
// (drive letters).  Device objects, file objects and the file system
// drivers come with the IDE/ATAPI drivers.
//
// Names are OBJECT_STRINGs (counted ANSI strings) and compare without case.
#include "ob.h"

namespace {

struct OBJECT_ATTRIBUTES {
    ULONG RootDirectory;
    ANSI_STRING* ObjectName;
    ULONG Attributes;
};

constexpr ULONG MAX_LINKS = 64, MAX_NAME = 260;

struct Link {
    bool used;
    char name[MAX_NAME];
    USHORT name_length;
    char target[MAX_NAME];
    USHORT target_length;
};
Link g_links[MAX_LINKS];

// A symbolic link object: what NtOpenSymbolicLinkObject hands out.
struct SymbolicLink {
    ANSI_STRING Target;
    char buffer[MAX_NAME];
};

char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

bool same_name(const char* a, USHORT alen, const char* b, USHORT blen) {
    if (alen != blen) return false;
    for (USHORT i = 0; i < alen; ++i)
        if (lower(a[i]) != lower(b[i])) return false;
    return true;
}

Link* find(const ANSI_STRING* name) {
    for (Link& l : g_links)
        if (l.used && same_name(l.name, l.name_length, name->Buffer, name->Length)) return &l;
    return nullptr;
}

NTSTATUS create_link(const char* name, USHORT nlen, const char* target, USHORT tlen) {
    if (nlen >= MAX_NAME || tlen >= MAX_NAME) return X_STATUS_OBJECT_NAME_INVALID;
    ANSI_STRING n = {nlen, nlen, const_cast<char*>(name)};
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    NTSTATUS s = X_STATUS_INSUFFICIENT_RESOURCES;
    if (find(&n)) {
        s = X_STATUS_OBJECT_NAME_COLLISION;
    } else {
        for (Link& l : g_links) {
            if (l.used) continue;
            l.used = true;
            memcpy(l.name, name, nlen);
            l.name_length = nlen;
            memcpy(l.target, target, tlen);
            l.target_length = tlen;
            s = X_STATUS_SUCCESS;
            break;
        }
    }
    xk_lower_irql(old);
    return s;
}

}  // namespace

void xk_io_init() {
    static const char cdrom_link[] = "\\??\\CdRom0:", cdrom[] = "\\Device\\CdRom0";
    create_link(cdrom_link, sizeof cdrom_link - 1, cdrom, sizeof cdrom - 1);
}

// ---- Exports ------------------------------------------------------------------

extern "C" NTSTATUS XBOXAPI IoCreateSymbolicLink(ANSI_STRING* link, ANSI_STRING* device) {
    return create_link(link->Buffer, link->Length, device->Buffer, device->Length);
}
XK_EXPORT(IoCreateSymbolicLink);

extern "C" NTSTATUS XBOXAPI IoDeleteSymbolicLink(ANSI_STRING* link) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    Link* l = find(link);
    if (l) l->used = false;
    xk_lower_irql(old);
    return l ? X_STATUS_SUCCESS : X_STATUS_OBJECT_NAME_NOT_FOUND;
}
XK_EXPORT(IoDeleteSymbolicLink);

extern "C" NTSTATUS XBOXAPI NtOpenSymbolicLinkObject(ULONG* handle, OBJECT_ATTRIBUTES* attributes) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    Link* l = find(attributes->ObjectName);
    SymbolicLink copy;
    if (l) {
        memcpy(copy.buffer, l->target, l->target_length);
        copy.Target.Length = l->target_length;
    }
    xk_lower_irql(old);
    if (!l) return X_STATUS_OBJECT_NAME_NOT_FOUND;
    auto* obj = static_cast<SymbolicLink*>(xk_ob_create(&ObSymbolicLinkObjectType, sizeof(SymbolicLink)));
    if (!obj) return X_STATUS_INSUFFICIENT_RESOURCES;
    memcpy(obj->buffer, copy.buffer, copy.Target.Length);
    obj->Target = {copy.Target.Length, (USHORT)MAX_NAME, obj->buffer};
    return xk_ob_insert(obj, handle);
}
XK_EXPORT(NtOpenSymbolicLinkObject);

extern "C" NTSTATUS XBOXAPI NtQuerySymbolicLinkObject(ULONG handle, ANSI_STRING* target, ULONG* returned_length) {
    void* o;
    NTSTATUS s = xk_ob_reference_handle(handle, &ObSymbolicLinkObjectType, &o);
    if (!XK_NT_SUCCESS(s)) return s;
    auto* link = static_cast<SymbolicLink*>(o);
    USHORT n = link->Target.Length;
    if (returned_length) *returned_length = n;
    if (target->MaximumLength < n) {
        s = X_STATUS_BUFFER_TOO_SMALL;
    } else {
        memcpy(target->Buffer, link->buffer, n);
        target->Length = n;
    }
    xk_ob_dereference(o);
    return s;
}
XK_EXPORT(NtQuerySymbolicLinkObject);

// ---- Files (no file systems yet) ------------------------------------------------
// Until the IDE/ATAPI drivers and FATX/XDVDFS exist, opening a file fails
// as a missing object does; the path is logged (after the drive letter's
// link) so the log shows what a title wanted.

namespace {
void log_open(const char* what, OBJECT_ATTRIBUTES* attributes) {
    char path[MAX_NAME] = {};
    const ANSI_STRING* name = attributes ? attributes->ObjectName : nullptr;
    USHORT n = name ? (name->Length < MAX_NAME - 1 ? name->Length : (USHORT)(MAX_NAME - 1)) : 0;
    if (n) memcpy(path, name->Buffer, n);
    xk_printf("[io] %s %s: no file systems yet\n", what, path);
}
}  // namespace

extern "C" NTSTATUS XBOXAPI NtOpenFile(ULONG* handle, ACCESS_MASK, OBJECT_ATTRIBUTES* attributes, void*, ULONG, ULONG) {
    log_open("NtOpenFile", attributes);
    if (handle) *handle = 0;
    return X_STATUS_OBJECT_PATH_NOT_FOUND;
}
XK_EXPORT(NtOpenFile);

extern "C" NTSTATUS XBOXAPI NtCreateFile(ULONG* handle, ACCESS_MASK, OBJECT_ATTRIBUTES* attributes, void*,
                                         LARGE_INTEGER*, ULONG, ULONG, ULONG, ULONG) {
    log_open("NtCreateFile", attributes);
    if (handle) *handle = 0;
    return X_STATUS_OBJECT_PATH_NOT_FOUND;
}
XK_EXPORT(NtCreateFile);
