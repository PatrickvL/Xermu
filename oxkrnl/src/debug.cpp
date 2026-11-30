// SPDX-License-Identifier: GPL-2.0-or-later
//
// Debug output, DbgPrint, bug checks and the stubs' logger.
//
// Output goes to the first of:
//   1. a 16550 UART at COM1 (0x3F8): the LPC SuperIO serial port of debug
//      kits and of LPC debug/mod boards on a real console; Xermu emulates it;
//   2. the Bochs/QEMU debug port 0xE9, if reading it returns 0xE9;
//   3. nowhere (a retail console has neither).
#include "kernel.h"

namespace {

constexpr USHORT COM1 = 0x3F8;
enum { UART_THR = 0, UART_IER = 1, UART_FCR = 2, UART_LCR = 3, UART_MCR = 4, UART_LSR = 5, UART_SCR = 7 };
constexpr UCHAR LSR_THRE = 0x20;
constexpr USHORT DEBUG_PORT_E9 = 0xE9;

enum class Channel { None, Uart, PortE9 };
Channel g_channel = Channel::None;

bool uart_present() {
    // The scratch register holds what was written; a missing device reads
    // back 0xFF.
    outb(COM1 + UART_SCR, 0x5A);
    if (inb(COM1 + UART_SCR) != 0x5A) return false;
    outb(COM1 + UART_SCR, 0xA5);
    return inb(COM1 + UART_SCR) == 0xA5;
}

void raw_putc(char c) {
    switch (g_channel) {
    case Channel::Uart:
        for (int spin = 0; spin < 100000 && !(inb(COM1 + UART_LSR) & LSR_THRE); ++spin) {}
        outb(COM1 + UART_THR, (UCHAR)c);
        break;
    case Channel::PortE9:
        outb(DEBUG_PORT_E9, (UCHAR)c);
        break;
    case Channel::None:
        break;
    }
}

}  // namespace

void xk_debug_init() {
    if (uart_present()) {
        outb(COM1 + UART_IER, 0x00);   // no interrupts
        outb(COM1 + UART_LCR, 0x80);   // DLAB: divisor 1 = 115200 baud
        outb(COM1 + 0, 0x01);
        outb(COM1 + 1, 0x00);
        outb(COM1 + UART_LCR, 0x03);   // 8N1
        outb(COM1 + UART_FCR, 0x07);   // FIFOs on, cleared
        outb(COM1 + UART_MCR, 0x03);   // DTR, RTS
        g_channel = Channel::Uart;
    } else if (inb(DEBUG_PORT_E9) == 0xE9) {
        g_channel = Channel::PortE9;
    }
}

const char* xk_debug_channel() {
    switch (g_channel) {
    case Channel::Uart: return "COM1 (0x3F8)";
    case Channel::PortE9: return "port 0xE9";
    default: return "none";
    }
}

void xk_puts(const char* s) {
    ULONG flags = xk_save_flags_cli();
    for (; *s; ++s) {
        if (*s == '\n' && g_channel == Channel::Uart) raw_putc('\r');
        raw_putc(*s);
    }
    xk_restore_flags(flags);
}

static void vprint(const char* fmt, va_list ap) {
    char buf[512];
    xk_vsnprintf(buf, sizeof buf, fmt, ap);
    xk_puts(buf);
}

void xk_printf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprint(fmt, ap);
    va_end(ap);
}

void xk_halt_forever() {
    for (;;) {
        xk_cli();
        xk_hlt();
    }
}

void xk_panic(const char* fmt, ...) {
    xk_cli();
    xk_puts("\n*** xboxkrnl panic: ");
    va_list ap;
    va_start(ap, fmt);
    vprint(fmt, ap);
    va_end(ap);
    xk_puts("\n");
    xk_halt_forever();
}

// ---- Export names -----------------------------------------------------------

namespace {
struct NameEntry {
    USHORT ordinal;
    const char* name;
};
const NameEntry g_names[] = {
#define XK_FUNC(ord, name, conv, bytes, ret) {ord, #name},
#define XK_DATA(ord, name) {ord, #name},
#include <xboxkrnl/exports.inc>
#undef XK_FUNC
#undef XK_DATA
};
}  // namespace

const char* xk_export_name(unsigned ordinal) {
    for (const NameEntry& e : g_names)
        if (e.ordinal == ordinal) return e.name;
    return "?";
}

// Called by every generated stub (exports_stubs.S) with its ordinal.
extern "C" LONG XKCDECL xk_unimplemented(ULONG ordinal, ULONG return_address) {
    xk_printf("xboxkrnl: unimplemented %u %s (called from %08x)\n", ordinal, xk_export_name(ordinal),
              return_address);
    return (LONG)X_STATUS_NOT_IMPLEMENTED;
}

// ---- Exports ------------------------------------------------------------------

extern "C" ULONG XKCDECL DbgPrint(const char* format, ...) {
    va_list ap;
    va_start(ap, format);
    vprint(format, ap);
    va_end(ap);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(DbgPrint);

extern "C" VOID XBOXAPI KeBugCheckEx(ULONG code, ULONG_PTR p1, ULONG_PTR p2, ULONG_PTR p3, ULONG_PTR p4) {
    xk_panic("KeBugCheckEx(0x%08x, 0x%08x, 0x%08x, 0x%08x, 0x%08x)", code, p1, p2, p3, p4);
}
XK_EXPORT(KeBugCheckEx);

extern "C" VOID XBOXAPI KeBugCheck(ULONG code) { KeBugCheckEx(code, 0, 0, 0, 0); }
XK_EXPORT(KeBugCheck);

extern "C" BOOLEAN KdDebuggerEnabled = 0;
XK_EXPORT_DATA(KdDebuggerEnabled);
extern "C" BOOLEAN KdDebuggerNotPresent = 1;
XK_EXPORT_DATA(KdDebuggerNotPresent);
