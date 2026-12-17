#pragma once
// ---------------------------------------------------------------------------
// Host fault handling for JIT code (fastmem MMIO, SMC, #DE, #UD).
//
// The decision logic in fault_handler.cpp is platform-neutral: it works on a
// snapshot of the faulting thread's registers (HostRegs).  Thin front ends
// translate the OS's view into that snapshot and back:
//   Windows: a vectored exception handler (EXCEPTION_POINTERS / CONTEXT)
//   POSIX:   sigaction handlers for SIGSEGV/SIGBUS/SIGFPE/SIGILL/SIGTRAP
//            (Linux and macOS x86-64, including Rosetta 2)
// ---------------------------------------------------------------------------

#include <cstdint>

// Forward-declare Executor to avoid circular include.
struct Executor;

namespace fault {

enum class Kind {
    divide_error,         // #DE from a native DIV/IDIV
    illegal_instruction,  // #UD
    general_protection,   // #GP from a guest SSE instruction (a misaligned 16-byte operand)
    access_violation,     // page fault (MMIO, SMC write-protect, …)
    single_step,          // trap after an MMIO instruction run on the bounce buffer
};

struct Info {
    Kind      kind;
    uintptr_t address  = 0;      // faulting data address (access_violation)
    bool      is_write = false;  // access_violation: the access was a write
};

// Host register snapshot, indexed by x86-64 register number
// (RAX=0, RCX=1, RDX=2, RBX=3, RSP=4, RBP=5, RSI=6, RDI=7, R8..R15=8..15).
struct HostRegs {
    uint64_t gpr[16];
    uint64_t rip;
    uint64_t rflags;
};

enum class Result {
    resume,       // registers were updated; continue execution
    not_handled,  // not ours: pass the fault on
    fatal,        // ours but unrecoverable: terminate the process
};

// Decide what to do with a fault that belongs to `exec`.
Result handle(Executor& exec, const Info& info, HostRegs& regs);

// Route faults for `exec` to handle() until detach().  A fault belongs to
// an executor when the faulting instruction is in its code cache or the
// faulting address is in its fastmem window, so several executors can run
// side by side and faults from other threads (e.g. a device thread writing
// a write-protected code page) still find their owner.  The OS hooks are
// installed with the first attach and removed with the last detach.
// attach() returns false if the hooks could not be installed or all
// registry slots are taken.
bool attach(Executor& exec);
void detach(Executor& exec);

} // namespace fault
