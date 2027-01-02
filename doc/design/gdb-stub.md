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
`XERMU_BREAK` / `XERMU_WATCH` (one owner of the Executor's hooks). It waits
for a debugger before the first step; the guest then stops at the first
instruction it runs. The guest stops inside the Executor's run loop
(`Executor::debug_break` for an attach or Ctrl-C), where the context is the
running thread's, so what the debugger writes stays (under HLE the thread's
slot is saved after the run). A stop that a whole slice does not reach,
because no instruction runs (under HLE while the launch XBE still loads),
is taken between slices instead, with the current thread's saved context
loaded for it and saved after it (`GdbStub::on_slice_stop`); either way
the run loop waits, and no step budget runs out while the guest is
stopped. While the guest is stopped, device time stops
with the CPU (see
[cpu-jit.md](cpu-jit.md#214-guest-time)); wall time still passes, so leave
`--time-limit` at 0.

## What it serves

| Packets | What |
|---|---|
| `qSupported`, `qXfer:features:read` | an i386 target description: general registers, EIP, EFLAGS, segment selectors, x87 (ST0-7, control registers), SSE (XMM0-7, MXCSR) |
| `g` `G` `p` `P` | registers. The x87 and SSE state go through the FXSAVE image (`save_fpu_state` / `load_fpu_state`); the tag word is converted from the abridged form. Segment selectors are read only (a write must leave them as they are), and so is EFLAGS.TF (the guest's); an MXCSR with bits outside MXCSR_MASK is refused (FXRSTOR would fault) |
| `m` `M` | guest virtual memory through a page walk without side effects (no TLB fill, A/D bits or CR2); RAM only, so a debugger read never reaches a device. A write into a code page drops its traces (`prepare_host_write`) |
| `Z0` `z0` | software breakpoints as Executor hooks: a trace ends before a hooked EIP. No `INT3` is written into guest code. Changes are applied once when the guest resumes, so gdb's remove/insert round at every stop costs nothing |
| `c` `s` | continue; single step (`Executor::debug_step`: the next instruction runs alone with interrupts held, as QEMU's single step does, and the stub gets control at the boundary after it; no #DB, the guest sees nothing). A fault the instruction raises, or a page fault on its fetch, stops at the handler. A run does not end at its step limit while a step is pending, and a step that cannot run (a bad jump, a trace that cannot be built) stops where it stands. Resuming from a breakpoint steps off it first. Under HLE, where threads switch between runs, a step runs when the thread it stopped in stands where it stopped (same EIP and ESP), in its own run, not an ISR's or a DPC's on its stack, and not inside a kernel APC delivered first; the stub hooks that address while the step waits, and other threads pass it. A continue from a breakpoint runs its instruction once when that thread next stands there: at once, or after a switch or a kernel APC delivered first; other threads stopping first do not cancel it, nor does gdb stepping another thread off the same breakpoint (the address stays hooked while the continue waits; only a continue with the breakpoint removed ends it, or the thread running through it while it is removed), and other threads and ISRs reaching the breakpoint meanwhile stop there. The thread is recognised by its EIP and ESP, so a kernel APC on its stack that reaches the breakpoint stops there (by design; no test covers it yet). A step or a continue armed in a run that ends before its instruction runs (at an exit address) is dropped at the run's end (`Executor::debug_step_dropped`) and waits the same way; no single step or breakpoint bypass outlives the run. A step still waiting when the title relaunches stops at the new image's first instruction |
| Ctrl-C | seen between run slices; the guest stops at its next instruction (SIGINT). Under HLE, when no thread runs (all wait), the stop waits for the next one that does |
| `?` `k` `D` `H` `T` `qC` `qAttached` `qfThreadInfo` | stop reason, kill (ends the run: `end=gdb-kill`), detach (breakpoints removed, the guest runs on), one thread |
| `qRcmd` | gdb's `monitor CMD`: the host's commands (`GdbStub::monitor`), below. The reply is the command's output (hex), or `OK` |

Not yet: watchpoints (`Z2`-`Z4`; the Executor's write watches report a store
mid-trace, so the stop would come a few instructions late), HLE threads as
gdb threads, the stub in the Xermu frontend.

## Monitor commands

For short round trips while debugging, `xermu_capture` takes save states
through gdb's `monitor` command (save-states.md; rolling snapshots:
`--snapshot-every`, frontend/snapshots.hpp):

| Command | What |
|---|---|
| `monitor save-state FILE.xsav` | save the machine at the end of the current step; the guest then stops |
| `monitor load-state FILE.xsav` | load a state into the running machine at the end of the current step; the guest then stops there |
| `monitor snapshots` | the rolling snapshots in the snapshot folder: name, guest time, when written, size |
| `monitor help` | these |

```text
(gdb) monitor save-state before.xsav
save-state .../snapshots/before.xsav: queued; it runs at the end of the current step (continue: the guest stops again after it)
(gdb) continue
save-state: saved .../snapshots/before.xsav at guest 12.345 s (4123456 bytes)
Program received signal SIGTRAP
...
(gdb) monitor load-state before.xsav
(gdb) continue
load-state: loaded .../snapshots/before.xsav: guest 12.345 s
Program received signal SIGTRAP
```

- **When.** A state is taken between two run steps (the core's rule: no ISR or
  DPC running, the HLE threads' contexts in their slots), while the debugger
  stops the guest inside a run. So the command is queued, and runs when the
  debugger continues and the current step ends; the host then prints the
  result to gdb's console (an `O` packet) and stops the guest between the
  slices (`GdbStub::stop_now`), where `stepi` and `continue` go on as usual.
  A save the GPU's lag model is not settled for is tried again after the next
  step, as `--save-state-at` does.
- **Breakpoints.** The core refuses states while host hooks are set on guest
  code; the debugger's breakpoints are not the guest's, so the stub takes
  them out of the executor around a save or load (`lift_hooks`,
  `restore_hooks`) and puts them back. A load drops every translation and the
  steps and continues in flight (`attach` again); breakpoints stay.
- **Load in place.** The state goes into the running machine
  (`save_state_load`), so its key must match this run's: the same title,
  settings and boot time (a state of this run, or of one with the same
  `XERMU_BOOT_TIME`), and the hard disk as it was at the save. Refused while an
  input script replays or input is recorded (they follow the run's time).
  After a load, `--capture-every-ms` and the rolling snapshots go on from the
  state's time.
- **Files.** A name resolves inside the snapshot folder only (`--snapshot-dir`,
  default `<--out>/snapshots`): a relative name, or an absolute path inside it;
  it must end in `.xsav`, and `..` or a link or junction below the folder is refused
  (`resolve_state_path`). The stub listens on 127.0.0.1 with no
  authentication, so it must not write or read files elsewhere.
- Save states themselves: HLE boots only; the guest kernel and BIOS boots
  are refused with the core's reason.

## Known limits

- A thread keeps one continue. Any stop of it before it is back at the
  breakpoint (Ctrl-C, or another breakpoint inside a kernel APC on its
  stack) ends that continue, so the breakpoint reports once more when the
  thread returns to it.
- A continue is matched by thread, EIP and ESP. An APC on the thread's
  stack that reaches the breakpoint with the same ESP would use it up;
  the APC's return address on the stack makes that impossible for the
  routine's own frame.

## Cost when off

The debugger's step shares the byte of rare boundary work
(`boundary_flags_`) that the guest's trap flag and the STI shadow use. Per
dispatch, the run loop tests that byte once more than before (a branch
that is never taken while nothing is pending), where it used to test it
and read the guest's TF. Measured with callgrind on
`test_runner --generic bench/switch.bin` (39,000 dispatches):
`Executor::run` runs 39,000 more instructions, one per dispatch, 0.3% of
its own 11.6 million and 0.003% of the program's 1.21 billion. The other
debugger checks sit on rare paths: the step limit, an exit request, a
pending interrupt, a fetch page fault, the end of a run. The capture tool
tests one pointer per run slice.

Blocking waits (for a debugger, for a packet) wake every 100 ms to look at
`stop_requested()`, so SIGTERM or Ctrl+C ends the capture cleanly while the
guest is stopped. Sends do not raise SIGPIPE (`MSG_NOSIGNAL`,
`SO_NOSIGPIPE`). On Windows the port is bound with `SO_EXCLUSIVEADDRUSE`.
A packet longer than the advertised PacketSize gets E01 (a NAK would
only make gdb send it again, or, without acks, wait). After its last reply
(`D`, `k`, the end) the stub lets the client close first, waiting up to
0.5 s, so the TIME_WAIT is the client's and the port can be bound again at
once.

## Tests

`test_gdb_stub`: the packet layer (checksums, framing, escapes, the
reader's events, the x87 tag word), a session over TCP against a guest loop
on the Executor (target description, breakpoint, registers, single step,
memory, register writes including a refused MXCSR, continue to the end),
Ctrl-C and `k`, a refused attach, an attach while no instruction runs (the stop holds the run loop), a step and a continue dropped at a run's end with a kernel APC delivered first in the thread's next run (the APC runs alone, then the instruction), a stop between slices showing and keeping the thread's saved registers, an oversized packet, a step and a
continue from a breakpoint with an interrupt pending (the step runs the
instruction, the ISR stops at the breakpoint too), a step whose fetch
page-faults (it stops at the handler), a step to a bad jump, and two
threads switched between runs with an ISR run before each (a resume at the
end of a run waits for the thread's own run; the other thread stops at the
breakpoint meanwhile, and the first still runs the instruction afterwards,
also when an APC runs before it; it also survives gdb stepping the other thread off the same breakpoint), the same with the other thread's run starting at the breakpoint while the first's continue is still armed, a step armed at a run's end that another thread's continue off a breakpoint would have overwritten, a step and a continue armed at a run's end whose thread's next run starts at the breakpoint (the step is answered, the continue runs it once), and a step waiting over a relaunch. `gdb_stub_client` (ctest, with Python) drives
`test_gdb_stub --serve` from `tools/gdb_stub_check.py`, and gdb itself when
it is installed. `tools/gdb_stub_check.py --port N` runs the same checks
against `xermu_capture --gdb N`: it lets the guest run for 3 s, interrupts
it and sets its breakpoint where the guest stood. `test_gdb_stub` also
checks `qRcmd` (the output in hex, `OK`, bad hex). The monitor commands are
checked in `save_state_runs` (tools/save_state_test.py, M): a save at attach
with a breakpoint set, `snapshots`, refused paths, and a load of another
run's snapshot into the running process, whose later save is byte-identical
to that run's.
