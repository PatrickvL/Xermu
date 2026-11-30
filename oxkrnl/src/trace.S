// SPDX-License-Identifier: GPL-2.0-or-later
//
// Export call trace (XK_BOOT_TRACE), see trace.cpp.
//
// A traced thunk points at a trampoline "pushl $ordinal; jmp xk_trace_entry",
// so on entry the stack holds [ordinal][return address][arguments].
// xk_trace_call logs the call, may replace the return address with
// xk_trace_return, and returns the real function; the ordinal's slot
// becomes that address and RET jumps to it with ECX/EDX/EAX as the caller
// left them (fastcall arguments).

    .text
    .globl _xk_trace_entry
    .p2align 4
_xk_trace_entry:
    pushl %ecx
    pushl %edx
    pushl %eax
    leal 12(%esp), %eax             // -> [ordinal][return address][arguments]
    pushl %ecx                      // fastcall argument 1
    pushl %edx                      // fastcall argument 2
    pushl %eax
    call _xk_trace_call             // cdecl (frame, edx, ecx) -> target
    addl $12, %esp
    movl %eax, 12(%esp)
    popl %eax
    popl %edx
    popl %ecx
    ret

// Where a traced call returns: log EDX:EAX, then return to the caller's
// saved address.
    .globl _xk_trace_return
    .p2align 4
_xk_trace_return:
    pushl $0                        // becomes the caller's return address
    pushl %eax
    pushl %edx
    pushl %ecx
    leal 16(%esp), %ecx             // the caller's ESP after the call
    pushl %ecx
    pushl %edx
    pushl %eax
    call _xk_trace_ret              // cdecl (eax, edx, esp) -> return address
    addl $12, %esp
    movl %eax, 12(%esp)
    popl %ecx
    popl %edx
    popl %eax
    ret
