#pragma once
// ---------------------------------------------------------------------------
// Host fault handling for JIT code (fastmem MMIO, SMC, #DE, #UD).
//
// The decision logic in fault_handler.cpp is platform-neutral: it works on a
// snapshot of the faulting thread's registers (HostRegs).  Thin front ends
// translate the OS's view into that snapshot and back:
//   Windows: a vectored exception handler (EXCEPTION_POINTERS / CONTEXT)
//   Linux:   sigaction handlers for SIGSEGV/SIGBUS/SIGFPE/SIGILL (ucontext_t)
// ---------------------------------------------------------------------------

#include <cstdint>

// Forward-declare Executor to avoid circular include.
struct Executor;

// Global pointer set by Executor::init(), cleared by destroy().
// The OS fault hooks are process-global, so only one Executor can be active
// at a time.
inline Executor* g_active_executor = nullptr;

namespace fault {

enum class Kind {
    divide_error,         // #DE from a native DIV/IDIV
    illegal_instruction,  // #UD
    access_violation,     // page fault (MMIO, SMC write-protect, …)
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

// Decide what to do with a fault raised while `exec` is active.
Result handle(Executor& exec, const Info& info, HostRegs& regs);

// Install / remove the OS hooks that route faults to handle().
bool install();
void uninstall();

} // namespace fault
