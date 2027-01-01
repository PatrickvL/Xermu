# CPU core and JIT

The design of Xermu's x86-32 CPU core (`src/cpu/`). Guest timing is in
[§2.14](#214-guest-time); the Xbox machine around the core is in
[xbox-machine.md](xbox-machine.md); using the core as a library is in
[cpu-library.md](cpu-library.md).

## 1. Project Goal

Build a **JIT-based x86-32 CPU emulator** targeting Pentium III class CPUs (IA-32,
SSE1 + MMX). The host is also x86-64, so guest instructions can execute almost
natively — only privileged and memory-sensitive instructions need rewriting.
This is the "guided executor" model: host registers *are* guest registers, with
surgical interception points.

The executor provides a **sandbox** for ring-0 guest code: all privileges
(CR writes, LGDT, CLI/STI, IN/OUT) are emulated in userspace. Guest code cannot
escape the fastmem window or affect real host hardware.

---

## 2. Architecture Overview

```
Guest EIP
    │
    ▼
┌────────────────┐
│  TraceBuilder   │  Zydis decode → flag liveness → classify → emit
│  (trace_builder │  most instructions copied verbatim; memory, privileged
│   .cpp)         │  and control-flow instructions rewritten
└────────┬───────┘
         │ emits into (emitter.hpp, typed encoder x64.hpp)
         ▼
┌────────────────┐
│   CodeCache     │  RWX slab + MMIO helper page + per-site thunks
└────────┬───────┘
         │ dispatched by
         ▼
┌────────────────┐
│ dispatch_trace  │  trampoline: load guest regs/FPU, CALL trace, save back,
│                 │  CLD (gcc: inline asm in executor.cpp, MSVC: .asm)
└────────┬───────┘
         │ orchestrated by
         ▼
┌────────────────┐     ┌──────────────────┐
│  Executor       │────▶│ fault handler     │ VEH (Windows) / sigaction (Linux)
│  run loop       │     │ fault_handler.cpp │ MMIO patching, SMC, #DE, #UD
└────────┬───────┘     └──────────────────┘
         │ wrapped by
         ▼
  xermu::Cpu (include/xermu/cpu.hpp)  ·  lib86cpu shim (include/lib86cpu-compat)
```

### 2.1 Core Principle: State Identity

Since guest ISA ≈ host ISA:

| Guest         | Host                                              |
|---------------|---------------------------------------------------|
| EAX–EDI       | Live in host EAX–EDI during trace execution       |
| ESP           | NOT in host RSP — lives in `ctx->gp[GP_ESP]`     |
| EIP           | Implicit (host instruction pointer within trace)  |
| EFLAGS        | Host RFLAGS (DF cleared around every call into C) |
| FPU / SSE     | Host FPU/SSE: x87 switched per run(), MXCSR and XMM0-7 per dispatch, XMM0-7 spilled around calls into C |
| CR0/CR3/CR4   | Emulated fields in `GuestContext`                 |
| GDT/IDT       | Emulated fields in `GuestContext`                 |
| IF            | Virtual (`ctx->virtual_if` bool)                  |

### 2.2 Host Register Use

| Register | Purpose                                                        |
|----------|----------------------------------------------------------------|
| R12      | `fastmem_base` — host pointer to guest PA 0                    |
| R13      | `GuestContext*`                                                |
| R14      | effective-address scratch; holds the guest address, then the   |
|          | offset from R12 that an access uses                            |
| R15      | parks guest RAX while the flags are saved with LAHF/SETO, or   |
|          | guest RCX in the flag-free TLB lookup; immediate for per-site  |
|          | write thunks                                                   |
| R8       | guest ESP when an instruction names ESP as a register operand  |
| R9–R11   | scratch for the inline TLB lookup and the link-budget check    |

Traces run with RSP ≡ 0 (mod 16), so every call into C is aligned.  The C ABI
needs DF = 0: the trampoline clears it on exit and `emit_call_abs` saves the
flags, clears DF and restores them around each helper call.

### 2.3 Memory Access

Every rewritten memory instruction follows the same pattern:

```
LEA R14D, [guest EA]           ; emit_ea_to_r14
emit_guest_access(...)         ; translate / resolve (below)
OP  reg, [R12 + R14]           ; the guest instruction, rewritten
emit_guest_access_done(...)    ; write-back where needed
```

`emit_guest_access` depends on two per-machine settings:

**Paging (CR0.PG = 1).**  The soft TLB (65536 direct-mapped entries of VPN
tag and PA − VA, addressed from R13) is looked up inline (R9–R11 scratch): a
hit is an index, a tag compare against the VPN of the access's *last* byte
and one ADD, with no taken branch.  Everything else is cold code after the
trace's last exit: a miss calls `translate_va_jit`, which walks the tables,
sets A/D bits, fills the TLB or raises #PF.  Separate read and write TLBs
mean a store after a load still walks once to set the dirty bit.  Since the
tag is compared with the last byte's page, a multi-byte access that crosses a
page boundary misses too, and its cold stub sends it to `mem_access_split`,
which translates both pages; if the physical pages are not contiguous the
access runs against a bounce buffer (gathered first for reads; for stores a
cold copy of the instruction plus `mem_commit` scatters it back).  Where the
guest flags are live and the host has BMI2, the lookup does not touch them
(SHRX, MOVZX, NOT/LEA and JRCXZ, guest RCX parked in R15): parking them with
LAHF/SAHF chains every access to the one before and costs about twice the
lookup.

**Paged fastmem** (default; `XERMU_PAGED_FASTMEM=0` turns it off; guest kernels, fastmem mode,
POSIX hosts with 4 KB pages).  Traces built with paging on skip the lookup:
R12 holds the base of a second 4 GB window over the same RAM backing
(`Executor::vwin_`, `GuestContext::jit_base`) and `[R12 + VA]` is the
access.  The window starts empty, so the host MMU acts as the TLB and a host
fault is the miss: `vwin_fault_in` walks the tables with `translate_va_jit`
(the same A/D bits, #PF error code and CR2 as the TLB path; a page fault
leaves the trace at the instruction), then maps that 4 KB page.  A page maps
read only until a write walk has set D, and stays read only while the PA
window protects its RAM page (code pages, host caches' write watches):
`protect_views` changes every VA alias of the page with it, so a store
through any alias reaches the SMC and watch paths by PA.  INVLPG unmaps the
page; CR3 and CR0 loads unmap all, as they flush the soft TLB.  Nothing
else does: a page stays mapped while the soft TLB drops and refills its
entry (direct-mapped by the VPN's low 16 bits, so a game at 0x00010000 and
the kernel at 0x80010000 take turns in one entry), as a hardware TLB may
keep an entry until INVLPG.  The window then walks a page again later than
the TLB path would, which only a guest that clears A/D bits without INVLPG
could see.  A page whose
PA is not RAM (MMIO, flash) is never mapped: its first fault patches the
site to a thunk that sets R12 back to the PA window and makes the access as a
trace without paged fastmem does (lookup, resolve, page-straddle path).  An
access that runs into the next page needs no split path: each page faults
in on its own, the first one first.

**Memory mode** (`Executor::memory_mode`, `xermu::MemoryMode`):

* `fastmem` — a 4 GB host window covers the guest physical address space.
  RAM (and, for an Xbox, its mirror at 0x0C000000) is mapped there; the rest is
  inaccessible.  RAM accesses are the single `[R12 + R14]` instruction.  An
  MMIO access faults; the fault handler decodes the instruction and patches
  the site: MOV-type loads and stores into a call to a pre-generated helper
  (MOVZX/MOVSX and stores of immediates via small per-site thunks), other
  forms — padded to 5 bytes when emitted — into a jump to a per-site thunk
  that resolves the address like handler mode (below) and runs a copy of the
  instruction.  Forms that cannot be patched are emulated in the handler
  (ALU, TEST, shifts by 1, ...) or single-stepped with the trap flag against
  the bounce buffer.  When the thunk slab runs out, accesses are emulated and
  all translations are dropped at the next trace boundary.
* `handlers` — guest RAM is a plain allocation.  An inline compare decides
  whether `[pa, pa + size)` is RAM; if not, `mem_resolve` reads the device into
  a per-CPU bounce buffer (if the instruction reads) and points R14 at it, the
  unchanged instruction runs against the buffer, and `mem_commit` writes it
  back (if it writes).  No host address-space tricks; no MMIO faults.

The inline checks save the guest flags with LAHF/SETO (much cheaper than
PUSHFQ/POPFQ) and skip that where the flag-liveness analysis shows the flags
are dead.  Liveness is conservative: all flags are live at a trace exit, and
shifts/rotates by CL do not count as writing flags.

**The window** (`platform::alloc_window`) is described by `WindowRange`s
(views of the RAM object, or zero-filled memory) and built three ways: Windows
10 1803+ placeholders (`VirtualAlloc2`/`MapViewOfFile3`); older Windows (or
when placeholders are refused, e.g. Wine) by mapping at fixed addresses inside
a reserved-and-released range; POSIX with `memfd` + `mmap(MAP_FIXED)`.  If no
4 GB range is available the executor falls back to `handlers`.

### 2.4 Instruction Dispatch Table (`insn_dispatch.hpp`)

All instruction classification is driven by a **two-level O(1) dispatch table**:

- **Level 1**: `uint8_t MNEMONIC_CLASS[ZYDIS_MNEMONIC_MAX_VALUE+1]` — maps every
  Zydis mnemonic enum to a compact `InsnClassId` (24 classes). Initialized once
  by `init_mnemonic_table()` at startup. Cost: ~1.8 KB, single array lookup.

- **Level 2**: `InsnClass INSN_CLASS_TABLE[IC_MAX]` — maps `InsnClassId` to an
  `{EmitHandler, InsnClassFlags}` pair. `InsnClassFlags` encode properties:
  - `ICF_HAS_DISPATCH` — the handler emits a fastmem op (may need slow-path CALL if bitmap-set)
  - `ICF_CLEAN_COPY` — verbatim copy or re-encode, no memory access
  - `ICF_TERMINATOR` — trace exit (branch/call/ret)
  - `ICF_PRIVILEGED` — privileged instruction (trap/UD2)

Class IDs and their handlers:

| InsnClassId   | Mnemonics                                | Handler                |
|---------------|------------------------------------------|------------------------|
| IC_CLEAN      | (no mem operand fallback via ALU)        | `emit_handler_clean`   |
| IC_LEA        | LEA                                      | `emit_handler_lea`     |
| IC_MOV_MEM    | MOV                                      | `emit_handler_mov_mem` |
| IC_ALU_MEM    | ADD/SUB/AND/OR/XOR/CMP/ADC/SBB/INC/DEC/NEG/NOT/SHL/SHR/SAR/ROL/ROR/RCL/RCR | `emit_handler_alu_mem` |
| IC_TEST_MEM   | TEST                                     | `emit_handler_test_mem`|
| IC_PUSH       | PUSH reg                                 | `emit_handler_push`    |
| IC_PUSH_IMM   | PUSH imm8/imm32                          | `emit_handler_push`    |
| IC_POP        | POP                                      | `emit_handler_pop`     |
| IC_LEAVE      | LEAVE                                    | `emit_handler_leave`   |
| IC_MOVZX_MEM  | MOVZX                                    | `emit_handler_movzx_mem` |
| IC_MOVSX_MEM  | MOVSX                                    | `emit_handler_movsx_mem` |
| IC_FPU_MEM    | FLD/FST/FISTP/FADD/FSUB/FMUL/FDIV/FCOM/FLDCW/... (29 x87 mnemonics) | `emit_handler_fpu_mem` |
| IC_SSE_MEM    | MOVAPS/ADDPS/MULPS/XORPS/SHUFPS/... (43 SSE1 + 37 MMX; SSE2 gated) | `emit_handler_fpu_mem` (shared) |
| IC_PUSHFD     | PUSHFD                                   | `emit_handler_pushfd`  |
| IC_POPFD      | POPFD                                    | `emit_handler_popfd`   |
| IC_STRING     | MOVSB/W/D, STOSB/W/D, LODSB/W/D, CMPSB/W/D, SCASB/W/D (15 mnemonics) | `emit_handler_string` |
| IC_ENTER      | ENTER                                    | `emit_handler_enter`   |
| IC_XLATB      | XLAT                                     | `emit_handler_xlatb`   |
| IC_FLAGMEM    | SETcc/CMOVcc [mem]                       | `emit_handler_flagmem` |
| IC_PUSHAD     | PUSHAD                                   | `emit_handler_pushad`  |
| IC_POPAD      | POPAD                                    | `emit_handler_popad`   |
| IC_TERMINATOR | JMP/CALL/RET/Jcc/LOOP/LOOPE/LOOPNE/IRETD | (inline in build loop) |
| IC_PRIVILEGED | HLT/LGDT/CLI/STI/IN/OUT/RDMSR/WRMSR/INT/INT3/... | (stop_reason + RET)    |

The `build()` loop in Phase 1 uses `lookup_flags()` for dispatch detection and
termination. Phase 3 uses `lookup_insn_class()` to fetch the handler callback —
no switch/if chains on mnemonics remain in the hot path.

### 2.5 Clean Instruction Handling

Instructions without memory operands or privilege requirements are copied verbatim
into the code cache (`memcpy`). Exception: short-form INC/DEC r32 (opcodes
`0x40`–`0x4F`) which collide with REX prefixes on x86-64 — these are re-encoded
to the two-byte `FF /0` / `FF /1` forms.

### 2.6 Self-Modifying Code Detection

When a trace is built, every host view of the physical RAM pages holding its
code (the RAM mapping, for an Xbox the mirror aliases, and `Executor::phys`
when an identity remap makes it a mapping of its own) is made read-only, and
the trace is listed for those pages.  A guest write — from JIT
code, a helper or a device model, through any virtual address — faults; the
fault handler maps the address back to the RAM page, lifts the protection and
invalidates that page's traces (unlinking anything jumping into them).  Stores
to other pages have no overhead.

If the store comes from the trace that is running, the fault handler also
patches the start of the next guest instruction's host code (found through
the trace's instruction map) with a jump to a stub that leaves the trace
there, so the modified code is translated before it runs.  A store made by a
C helper (REP MOVS, a handler-mode commit) is attributed to the JIT code that
called it: every call from JIT code into C records its stack pointer in
`ctx.jit_call_rsp`, which gives the return address.

HLE code and device models write guest RAM through host pointers into
`phys` (`gptr`/`pptr`, DMA): those stores fault like guest stores, on any
thread, so they need no notification of their own.  A host system call
cannot take the fault, though: `read(2)` into a protected page fails with
EFAULT.  Code that has the OS write guest RAM (NtReadFile's `fread`) calls
`Executor::prepare_host_write` first, which lifts the protection and drops
or queues the page's traces.

The trace cache belongs to the thread in `run()`.  A write into a code page
from another thread (the memory API, device DMA) only lifts the page's
protection and queues the page; the CPU thread invalidates it at its next
trace boundary (`Executor::code_page_written`).  It does so even while no
`run()` is active: the CPU thread may enter one at any moment (lib86cpu's
`cpu_run_until` runs in slices), and `run()` takes the queue first.

A page is protected only once its first trace is installed, after its code
bytes were read: a write from another thread in between neither faults nor
queues anything.  So the builder decodes a copy of the bytes (it also
decodes them twice), and once the trace's pages are protected
`register_trace_code` compares the copy with RAM; if they differ the trace
is dropped and built again.  Self-check traces save that same copy for
their entry check.  The cost is a copy of at most a page per translation;
dispatch is unchanged.  `test_smc_threads` forces such writes through the
`Executor::on_translated` test hook.

The trace cache is keyed by virtual address.  Each trace records its
physical address; the run loop rebuilds a trace whose virtual page now maps
elsewhere, CR3 writes unlink all traces and INVLPG unlinks those on the
page, so linked jumps cannot reach code that is no longer mapped there.

### 2.7 Block Linking

Exits with a known target end in a `JMP rel32` link slot that initially falls
through to the exit stub.  Once the target trace exists, the slot is patched to
jump straight to it.  Backward edges (loops) are linked through a slot preceded by a flag-neutral
check that decrements `ctx.link_budget` and exits when it reaches zero (with
cycle time, the check is on the cycles left before the next device tick).  The
run loop sets the budget before each dispatch (bounded by the step limit and
the next device tick) and counts the iterations as dispatched traces, so ticks,
interrupts and `request_exit` stay on schedule.  A loop still comes back to
the run loop at the budget's end or the device tick, with EIP at its start,
so the spin heuristics see it repeat in chunks.  Under the HLE kernel they
judge a loop only where a dispatch crosses the device tick or runs out of
budget through the loop's own back edge, points that do not depend on which
links or cache entries exist, so a run's frames do not change with them
(ce4c76b9; the HLE two-trace cycle detector, which judged dispatch
boundaries, is gone since 6c8b4d86).  Guest kernels keep judging per
iteration: their skips charge the skipped time.

Exits whose target is only known at run time (RET, JMP/CALL through a
register or memory) jump to a shared stub that looks the target up in a
4096-entry indirect branch cache (`GuestContext::ibtc`: 2048 sets of two
entries, the set chosen by a multiplicative hash of the target, since
34df9f47; filled by the run loop) and jumps straight to the cached trace.  It
uses the same budget.  Every invalidation, unlink or translation reset clears
the cache.

### 2.8 Faults

`fault::handle()` is platform-neutral and works on a register snapshot; thin
front ends adapt a Windows VEH and Linux `sigaction` handlers
(SIGSEGV/SIGBUS/SIGFPE/SIGILL with `SA_NODEFER`; unrelated signals are passed to
the previous handler).  A registry maps a fault to its executor by code-cache
address or window address, so several CPUs can run at once and faults raised by
device threads still find their owner.

### 2.9 Embedding

* `xermu_cpu` (static library) with the public `xermu::Cpu`
  (`include/xermu/cpu.hpp`): RAM size, memory mode, Xbox switch, MMIO/port
  callbacks, interrupt and tick hooks, registers, virtual memory access,
  `run()` / `request_exit()`, log handler.  `examples/hello_cpu.cpp` is a
  complete small machine.
* `xermu_lib86cpu`: lib86cpu's API for existing users such as nxbx; see
  [cpu-library.md](cpu-library.md).
* The Xbox switch (`Executor::xbox`, `Config::xbox`) enables Xbox-only
  behaviour: physical RAM aliases in page walks, the RAM mirror in the window,
  spin-loop heuristics, and HLE-specific halt conditions.

### 2.10 Privileged Instructions and Exceptions

Privileged instructions (MOV CRn/DRn, LGDT/LIDT, CLI/STI, IN/OUT/INS/OUTS,
RDMSR/WRMSR, CPUID, RDTSC, HLT, INT n, MOV Sreg, ...) end the trace with a
stop reason; the run loop emulates them in `handle_privileged()` and
continues.  CR0 writes that change PE/PG drop all translations; CR3 writes and
INVLPG flush the soft TLB and unlink affected traces.

Port I/O takes bus time.  Each I/O port entry carries a cost in device clock
steps (`register_io_range(..., cost)`, else `Executor::io_cost_default`, which
also applies to ports nobody claims); IN/OUT add it once and INS/OUTS once per
element.  After the instruction the run loop moves `tick_counter` on by it and
fires the device ticks it crosses, so the device clock (timers, TSC) sees the
time pass while `steps`, the instruction budget, does not.  The polling-loop
skip counts that time with each skipped iteration.  The Xbox costs are in
`src/systems/microsoft/xbox/io_timing.hpp` (LPC-class ports 1 us, PCI functions 0.25 us;
estimates); host-side callers of `io_read`/`io_write` (the HLE kernel) spend
no guest time.

Exceptions are delivered through the guest IDT (`deliver_interrupt`): #PF from
the TLB miss path, C helpers and instruction fetch (CR2 set, the instruction
restarts); #DE from a host divide fault mapped back to the guest EIP; #UD for
UD2 and anything the builder cannot translate.  Hardware interrupts are polled
at trace boundaries while IF is set; after an STI that sets IF they wait one
more instruction (the interrupt shadow: the run loop runs that instruction
alone in a one-instruction trace).  With cycle time, CLI/STI that are not a
trace's first instruction run in the trace (`if_inline_helper`) wherever the
stop would have changed nothing else.  Real-mode code at the reset vector runs
in a small interpreter (`executor_realmode.cpp`) up to the far jump into
protected mode; code outside RAM (flash) is fetched through MMIO and never
write-protected.

Known deviations: a guest FXSAVE / FNSAVE / FNSTENV stores zeros for the last
x87 instruction and operand pointers (FIP, FCS, FDP, FDS), where hardware
stores the guest's.  The JIT runs x87 instructions natively, so the host FPU
holds host addresses there; `fpu_pointers_clear_helper` clears them before
the save.  Tracking the guest pointers per x87 instruction is left until a
title is found to read them.  MOV SS / POP SS have no interrupt shadow.

Guest timing under cycle time is meant to be a function of the guest
instructions run, not of how the JIT translated them:
* A trace ends by guest rules only (instruction count, memory sites, page
  ends, branches); its host buffer is sized for the guest limits.
* Every link is checked against `cycles_left`, forward ones too, so a device
  tick crossed in a trace is taken at that trace's end whether the next one is
  linked, cached in the IBTC or dispatched (link state follows code-cache
  flushes).
* A guest exception costs one cycle beyond the instructions before it,
  whether a dispatch starts at it or a link leads there (`Executor::run`).
* A timer read in a trace (RDTSC, MMIO timers) sees `tick_counter` moved on
  by the cycles and access costs the dispatch has run so far, RDTSC also by
  the trace's earlier instructions (`Executor::trace_time_enter`).
* The device time of an MMIO access in a trace (its region cost) counts
  against the dispatch's budget, and an access that leaves an interrupt
  deliverable ends the dispatch at that trace's end
  (`Executor::mmio_after_access`).
* The counting-loop skip under a guest kernel counts the skipped iterations'
  time, up to the next device tick, as the delay-loop skip does.

`test_determinism --host-variants` checks this with linking off, NOP padding
of the host code and a small code cache.  Known limitation: the step model
(`XERMU_CYCLE_TIME=0`) counts dispatches, so its guest timing still depends
on trace shape.

### 2.11 Threads

One thread runs a given `Executor`; device threads may raise interrupts,
request an exit, and write guest RAM (see §2.6).  The x87 state is switched
once per `run()`, MXCSR and XMM0–7 per dispatch.  Several executors can run
in one process, each with its own code cache and window.

### 2.12 Logging

All diagnostic output goes through `xlog` (`src/cpu/log.hpp`): complete lines
at a level (error, warning, info, debug, trace) go to a handler set by an
embedder (`xermu::set_log_handler`, lib86cpu's `register_log_func`) or else to
the built-in sinks, a bit mask of the console (stderr) and a log file
(`xlog::open_file`: appended, moved to `<file>.1` past a size cap).  Lines
above the level threshold are dropped; `trace` is for diagnostics behind
their own environment switch (`XERMU_GPU_PUSHER_TRACE`, `XERMU_NV2A_MMIO`,
`XERMU_GPU_PROFILE`, ...) and is not filtered by the threshold.  Output the
user asked for on the command line (`--version`, the `--input-test` report)
goes through `xlog::console()` to stdout.  Outside `src/tests` and
`src/tools` there are no raw `printf` / `std::cout` calls; the
`no_raw_prints` ctest (`src/tests/check_no_raw_prints.cmake`) enforces it.

The frontend picks the sinks in `src/frontend/log_config.hpp` from `[log]
level` / `[log] file` in `xermu.ini`, the command line (`--log-level`,
`--log-file`, `--debug` / `--log-console`) and one build default,
`frontend::kProductionLogging`:

| `kProductionLogging` | default | a level set | `--debug` |
|---|---|---|---|
| `false` (now: development) | console, debug | console (+ file if one is named) | console |
| `true` (production) | off | `xermu.log` next to `xermu.ini`, 8 MB, one rotation | adds the console |

Switching Xermu to its production logging is that one line.  The headless
tools (`xermu_capture`, `xermu --headless`, `--input-test`, `test_runner`) and
the tests keep logging to the console.

### 2.13 Machine Lifetime

**No state carries over from one emulated machine to the next**: not when the
user picks another title, not when a title reboots into another XBE
(XLaunchNewImage), not when it returns to the library.  Each boot is a
power-on.

* **Per-machine ownership.**  Everything the guest can see or influence lives
  in the machine and is created and destroyed with it: `XboxSystem` (the
  `Executor` with its code cache, SMC tracking and fastmem window; the HLE
  heap with the kernel objects, file system and HDD/DVD handles; the
  scheduler's threads) and `XboxHardware` (every device: NV2A, PGRAPH, the
  APU with its GP/EP DSPs, voices and mixer, AC'97, IDE, USB and the
  controllers, NVNet and its NAT backend, the online-session hold, SMBus,
  PIC/PIT/CMOS, the device threads and event queue).  The frontend replaces
  the whole `XboxSystem` (and `NboxkrnlState`) in `stop_title()`.  State a
  device needs goes in its struct, never in a function `static` or a global:
  those outlive the machine (the fastmem PFIFO poll once kept the last
  title's channel set-up in statics, and the next title's identical set-up
  was never loaded).  Statics are for constants, host capabilities and log
  limits only.
* **Host-lifetime objects reset on attach.**  A few things outlive machines
  because they belong to the host: the Vulkan renderer (`Nv2aVkRenderer`:
  device, pipelines, render targets), the host audio sink, the emulation
  thread object, the window and input devices.  Each starts from power-on
  when a machine is attached: `attach_guest_ram()` (attach and detach) resets
  the renderer's GPU-side state buffer (`reset_state()`: pusher control block,
  CACHE1, PGRAPH registers, vertex program, draw records), since a FLIP_STALL
  left in CACHE1 stalled the next title's pusher for good; `xbox_setup()`
  resets the default audio sink (`AudioSink::reset()`: queued samples, drift
  control), and the frontend also resets it when a title stops;
  `EmuThread::start()` clears what the last run posted or reported.  Caches
  keyed purely by content (pipelines, compiled shaders) may stay; anything
  holding guest addresses or guest state may not.
* **The persistence exception.**  Real hardware keeps a little across a quick
  reboot, and only that may cross, handed over explicitly in the `BootConfig`
  (never left behind in a host-lifetime object):
  * the launch data page (`XLaunchNewImage`, `BootConfig::launch_data_page`),
    copied to fresh contiguous memory at the next boot;
  * on a quick reboot only (`HalReturnToFirmware(ReturnFirmwareQuickReboot)`),
    the pages the title marked with `MmPersistContiguousMemory` (kept in
    `XbeHeap::persisted_pages`; `Persist = FALSE` unmarks them) and the frame
    buffer it named with `AvSetSavedDataAddress` for the next title's loading
    screen (its whole allocation, persisted or not).
    `carry_persisted_memory()` (`relaunch.hpp`) copies them, page runs split
    where allocations start, into `BootConfig::persisted_memory` and
    `av_saved_data`; pages already freed are not carried, and a full reboot
    carries nothing.  `boot_hle()` puts them back at the same physical
    addresses after the loader is done with low RAM, takes them out of the
    allocator as allocations (still persisted; the title can unpersist and
    free them), places the new XBE image's pages around them, and makes
    `AvGetSavedDataAddress` return the saved address.  Everything else,
    including the previous title's other memory, powers on fresh.

  The frontend calls `carry_persisted_memory()` when it follows a relaunch.
  oxkrnl has its own kernel and halts on `HalReturnToFirmware`; a quick
  reboot under it would carry the same `BootConfig::persisted_memory`, with
  the kernel told which pages to keep.

`test_machine_reset` (no GPU, no XBE) checks it: a machine dirtied as a title
would leave it, then a new one at power-on, the audio sink reset, and the
renderer's power-on state buffer.  It also boots two HLE machines on a
generated XBE: after a quick reboot the persisted pages and the saved frame
buffer are where they were, allocated and still persisted, and
`AvGetSavedDataAddress` returns the frame buffer.  Pages that were never
persisted, or were unpersisted, are gone, a full reboot carries nothing, and a
cold boot after it starts empty.

---

### 2.14 Guest Time

The guest's clocks run on emulated time, never on the host clock
(`src/systems/microsoft/xbox/device_clock.hpp`, `hw_tick_callback` in `src/systems/microsoft/xbox/xbox_system.hpp`):

* **Device time** counts ticks at 716,000 per second; a tick is 1024 CPU
  steps, about one 733 MHz cycle each.  Each tick advances the PIT, the
  NV2A timer and vblank, USB, the NIC, the APU, AC'97, IDE and the CMOS
  clock, commits due device events ([device-threading.md](device-threading.md)),
  and updates the HLE kernel's tick count and system time.
* **RDTSC** is derived from device time and the steps within the tick, at
  733.33 MHz, so it is deterministic.  PIT, ACPI timer and TSC reads are
  exact to the step.
* **Real time.** Every 1024 ticks the emulator paces itself against the
  wall clock, so the guest never runs ahead of real time (it may fall
  behind when the host is too slow).

**Host stalls.** A stall of the emulation thread (a page fault, a shader
compile, a wait for the render thread, the scheduler, a slow disk read)
stops device time with it: every guest clock above counts device ticks,
one tick at a time, so the guest sees no jump, no burst and no lost
event, whatever the stall's length.  What differs is only what the host
sees (`RealtimePacer`, `online_session.hpp`):

| Stall | Guest clocks (TSC, PIT, PM timer, PTIMER alarm, vblank and field, APU and AC'97 frames, RTC, kernel time) | Host (frames shown, audio out) |
|---|---|---|
| 5 ms | unchanged: each event at the same device tick | the guest then runs unslowed for about 2 x 5 ms of its time (on a host twice as fast) and is back on time |
| 50 ms | unchanged | the same, about 100 ms unslowed: a few frames shown quickly; the audio ring underruns during the stall |
| 500 ms | unchanged | more than 250 ms behind: the pacer starts over, the guest stays that far behind the wall clock, no burst |

Two things still follow the host, by design: network packets (the NAT
talks to the real world) and nboxkrnl's file I/O (its host worker thread
completes a request when the host has read it, so a slow disk shows up as
a slower drive).  nboxkrnl's clock ports (KeInterruptTime increment,
KeTickCount) and its ACPI time run on device time.  `test_stall_timing`
checks the pacer on a fake host clock, a machine's vblank, field, PTIMER
alarm and PIT interrupts with and without host stalls of 5, 50 and
500 ms, and nboxkrnl's clock through a stall.

How much guest time an instruction costs comes from one of two models:

* **Step model** (`XERMU_CYCLE_TIME=0`): one step per
  trace dispatch plus one per linked loop iteration.  It is cheap but runs
  loops far faster, in guest time, than a Pentium III would.
* **Cycle time** (the default under guest kernels since c3f5ff7, and
  under the HLE kernel;
  `XERMU_CYCLE_TIME=1` / `0` forces it on or off): each trace exit charges
  the Pentium III cycles of the instructions it ran, from a table built from
  Intel's P6 optimisation manual and Agner Fog's P6 instruction tables
  (`src/cpu/cycle_cost.hpp`: micro-ops in retire slots, taken branches,
  busy units for multiply, divide and SSE ports 0 and 1).  The
  table is a lower bound and is **not yet calibrated against hardware**.
  CLI / STI and the STI interrupt shadow run inside traces under it.

Fast-forwarding never changes the result: a counting loop's exit iteration
is computed exactly (`src/cpu/counter_loop.hpp`), and its skipped
iterations count as run (steps, cycles and device ticks) under every kernel,
HLE included; loops that only poll
timer ports, or wait on RAM, skip ahead to the next device tick
(`src/cpu/poll_loop.cpp`); HLT skips device ticks until the next interrupt.
Each has a unit test (`test_counter_loop`, `test_poll_loop`), and
`XERMU_POLL_FF=0` turns poll skipping off for comparisons.

## 3. File Map

CPU core (`src/cpu/`):

| File | Purpose |
|---|---|
| `platform.hpp` | Host memory: RWX code, the aliased fastmem window, page protection |
| `context.hpp` | `GuestContext` (the state traces work on), assembly offsets |
| `mmio.hpp` | MMIO region table |
| `code_cache.hpp` | Code slab (32 MB), MMIO helper page, per-site thunk slab |
| `trace.hpp` | `Trace`, two-level direct-mapped `TraceCache` |
| `x64.hpp` | Typed x86-64 encoder (checked against Zydis by `test_x64`) |
| `emitter.hpp` | Emitter, EA synthesis, guest access sequences, generic memory rewriter |
| `insn_dispatch.hpp` | Mnemonic → instruction class → emit handler |
| `trace_builder.cpp` | Decode → flag liveness → emit loop |
| `emit_handlers.cpp` | Per-class emit handlers |
| `trace_exits.cpp` | Branch, CALL, RET, LOOP/JECXZ exits and links |
| `shared_stubs.cpp` | MMIO helpers, exception exit, indirect branch stub |
| `jit_helpers.cpp` | C helpers called from traces (strings, PUSHAD, IRET, page walk, ...) |
| `privileged.cpp` | `handle_privileged()` |
| `fault_handler.cpp` | Host fault handling: MMIO patching and emulation, SMC, #DE |
| `executor.cpp` | Trampoline (GCC/Clang), init, linking, I/O, interrupts, run loop |
| `executor_memory.cpp` | Code-page protection, page walk, guest block access |
| `executor_realmode.cpp` | Real-mode boot interpreter |
| `dispatch_trace.asm` | Trampoline for MSVC |

Elsewhere: `src/api/cpu.cpp` (`xermu::Cpu`), `src/compat/lib86cpu.cpp`
(lib86cpu shim), `src/systems/microsoft/xbox/` (Xbox devices, XBE/PE loaders, HLE kernel,
bootstrap; see [xbox-machine.md](xbox-machine.md)), `src/main.cpp` (frontend),
`src/test_runner.cpp` (headless runner), `src/tests/` (NASM suites with
`harness.inc`, C++ unit tests, the differential fuzzer `test_fuzz.cpp`).

---

## 4. Sandbox Properties

The executor provides containment of ring-0 guest code essentially for free:

| Escape Vector | Mitigation |
|---|---|
| Raw memory write to host VA | 4 GB fastmem window containment; unmapped regions → VEH MMIO dispatch |
| RDMSR/WRMSR to control host MSRs | All MSR access dispatched through thunk |
| LGDT/LIDT to install real IDT | Thunk updates `ctx->idtr_base` only |
| CLI/STI to mask host interrupts | Toggle `ctx->virtual_if` (virtual) |
| IN/OUT to access host hardware | I/O port dispatch table |
| INVD / cache poisoning | Thunk is a no-op |
| Self-modifying code patching thunks | Page write-protection + VEH invalidation |
| Forged return address from thunk | Thunk stack lives on host RSP, outside fastmem |

Guest code runs in host ring 3. All ring-0 operations are emulated. The guest
kernel believes it controls the machine — all silently intercepted.

---

## 5. Build & Run

Building, the build options, CI and the test labels are described in
[building.md](building.md).  NASM is needed for the assembly tests; each
runs in fastmem and handler mode, and the ones that are not Xbox-specific
also as a generic machine (`_generic`).

---

## 6. Dependencies

| Dependency | Version | Purpose | License |
|---|---|---|---|
| Zydis | v4.1.0 | x86 instruction decode | MIT |
| CMake | ≥ 3.21 | Build system | BSD |
| MSVC / GCC / Clang | C++20 | Compiler | — |
| NASM | any recent | Assembly tests only | BSD |

The CPU core needs nothing else: code is emitted with the small typed encoder
in `src/cpu/x64.hpp` (checked against Zydis by `test_x64`) plus a few
hand-encoded sequences whose exact bytes the fault handler decodes.  No AsmJit,
no LLVM, no DBI framework.  The frontend adds SDL3, Dear ImGui and Vulkan.

---

## 7. Reference Material

| Resource | Relevance |
|---|---|
| DynamoRIO `core/arch/x86/mangle.c` | Trace cache design, SMC handling, memory operand rewriting |
| QEMU TCG `softmmu_template.h` | Per-access fastmem+MMIO inline dispatch pattern |
| FEX-Emu softmmu | Clean modern JIT + memory dispatch implementation |
| Unicorn Engine | Validation oracle — run same code in parallel to verify |
| [Cxbx-Reloaded](https://github.com/Cxbx-Reloaded/Cxbx-Reloaded) | Xbox HLE emulator; reference for kernel behaviour (learn-only) |
| Intel SDM Vol. 3 | Paging, privilege levels, interrupt delivery |
| Xbox kernel RE docs | Hardware register maps, kernel structure layouts |
