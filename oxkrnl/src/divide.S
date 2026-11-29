// SPDX-License-Identifier: GPL-2.0-or-later
//
// The MSVC 64-bit division helpers clang's i686-pc-windows-msvc target calls:
//   _alldiv, _aulldiv, _allrem, _aullrem (LONGLONG a, LONGLONG b)
// Arguments on the stack, the callee pops them (16 bytes), the result in
// EDX:EAX.  Each forwards to xk_divmod64(a, b, mode) in rt.cpp (cdecl).

    .text

.macro DIVIDE name, mode
    .globl \name
\name:
    pushl $\mode
    pushl 20(%esp)          // b high
    pushl 20(%esp)          // b low
    pushl 20(%esp)          // a high
    pushl 20(%esp)          // a low
    call _xk_divmod64
    addl $20, %esp
    ret $16
.endm

    DIVIDE __aulldiv, 0
    DIVIDE __alldiv, 1
    DIVIDE __aullrem, 2
    DIVIDE __allrem, 3
