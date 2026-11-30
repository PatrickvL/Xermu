# Xermu on AArch64 Hosts — Plan

Status: **plan only**; nothing here is implemented.  Targets: Apple Silicon
(native, not Rosetta), Windows on ARM, Linux ARM64, later Android.

## 1. Where we start

**The CPU core is not a translator, it is a rewriter.**  DESIGN.md §2.1
("state identity") is the whole design: guest EAX–EDI live in host EAX–EDI,
guest EFLAGS *is* host RFLAGS, x87/MMX/SSE run on the host FPU, and
instructions without memory operands are `memcpy`'d into the code cache.
Only memory operands, control flow and privileged instructions are rewritten.
There is no interpreter (except the dozen real-mode instructions of
`executor_realmode.cpp`) and no IR.  Consequences:

| Piece | Host dependence |
|---|---|
| `emitter.hpp`, `emit_handlers.cpp`, `trace_exits.cpp`, `shared_stubs.cpp`, `x64.hpp` (~2.9k lines) | x86-64 by construction; nothing reusable for another ISA |
| `dispatch_trace` (inline asm / `.asm`), `Executor::FpuScope` (FXSAVE/FXRSTOR/LDMXCSR), `read_tsc` (RDTSC) | x86-64 instructions |
| `fault_handler.cpp` | `fault::handle()` works on `HostRegs` = 16 x86-64 GPRs + RIP + RFLAGS, decodes the *host* instruction with Zydis, patches `CALL rel32`, single-steps with the trap flag.  Front ends: Windows VEH (x64 `CONTEXT`), Linux x86-64 `sigaction`; the `macos-package` branch adds macOS x86-64.  Other hosts: `install()` returns false |
| `trace_builder.cpp` (decode, flag liveness, classification via `insn_dispatch.hpp`), `trace.hpp`, `code_cache.hpp`, run loop, linking bookkeeping, `privileged.cpp`, `jit_helpers.cpp` (strings, IRET, page walk, …), `executor_memory.cpp`, soft TLB | ISA-neutral logic, but written against the x86-64 emitter and trampoline |
| `platform.hpp` window (memfd / `shm_open` + `MAP_FIXED`, Windows placeholders) | portable; `alloc_exec` maps RWX, which Apple Silicon refuses |
| Guest FPU state | already a 512-byte FXSAVE image in `GuestContext` — a host-independent format |

**Tests.**  The NASM suites run through `test_runner` are self-checking guest
programs: host-independent, and the main correctness gate for any new
execution engine.  `test_fuzz` is *not* reusable as is: its oracle is the
host CPU executing the same bytes natively.  `test_x64` checks the x86-64
encoder.

**APU DSP.**  `apu_dsp_jit.cpp` emits x86-64 through `x64.hpp`, and is
already guarded: on other hosts `jit_enabled()` is false and the bit-exact
interpreter in `apu_dsp.hpp` runs everything.  `test_apu_dsp_jit` compares
JIT and interpreter on random programs and needs no x86 host.

**Everything else** (devices, HLE kernel, NV2A/Vulkan, frontend) is portable
C++ with a handful of guarded intrinsics (`apu_vp.hpp` SSE2 with a scalar
fallback, MSVC `<intrin.h>` includes).

**Available today without any of this:** the x86-64 builds under Rosetta 2
and Prism.  Untested here; worth one manual run each, since it sets the bar
a native port has to beat.

## 2. Options

### A. Portable interpreter

A C++ interpreter of the guest ISA (i386 through Pentium III: integer,
system, x87, MMX, SSE1 — the set `guest_isa.asm`/`test_p6_isa` pin down),
plugged into the existing `Executor` in place of trace dispatch.

* Reuses: Zydis decode, `privileged.cpp`, `jit_helpers.cpp`, the page walk
  and soft TLB, `handlers` memory mode (no fault recovery needed at all),
  interrupt delivery, the run loop.
* New: integer ALU with flags (~3k lines), x87 on a soft-float library
  (Berkeley SoftFloat 3 `extFloat80`, BSD licence; transcendentals on top,
  ~2k lines of glue), MMX/SSE1 (~1.5k), control flow/segments/stack (~1.5k),
  SMC by direct notification instead of page protection.  **~8–9k lines.**
* Speed: decoding with Zydis per instruction gives tens of MIPS; caching
  decoded instructions per trace (the builder already produces them)
  perhaps 100–200 MIPS on an M-class core.  A 733 MHz Pentium III needs
  several times that.  **Not a shipping engine for games; fine for the
  dashboard, tests, bring-up and as an oracle.**
* Value beyond ARM: every host gets a fallback (RISC-V, hardened
  environments without JIT permission, iOS-like policies), `test_fuzz`
  gains a host-independent oracle, and JIT bugs become bisectable
  ("run this title interpreted up to instruction N").

### B. AArch64 backend for the trace JIT

A second emitter beside the x86-64 one.  It is a real binary translator —
every guest instruction needs explicit semantics — so it shares the
*front* of the pipeline, not the emit layer.

**Where to split.**  Not an IR in front of both backends: the x86-64 path
is fast and simple precisely because it copies bytes, and an IR would cost
it both.  Split at `insn_dispatch.hpp`: the builder decodes, computes flag
liveness and classifies as now, then calls a per-backend handler table.

```
src/cpu/            shared: trace_builder, trace, code_cache, executor*, privileged,
                    jit_helpers, fault_handler (registry, SMC policy), platform
src/cpu/x64/        emitter, emit_handlers, trace_exits, shared_stubs, x64.hpp,
                    dispatch_trace, host-instruction fault patching   (moved, unchanged)
src/cpu/a64/        a64.hpp encoder, emitter, handlers, exits, stubs, trampoline,
                    fault patching
src/cpu/interp/     instruction semantics in C++ (option A) — also the a64 backend's
                    out-of-line helpers
```

The backend interface is small: `emit_insn(decoded, liveness)`, exits and
link-slot patching, shared stubs, `dispatch_trace`, `patch_fault_site`,
`flush_icache`.  `Trace`, the trace cache, IBTC, link budget, SMC page
lists and the run loop stay shared.

**Registers.**  AArch64 has room to pin everything in callee-saved
registers, so helper calls need no spills:

| Host | Use |
|---|---|
| w19–w26 | guest EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI (ESP can be a real register here) |
| x27 | `GuestContext*` |
| x28 | `fastmem_base` |
| x0–x17 | scratch, EA, helper arguments |
| NZCV | guest N/Z/C/V when valid (below) |
| v16–v23 | XMM0–7 (caller-saved: spilled around helper calls, as XMM0–7 are today) |

**Flags.**  NZCV covers SF/ZF/OF directly and CF with a twist; PF and AF
have no host equivalent.

* 32-bit ADD/SUB/logic: `adds`/`subs`/`ands` set NZCV natively.  After a
  subtraction AArch64 C is *not-borrow*: the emitter tracks "carry
  inverted" per trace position and materialises with `cfinv` (FEAT_FlagM;
  all Apple Silicon, Cortex-A76+/Snapdragon 8cx) or `csinc`/`msr nzcv`
  where it is missing.  Feature-detect at run time.
* 8/16-bit operations: operate on values shifted into the top bits, or
  `setf8`/`setf16` (FlagM) for N/Z/V; carry from bit 8/16 of the 32-bit
  result.
* PF and AF: lazy.  Store the result byte (PF) and `a ^ b ^ result` (AF)
  in two context slots only when liveness says a later reader exists
  (`jp`, `lahf`, `pushf`, `daa`, `adc`-chains do not need them).  The
  existing liveness pass is per-flag-group already and is conservative at
  trace exits, so most instructions will still store them at the last
  flag writer of a trace; a two-word store is cheap.
* At trace exits and helper calls NZCV is kept in the register (callee C
  code does not preserve it, so around calls it is saved to the context
  with `mrs`/`msr`, the counterpart of today's LAHF/SETO parking).
  `pushf`/`lahf`/interrupt delivery assemble EFLAGS from NZCV + lazy
  slots + the context's system bits; `popf`/`sahf`/`iret` do the reverse.
* DF stays a context field read by the string helpers (already C).

**Segment bases.**  Unchanged in principle: FS/GS (and any non-zero) base
is added while forming the EA, as `emit_ea_to_r14` does; on AArch64 it is
`ldr w, [x27, #base]` + `add`.  The EA is a 32-bit value in a W register,
so wrap-around is free.

**Memory.**  The same two modes.

* `fastmem`: `ldr/str wN, [x28, wEA, uxtw]` — one instruction, like
  `[R12 + R14]`.  Read-modify-write guest instructions become
  load / op / store, so only loads and stores ever fault, and they have a
  fixed 4-byte encoding: the fault handler needs no host decoder and no
  bounce-buffer single-stepping.  Patch = replace the instruction with
  `bl thunk` (±128 MB reaches all of the 32 MB code slab) where the
  per-site thunk moves operands and calls the MMIO helper.  One-word
  patches of B/BL/NOP are also the only modifications AArch64 allows
  while another thread may execute the code.
* Paging: the inline soft-TLB lookup translates directly (three scratch
  registers, a compare, a conditional branch to the miss path).
* `handlers`: unchanged logic; the first bring-up mode, since it needs no
  fault handler.
* Guest memory ordering: one thread runs an `Executor` and device threads
  already go through host atomics/locks, so **no TSO emulation** is
  needed.
* Divide: `udiv`/`sdiv` never trap.  #DE becomes an explicit
  zero/overflow check and a normal exception exit — no fault path.

**Page size.**  The one structural problem.  SMC detection write-protects
4 KB guest code pages with `mprotect`; Apple Silicon and newer Android
devices use 16 KB host pages (some Linux servers 64 KB).  Protection then
covers up to four guest pages, and three of them may hold hot data.  Plan:
keep page protection where `sysconf(_SC_PAGESIZE) == 4096` (Windows on
ARM, most Linux, older Android); elsewhere detect SMC in software — a
code-page bitmap test on JIT stores (the soft-TLB write entry can carry
the bit, making it free under paging), explicit notification in the
`gptr`/`pptr` and DMA write helpers, and `prepare_host_write` as today.
That is the largest piece of shared-code work in the port and should be
prototyped on x86-64 first (a `-DXERMU_SMC_SOFT` build run through the
existing `smc*.asm` suites) so it is tested before any ARM code exists.
The window itself is fine: ranges are 64 KB-aligned.

**W^X and the instruction cache.**

| Host | Code memory | Write window | Cache flush |
|---|---|---|---|
| macOS arm64 | `mmap(MAP_JIT)`; hardened runtime needs the `com.apple.security.cs.allow-jit` entitlement in the bundle | `pthread_jit_write_protect_np(0/1)` — per thread, so the emitter, the linker and the fault handler's patcher each bracket their writes (RAII guard in `code_cache.hpp`); allowed in a signal handler | `sys_icache_invalidate` |
| Linux / Android arm64 | RWX `mmap` where permitted; otherwise dual mapping of one `memfd`: an RX view executed, an RW view written (`code_cache` keeps `rw_delta`) | none / write through the RW view | `__builtin___clear_cache` |
| Windows ARM64 | `VirtualAlloc(PAGE_EXECUTE_READWRITE)` | none | `FlushInstructionCache` |

Every emission and every patch (link, unlink, MMIO site, SMC stub) must
flush; on x86-64 the hook is empty.  Cross-thread invalidation is already
queued to the CPU thread (DESIGN.md §2.6), which is what the per-thread
macOS write toggle needs.

**Fault front ends.**  `HostRegs` becomes per-ISA (`x[31]`, `sp`, `pc`,
`pstate`); `fault::handle()` splits into shared policy (owner lookup, SMC,
MMIO dispatch) and backend site patching.

| Host | Context | Write/read | Notes |
|---|---|---|---|
| Linux aarch64 | `uc_mcontext.regs[0..30]`, `.sp`, `.pc`, `.pstate`, `.fault_address` | WnR = bit 6 of ESR, in the `esr_context` record (`ESR_MAGIC`) inside `uc_mcontext.__reserved`; fall back to decoding the instruction (load vs store) if absent | same `sigaction` set minus SIGFPE/SIGTRAP |
| macOS arm64 | `uc_mcontext->__ss.__x[0..28]`, `__fp`, `__lr`, `__sp`, `__pc`, `__cpsr` | `uc_mcontext->__es.__esr` bit 6, `__es.__far` | protection faults arrive as SIGBUS, unmapped as SIGSEGV; under lldb Mach exceptions stop first (`process handle` settings, or a Mach exception port later) |
| Windows ARM64 | VEH `CONTEXT` (ARM64): `X[0..30]`, `Sp`, `Pc`, `Cpsr` | `ExceptionInformation[0]`, as on x64 | unwind info is not needed for VEH |

The trap-flag single step used for stores next to code bytes has no
portable AArch64 equivalent; with load/store-only sites the handler
emulates the one store instead.

**x87 / MMX / SSE.**  SSE1 and MMX map onto NEON nearly one to one
(MXCSR rounding/flush-to-zero → FPCR; MIN/MAX and NaN propagation need
the x86 operand-order semantics).  x87 has no host equivalent: start with
soft-float helper calls (shared with the interpreter), then add a double
fast path used while the precision-control field is single or double —
which is what D3D sets on the Xbox — keeping `extFloat80` for
extended-precision mode, `fld/fstp m80` and the transcendentals.

**Size.**  a64 encoder ~0.8k, emitter/memory/exits/stubs/trampoline ~2.5k,
integer handlers ~3k, NEON SSE/MMX ~1.5k, x87 fast path ~1.5k, fault
patching + three front ends ~0.8k, shared-code refactoring (split, soft
SMC, W^X, icache) ~1.5k changed.  **~11–12k lines**, on top of the
interpreter's semantics library.

### C. DSP JIT

* C0 (today, zero work): interpreter on non-x86 hosts.  Bit-exact, already
  tested there.  Whether it holds real time on ARM for DSP-heavy titles is
  unknown — measure first.
* C1: port `apu_dsp_jit.cpp` to AArch64.  It is a good fit: integer-only,
  56-bit accumulators in 64-bit registers, SR flags computed explicitly
  (no lazy-flag problem), no fault recovery, and a host-independent
  differential test already exists.  The x86-64 file mixes block
  selection/specialisation with emission; split those (~0.6k lines shared)
  and write an a64 emitter (~1.8k).
* C2: a small IR for the DSP with two backends.  More uniform, but rewrites
  a working x86-64 JIT for no gain there.  Not recommended.

## 3. Recommendation

**Interpreter first, as the semantics library of the AArch64 JIT; DSP JIT
port as the pilot for the AArch64 code-generation infrastructure.**

Reasons: (1) the AArch64 backend needs C implementations of every guest
instruction anyway — as out-of-line helpers for the rare ones and as the
reference for the inlined ones — so option A is the first third of option
B, not a detour; (2) it replaces the host-CPU oracle that `test_fuzz`
loses on ARM; (3) it gets the whole product (devices, HLE, Vulkan/MoltenVK,
packaging) running natively on all three ARM OSes early, slowly, while the
JIT is built; (4) the JIT can then be brought up one instruction class at a
time against a working engine, starting as "every instruction is a helper
call" and inlining by profile.

### Milestones

| # | Milestone | Done when | Size |
|---|---|---|---|
| M1 | **Portable tree.**  CMake detects the host ISA; x86-64-only sources (`src/cpu` emit layer, trampoline, `test_x64`, `test_fuzz`'s native half) are excluded with a clear configure message; unguarded x86 code made portable (`read_tsc`, `FpuScope`, MSVC intrinsics includes); `xermu_cpu` splits into core + devices so device/HLE tests link without a CPU engine | All non-CPU tests pass on aarch64 Linux (cross-build, qemu-user, then an `ubuntu-24.04-arm` CI job); x86-64 unchanged | ~0.5k lines, mostly CMake |
| M2 | **Golden vectors.**  `test_fuzz --record` on x86-64 writes cases + expected final state; `--replay` checks any engine against the file.  Soft SMC detection behind a build option, proven on x86-64 with the `smc*.asm` suites | Replay passes on x86-64 against the JIT; both SMC modes green | ~0.8k |
| M3 | **Interpreter, integer + system.**  `src/cpu/interp/`, `handlers` memory mode, selectable at run time on x86-64 (`XERMU_CPU=interp`) | Integer/system NASM suites and golden vectors pass interpreted, on x86-64 and aarch64 (CI) | ~5k |
| M4 | **Interpreter, x87/MMX/SSE.**  SoftFloat for x87, portable SSE1/MMX | Full ctest passes interpreted on aarch64; an XDK sample and the dashboard boot natively on Apple Silicon / Windows on ARM / Linux ARM64 (frontend + MoltenVK builds included) | ~4k + SoftFloat |
| M5 | **AArch64 codegen infrastructure + DSP JIT.**  `a64.hpp` (checked against a disassembler like `test_x64`), W^X code cache (MAP_JIT, dual mapping), icache flush; DSP JIT split and a64 emitter | `test_apu_dsp_jit` green on all three ARM OSes; DSP-heavy title holds real time | ~3k |
| M6 | **CPU backend skeleton.**  `src/cpu/x64/` move, backend interface, a64 trampoline, traces whose every instruction calls its interpreter helper, exits, linking, IBTC, `handlers` mode | Full ctest passes through the a64 JIT path on aarch64; ≥2× interpreter | ~3k |
| M7 | **Inline integer + fastmem.**  Inline ALU/MOV/stack/branches with NZCV + lazy PF/AF, soft-TLB lookup, fastmem with the three fault front ends and site patching | Golden vectors + ctest; integer benches (`bench/*.asm`) within 2–3× of x86-64-native per-GHz | ~4.5k |
| M8 | **Inline FP.**  NEON SSE/MMX, x87 double fast path | Titles at full speed on an M1-class machine; per-title perf record started for ARM | ~3k |
| M9 | **Packaging.**  Universal macOS bundle (entitlement, MoltenVK arm64), Windows ARM64 and Linux aarch64 release artifacts, CI release jobs | Release workflow produces them | small |
| M10 | **Android.**  NDK build, 16 KB pages (soft SMC from M2), dual-mapped code cache, SDL3 Android frontend, Vulkan driver portability pass | Boots a title on a device | separate plan |

M1–M2 are independent of the A-versus-B choice and mergeable on their own.
M5 can run in parallel with M3/M4 (different files, different owner).  The
order within M7 follows the profile of real titles, not the opcode map.

### Risks

* **x87 exactness.**  Titles compare against x87 results computed on real
  hardware; soft-float is exact for arithmetic, the transcendentals are
  not automatically.  Golden vectors from an x86 host cover them.
* **16 KB pages** — addressed by soft SMC, but it adds a store-path cost
  that must be measured (M2, on x86-64).
* **Interpreter throughput** may be too low even for bring-up of heavy
  titles; M6's helper-call JIT is the fallback, and it comes before any
  inlining for that reason.
* **Two engines to keep in step.**  Every guest-visible fix lands in the
  x86-64 rewriter and in the interpreter library; the golden vectors and
  running the NASM suites under both in x86-64 CI are what keep them
  aligned.
* **macOS debugging** of fault-driven fastmem under lldb is awkward;
  `handlers` mode remains available for debugging sessions.
