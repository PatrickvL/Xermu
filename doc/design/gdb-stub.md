# GDB stub

`xermu_capture --gdb PORT` lets gdb (or another client of the GDB remote
protocol) attach to the guest CPU over TCP on localhost:

```sh
xermu_capture --gdb 1234 --guest-seconds 600 game.cci &
gdb -ex 'set architecture i386' -ex 'target remote :1234'
```

The stub (`src/tools/gdb_stub.hpp`) is off unless `--gdb` is given. It
refuses to start, and refuses connections, while the network is on
(online play: `online_safe_allows`), and it cannot be combined with
`XERMU_BREAK` / `XERMU_WATCH` (one owner of the Executor's hooks). Under a
guest kernel it waits for a debugger at the kernel's entry; under HLE after
the first step, which loads the first thread's context. While the guest is
stopped, device time stops with the CPU (see
[cpu-jit.md](cpu-jit.md#214-guest-time)); wall time still passes, so leave
`--time-limit` at 0.

## What it serves

| Packets | What |
|---|---|
| `qSupported`, `qXfer:features:read` | an i386 target description: general registers, EIP, EFLAGS, segment selectors, x87 (ST0-7, control registers), SSE (XMM0-7, MXCSR) |
| `g` `G` `p` `P` | registers. The x87 and SSE state go through the FXSAVE image (`save_fpu_state` / `load_fpu_state`); the tag word is converted from the abridged form. Segment selectors are read only (a write must leave them as they are), and so is EFLAGS.TF (the guest's) |
| `m` `M` | guest virtual memory through a page walk without side effects (no TLB fill, A/D bits or CR2); RAM only, so a debugger read never reaches a device. A write into a code page drops its traces (`prepare_host_write`) |
| `Z0` `z0` | software breakpoints as Executor hooks: a trace ends before a hooked EIP. No `INT3` is written into guest code. Changes are applied once when the guest resumes, so gdb's remove/insert round at every stop costs nothing |
| `c` `s` | continue; single step (`Executor::debug_step`: the next instruction runs alone, as under the guest's trap flag, and the stub gets control at the boundary after it; no #DB, the guest sees nothing) |
| Ctrl-C | stops the guest between run slices (SIGINT) |
| `?` `k` `D` `H` `T` `qC` `qAttached` `qfThreadInfo` | stop reason, kill (ends the run: `end=gdb-kill`), detach (breakpoints removed, the guest runs on), one thread |

Not yet: watchpoints (`Z2`-`Z4`; the Executor's write watches report a store
mid-trace, so the stop would come a few instructions late), HLE threads as
gdb threads, the stub in the Xermu frontend.

## Cost when off

The debugger's step shares the byte of rare boundary work
(`boundary_flags_`) that the guest's trap flag and the STI shadow use. Per
dispatch, the run loop tests that byte once more than before (a branch
that is never taken while nothing is pending), where it used to test it
and read the guest's TF. Measured with callgrind on
`test_runner --generic bench/switch.bin` (39,000 dispatches):
`Executor::run` runs 39,000 more instructions, one per dispatch, 0.3% of
its own 11.6 million and 0.003% of the program's 1.21 billion. The capture
tool tests one pointer per run slice.

## Tests

`test_gdb_stub`: the packet layer (checksums, framing, escapes, the
reader's events, the x87 tag word), a session over TCP against a guest loop
on the Executor (target description, breakpoint, registers, single step,
memory, a register write, continue to the end), Ctrl-C and `k`, and a
refused attach. `gdb_stub_client` (ctest, with Python) drives
`test_gdb_stub --serve` from `tools/gdb_stub_check.py`, and gdb itself when
it is installed. `tools/gdb_stub_check.py --port N` runs the same checks
against `xermu_capture --gdb N`: it lets the guest run for 3 s, interrupts
it and sets its breakpoint where the guest stood.
