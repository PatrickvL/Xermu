// SPDX-License-Identifier: GPL-2.0-or-later
//
// Small executive exports: the interlocked helpers (the Xbox's take no spin
// lock: one processor, interrupts off is enough), the file system cache
// size, port string I/O and the debugger services a retail kernel answers
// without a debugger.
#include "ke.h"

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

}  // extern "C"
