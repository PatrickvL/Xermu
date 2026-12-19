// SPDX-License-Identifier: GPL-2.0-or-later
//
// Small executive exports: the interlocked helpers (the Xbox's take no spin
// lock: one processor, interrupts off is enough), the file system cache
// size, port string I/O and the debugger services a retail kernel answers
// without a debugger, and the refurbishment record.
#include "ke.h"
#include "nt.h"
#include "io/io.hpp"

extern "C" {

// Addend += Increment, returning the old value.
LARGE_INTEGER XBOXAPI ExInterlockedAddLargeInteger(LARGE_INTEGER* addend, LARGE_INTEGER increment, void* /*lock*/) {
    ULONG flags = xk_save_flags_cli();
    LARGE_INTEGER old = *addend;
    addend->QuadPart += increment.QuadPart;
    xk_restore_flags(flags);
    return old;
}
XK_EXPORT(ExInterlockedAddLargeInteger);

VOID FASTCALL ExInterlockedAddLargeStatistic(LARGE_INTEGER* addend, ULONG increment) {
    ULONG flags = xk_save_flags_cli();
    addend->QuadPart += increment;
    xk_restore_flags(flags);
}
XK_EXPORT(ExInterlockedAddLargeStatistic);

// *Destination = *Exchange if it equals *Comparand; returns the old value.
LONGLONG FASTCALL ExInterlockedCompareExchange64(LONGLONG* destination, LONGLONG* exchange, LONGLONG* comparand) {
    ULONG flags = xk_save_flags_cli();
    const LONGLONG old = *destination;
    if (old == *comparand) *destination = *exchange;
    xk_restore_flags(flags);
    return old;
}
XK_EXPORT(ExInterlockedCompareExchange64);

// The list's old first (last) entry, null if it was empty.
LIST_ENTRY* FASTCALL ExfInterlockedInsertHeadList(LIST_ENTRY* head, LIST_ENTRY* entry) {
    ULONG flags = xk_save_flags_cli();
    LIST_ENTRY* old = head->Flink == head ? nullptr : head->Flink;
    list_insert_head(head, entry);
    xk_restore_flags(flags);
    return old;
}
XK_EXPORT(ExfInterlockedInsertHeadList);

LIST_ENTRY* FASTCALL ExfInterlockedInsertTailList(LIST_ENTRY* head, LIST_ENTRY* entry) {
    ULONG flags = xk_save_flags_cli();
    LIST_ENTRY* old = head->Blink == head ? nullptr : head->Blink;
    list_insert_tail(head, entry);
    xk_restore_flags(flags);
    return old;
}
XK_EXPORT(ExfInterlockedInsertTailList);

LIST_ENTRY* FASTCALL ExfInterlockedRemoveHeadList(LIST_ENTRY* head) {
    ULONG flags = xk_save_flags_cli();
    LIST_ENTRY* e = list_empty(head) ? nullptr : list_remove_head(head);
    xk_restore_flags(flags);
    return e;
}
XK_EXPORT(ExfInterlockedRemoveHeadList);

// The file system cache's size in pages (XSetFileCacheSize /
// XGetFileCacheSize): recorded and reported; FATX and XDVDFS here keep no
// page cache of their size, so it changes nothing else.  16 pages at boot,
// the original kernel's default.
static ULONG g_fsc_pages = 16;
NTSTATUS XBOXAPI FscSetCacheSize(ULONG pages) {
    g_fsc_pages = pages;
    return X_STATUS_SUCCESS;
}
XK_EXPORT(FscSetCacheSize);

ULONG XBOXAPI FscGetCacheSize() { return g_fsc_pages; }
XK_EXPORT(FscGetCacheSize);

VOID XBOXAPI FscInvalidateIdleBlocks() {}
XK_EXPORT(FscInvalidateIdleBlocks);

// Port string I/O.
VOID XBOXAPI READ_PORT_BUFFER_UCHAR(PUCHAR port, PUCHAR buffer, ULONG count) {
    __asm__ volatile("rep insb" : "+D"(buffer), "+c"(count) : "d"((USHORT)(ULONG)port) : "memory");
}
XK_EXPORT(READ_PORT_BUFFER_UCHAR);
VOID XBOXAPI READ_PORT_BUFFER_USHORT(USHORT* port, USHORT* buffer, ULONG count) {
    __asm__ volatile("rep insw" : "+D"(buffer), "+c"(count) : "d"((USHORT)(ULONG)port) : "memory");
}
XK_EXPORT(READ_PORT_BUFFER_USHORT);
VOID XBOXAPI READ_PORT_BUFFER_ULONG(PULONG port, PULONG buffer, ULONG count) {
    __asm__ volatile("rep insl" : "+D"(buffer), "+c"(count) : "d"((USHORT)(ULONG)port) : "memory");
}
XK_EXPORT(READ_PORT_BUFFER_ULONG);
VOID XBOXAPI WRITE_PORT_BUFFER_UCHAR(PUCHAR port, PUCHAR buffer, ULONG count) {
    __asm__ volatile("rep outsb" : "+S"(buffer), "+c"(count) : "d"((USHORT)(ULONG)port) : "memory");
}
XK_EXPORT(WRITE_PORT_BUFFER_UCHAR);
VOID XBOXAPI WRITE_PORT_BUFFER_USHORT(USHORT* port, USHORT* buffer, ULONG count) {
    __asm__ volatile("rep outsw" : "+S"(buffer), "+c"(count) : "d"((USHORT)(ULONG)port) : "memory");
}
XK_EXPORT(WRITE_PORT_BUFFER_USHORT);
VOID XBOXAPI WRITE_PORT_BUFFER_ULONG(PULONG port, PULONG buffer, ULONG count) {
    __asm__ volatile("rep outsl" : "+S"(buffer), "+c"(count) : "d"((USHORT)(ULONG)port) : "memory");
}
XK_EXPORT(WRITE_PORT_BUFFER_ULONG);

// No debugger: a prompt reads nothing, symbol loads are ignored.
ULONG XBOXAPI DbgPrompt(const char* /*prompt*/, char* response, ULONG maximum) {
    if (response && maximum) response[0] = 0;
    return 0;
}
XK_EXPORT(DbgPrompt);

NTSTATUS XBOXAPI DbgLoadImageSymbols(void*, void*, ULONG) { return X_STATUS_SUCCESS; }
XK_EXPORT(DbgLoadImageSymbols);

VOID XBOXAPI DbgUnLoadImageSymbols(void*, void*, ULONG) {}
XK_EXPORT(DbgUnLoadImageSymbols);

// The refurbishment record (XBOX_REFURB_INFO: signature 'RFRB', power cycle
// count, first set time; 16 bytes) at the start of sector 3 of the raw disk.
// As measured on the retail kernel under LLE: any other length is
// STATUS_INVALID_PARAMETER with the buffer untouched; a read of a sector
// without the signature returns zeros.  A write puts the record in a sector
// otherwise zero.
NTSTATUS XBOXAPI NtWriteFile(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID, PIO_STATUS_BLOCK, PVOID, ULONG, PLARGE_INTEGER);
NTSTATUS XBOXAPI ExReadWriteRefurbInfo(PVOID buffer, ULONG length, BOOLEAN write) {
    constexpr ULONG RECORD = 16, SECTOR = 512, SIGNATURE = 0x52465242;   // 'RFRB'
    if (length != RECORD) return X_STATUS_INVALID_PARAMETER;
    static const char path[] = "\\Device\\Harddisk0\\Partition0";
    ANSI_STRING name = {sizeof path - 1, sizeof path, const_cast<char*>(path)};
    OBJECT_ATTRIBUTES attr;
    InitializeObjectAttributes(&attr, &name, OBJ_CASE_INSENSITIVE, nullptr);
    constexpr ACCESS_MASK GENERIC_READ_ = 0x80000000u, GENERIC_WRITE_ = 0x40000000u, SYNCHRONIZE_ = 0x00100000u;
    constexpr ULONG FILE_SHARE_READ_ = 1, FILE_SHARE_WRITE_ = 2, FILE_SYNCHRONOUS_IO_ALERT_ = 0x10;
    HANDLE h = nullptr;
    IO_STATUS_BLOCK iosb = {};
    NTSTATUS s = NtOpenFile(&h, GENERIC_READ_ | (write ? GENERIC_WRITE_ : 0) | SYNCHRONIZE_, &attr, &iosb,
                            FILE_SHARE_READ_ | FILE_SHARE_WRITE_, FILE_SYNCHRONOUS_IO_ALERT_);
    if (!XK_NT_SUCCESS(s)) return s;
    UCHAR sector[SECTOR] = {};
    LARGE_INTEGER at;
    at.QuadPart = 3 * SECTOR;
    if (write) {
        memcpy(sector, buffer, RECORD);
        s = NtWriteFile(h, nullptr, nullptr, nullptr, &iosb, sector, SECTOR, &at);
    } else {
        s = NtReadFile(h, nullptr, nullptr, nullptr, &iosb, sector, SECTOR, &at);
        if (XK_NT_SUCCESS(s)) {
            ULONG signature;
            memcpy(&signature, sector, 4);
            if (signature == SIGNATURE) memcpy(buffer, sector, RECORD);
            else memset(buffer, 0, RECORD);
        }
    }
    NtClose(h);
    return s;
}
XK_EXPORT(ExReadWriteRefurbInfo);

}  // extern "C"
