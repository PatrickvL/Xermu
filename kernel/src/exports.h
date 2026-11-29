// SPDX-License-Identifier: GPL-2.0-or-later
//
// Exporting kernel functions and variables.
//
// After defining an export, mark it:
//
//     extern "C" ULONGLONG XBOXAPI KeQueryPerformanceCounter() { ... }
//     XK_EXPORT(KeQueryPerformanceCounter);
//
//     extern "C" volatile ULONG KeTickCount = 0;
//     XK_EXPORT_DATA(KeTickCount);
//
// The build scans the sources for these markers: a marked name is exported
// at its ordinal from include/xboxkrnl/exports.inc, every other ordinal
// gets a stub that logs and returns X_STATUS_NOT_IMPLEMENTED (or 0).
// XK_EXPORT also checks at compile time that the definition's calling
// convention and argument size match the table, so a title calling through
// its thunk finds the stack the way it left it.
#pragma once

#include <xboxkrnl/types.h>

namespace xk_abi {

enum Conv { STD, FAST, CDECL };

struct Abi {
    Conv conv;
    unsigned bytes;
};

template <class T> constexpr unsigned slot() { return (sizeof(T) + 3) & ~3u; }

template <class R, class... A> constexpr Abi of(R(__stdcall*)(A...)) {
    return {STD, (0u + ... + slot<A>())};
}
template <class R, class... A> constexpr Abi of(R(__cdecl*)(A...)) {
    return {CDECL, (0u + ... + slot<A>())};
}
template <class R, class... A> constexpr Abi of(R(__cdecl*)(A..., ...)) {
    return {CDECL, (0u + ... + slot<A>())};
}
template <class R, class... A> constexpr Abi of(R(__fastcall*)(A...)) {
    // The first two arguments of up to 32 bits go in ECX and EDX.
    unsigned regs = 0, stack = 0;
    ((sizeof(A) <= 4 && regs < 2 ? (void)++regs : (void)(stack += slot<A>())), ...);
    return {FAST, stack};
}

constexpr bool same(Abi a, Abi b) { return a.conv == b.conv && a.bytes == b.bytes; }

}  // namespace xk_abi

#define XK_FUNC(ord, name, conv, bytes, ret) \
    inline constexpr xk_abi::Abi xk_abi_##name = {xk_abi::conv, bytes}; \
    inline constexpr unsigned xk_ord_##name = ord;
#define XK_DATA(ord, name) inline constexpr unsigned xk_ord_##name = ord;
#include <xboxkrnl/exports.inc>
#undef XK_FUNC
#undef XK_DATA

#define XK_EXPORT(name) \
    static_assert(xk_abi::same(xk_abi::of(&name), xk_abi_##name), \
                  #name ": calling convention or argument size differs from exports.inc")
#define XK_EXPORT_DATA(name) static_assert(xk_ord_##name > 0, #name " is not a data export")

// Name of an ordinal, for logs ("?" if unknown).
const char* xk_export_name(unsigned ordinal);
