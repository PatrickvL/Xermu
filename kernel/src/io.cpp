// SPDX-License-Identifier: GPL-2.0-or-later
//
// I/O manager, first part: symbolic links (drive letters) as object
// manager symbolic-link objects.  Device and file objects, IRPs and the
// file system drivers come with the I/O manager port (nboxkrnl's io/),
// which also validates a link's target when it is created; until then a
// link to a device that does not exist yet has no target object.
//
// Names are OBJECT_STRINGs (counted ANSI strings) and compare without case.
#include "ob.h"

namespace {

constexpr ULONG MAX_NAME = 260;

NTSTATUS create_link(ANSI_STRING* name, ANSI_STRING* target) {
    if (!target->Length || target->Buffer[0] != OB_PATH_DELIMITER) return X_STATUS_INVALID_PARAMETER;
    // The target object, if it exists already.
    void* target_object = nullptr;
    if (!NT_SUCCESS(ObReferenceObjectByName(target, OBJ_CASE_INSENSITIVE, nullptr, nullptr, &target_object)))
        target_object = nullptr;

    OBJECT_ATTRIBUTES attributes;
    InitializeObjectAttributes(&attributes, name, OBJ_PERMANENT | OBJ_CASE_INSENSITIVE, nullptr);
    POBJECT_SYMBOLIC_LINK link;
    NTSTATUS s = ObCreateObject(&ObSymbolicLinkObjectType, &attributes, sizeof(OBJECT_SYMBOLIC_LINK) + target->Length,
                                reinterpret_cast<void**>(&link));
    if (!NT_SUCCESS(s)) {
        if (target_object) ObfDereferenceObject(target_object);
        return s;
    }
    char* buffer = reinterpret_cast<char*>(link + 1);
    memcpy(buffer, target->Buffer, target->Length);
    link->LinkTargetObject = target_object;
    link->LinkTarget = {target->Length, target->Length, buffer};
    HANDLE handle;
    s = ObInsertObject(link, &attributes, 0, &handle);
    if (NT_SUCCESS(s)) NtClose(handle);
    return s;
}

}  // namespace

void xk_io_init() {
    static char cdrom_link[] = "\\??\\CdRom0:", cdrom[] = "\\Device\\CdRom0";
    ANSI_STRING link = {sizeof cdrom_link - 1, sizeof cdrom_link, cdrom_link};
    ANSI_STRING target = {sizeof cdrom - 1, sizeof cdrom, cdrom};
    create_link(&link, &target);
}

// ---- Exports ------------------------------------------------------------------

extern "C" NTSTATUS XBOXAPI IoCreateSymbolicLink(ANSI_STRING* link, ANSI_STRING* device) {
    return create_link(link, device);
}
XK_EXPORT(IoCreateSymbolicLink);

extern "C" NTSTATUS XBOXAPI IoDeleteSymbolicLink(ANSI_STRING* link) {
    OBJECT_ATTRIBUTES attributes;
    InitializeObjectAttributes(&attributes, link, OBJ_CASE_INSENSITIVE, nullptr);
    HANDLE handle;
    NTSTATUS s = ObOpenObjectByName(&attributes, &ObSymbolicLinkObjectType, nullptr, &handle);
    if (!NT_SUCCESS(s)) return s;
    void* object;
    s = ObReferenceObjectByHandle(handle, &ObSymbolicLinkObjectType, &object);
    if (NT_SUCCESS(s)) {
        ObMakeTemporaryObject(object);   // the last close removes it from the name space
        ObfDereferenceObject(object);
    }
    NtClose(handle);
    return s;
}
XK_EXPORT(IoDeleteSymbolicLink);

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
