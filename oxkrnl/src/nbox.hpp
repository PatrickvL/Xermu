// SPDX-License-Identifier: GPL-2.0-or-later
//
// The nboxkrnl-only names that files ported from nboxkrnl (see NOTICE) still
// use.  The NT vocabulary they are written in lives in kernel.h and ke.h.
#pragma once

#include "ke.h"
#include "ex.h"
#include "nt.h"
#include "rtl.h"

#define EXPORTNUM(n)
#define DLLEXPORT

#define INITIALIZE_GLOBAL_KEVENT(Event, Type, State)                    \
    KEVENT Event = {{Type, FALSE, sizeof(KEVENT) / sizeof(LONG), FALSE, \
                     State,                                             \
                     {&Event.Header.WaitListHead, &Event.Header.WaitListHead}}}

#define UNREACHABLE_CODE_REACHED 10
[[noreturn]] inline void KeBugCheckLogEip(ULONG code) {
    xk_panic("bug check %u at %08x", code, (ULONG)__builtin_return_address(0));
}
#define RIP_UNIMPLEMENTED() xk_panic("unimplemented: %s", __func__)

static inline UCHAR bit_scan_forward(ULONG* Index, ULONG Mask) {
    if (Mask == 0) return 0;
    *Index = (ULONG)__builtin_ctz(Mask);
    return 1;
}

#define PRIORITY_BOOST_IO 0

// RIP = unrecoverable kernel error, like nboxkrnl's; we panic.
#define RIP_API_MSG(Msg) xk_panic("RIP %s: %s", __func__, Msg)
#define RIP_API_FMT(Msg, ...) xk_panic("RIP %s: " Msg, __func__, __VA_ARGS__)
