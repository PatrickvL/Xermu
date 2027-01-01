# GDB stub (plan)

A sketch for the next task; nothing here is built. Roadmap 2.4 lists it
("A GDB remote stub; breakpoints by invalidating JIT traces").

## Goal

`gdb` (or LLDB, IDA, Ghidra) attaches over TCP with
`target remote :PORT` to a running guest: registers, memory, breakpoints,
watchpoints, single step, continue, interrupt (Ctrl-C). Off by default,
on with a command-line option (`--gdb PORT`, later a setting); it listens
on localhost only. It changes no guest timing: while the guest is stopped,
device time stops with it (as in any host stall, see
[cpu-jit.md](cpu-jit.md#214-guest-time)).

## Parts

- **Transport** (`src/tools/gdb_stub.hpp`, host side, no machine code):
  one TCP socket, the remote serial protocol's `$packet#cs` framing with
  `+`/`-` acks, `QStartNoAckMode`, and the 0x03 interrupt byte. A thread
  reads the socket and queues packets; the emulation thread serves them,
  so guest state is only touched where it already is between traces.
- **Target description**: `qXfer:features:read` with i386 registers
  (EAX-EDI, EIP, EFLAGS, segment selectors, x87 ST0-7 with FCW/FSW...,
  XMM0-7, MXCSR). `g`/`G`, `p`/`P` read and write `ctx.gp`, `ctx.eip`,
  flags and segments; FPU and SSE through `save_fpu_state` /
  `load_fpu_state`.
- **Memory**: `m`/`M`/`X` on guest virtual addresses through the page walk
  (`read_guest_block` / `write_guest_block`); a write into a code page goes
  through the existing SMC path, so stale traces are dropped. MMIO
  addresses are refused (a debugger read must not have device side
  effects).
- **Breakpoints** (`Z0`/`z0`): the Executor's hooks (`add_hook`, which
  ends traces before a hooked EIP and drops translated code) with a stop
  action instead of a log. Resuming from a breakpoint uses `hook_bypass_`,
  as `tools/guest_debug.hpp` does. No guest `INT3` patching, so code
  checksums stay intact.
- **Watchpoints** (`Z2`): the Executor's write watches (page protection,
  16 pages). Reads (`Z3`/`Z4`) are not planned first.
- **Single step** (`s`, `vCont;s`): the one-instruction trace path the
  guest trap flag already uses (`BOUNDARY_TF`), set by the stub and
  invisible to the guest (the guest's own TF stays in `ctx.guest_tf`).
- **Stop and continue**: `?`, `c`, `vCont;c`, Ctrl-C through
  `request_exit()`; the run loop parks in the stub until the next
  continue. Stop replies `T05` with the thread id.
- **Threads** (later): under HLE, `qfThreadInfo`/`Hg` list the HLE's
  kernel threads from `sys.threads`; under guest kernels, one thread (the
  CPU).

## Open points

- Which thread runs the stub's loop when the frontend owns the emulation
  thread (pause state versus a debugger stop).
- Hooks drop all translated code; many breakpoints in a hot loop make the
  guest slow. Fine for a debugger; measure before tuning.
- The online-safe gate: a debugger attached changes nothing guest-visible,
  but it should still refuse to attach while networked play is on.
