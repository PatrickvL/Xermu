# Using the CPU core as a library

Xermu's CPU core builds as the static library `xermu_cpu`, usable without
the rest of the emulator: through its own `xermu::Cpu` interface, or through
`xermu_lib86cpu`, a drop-in for lib86cpu users such as
[nxbx](https://github.com/ergo720/nxbx).

## The `xermu::Cpu` interface

The public interface is [include/xermu/cpu.hpp](../../include/xermu/cpu.hpp):

- guest RAM, MMIO and port I/O callbacks;
- interrupt and tick hooks;
- register access;
- `run()` / `request_exit()`.

```cmake
add_subdirectory(external/Xermu)        # only the libraries are built when not top level
target_link_libraries(my_emulator PRIVATE xermu_cpu)
```

```cpp
xermu::Cpu cpu({xermu::MemoryMode::handlers});
cpu.add_mmio(0xFE000000, 0x1000, my_read, my_write, &my_device);
cpu.load(0x1000, code, code_size);
xermu::Registers r = cpu.registers();
r.eip = 0x1000;
cpu.set_registers(r);
cpu.run();
```

`xermu::Config` selects the RAM size (a multiple of 64 KB, up to 256 MB) and
the memory mode:

- `fastmem` (default): guest RAM and MMIO share one 4 GB host address window,
  and MMIO is handled through host page faults;
- `handlers`: every guest memory access calls into the core, which serves RAM
  directly and everything else through the callbacks. Slower, but needs no
  host address-space tricks.

[examples/hello_cpu.cpp](../../examples/hello_cpu.cpp) is a complete small
machine. Breaking changes to this interface or to the lib86cpu shim bump
the major version (tags follow Semantic Versioning, `vMAJOR.MINOR.PATCH`).

## Using Xermu from nxbx (lib86cpu shim)


Xermu provides lib86cpu's API as the `xermu_lib86cpu` library, so nxbx (or
any other lib86cpu user) can run on Xermu's CPU core without source changes
for the functions it uses.

### Building against the shim

Replace lib86cpu in the build with Xermu:

```cmake
add_subdirectory(import/Xermu)          # builds only the libraries when not top level
target_link_libraries(nxbx PRIVATE xermu_lib86cpu)
```

`xermu_lib86cpu` puts `include/lib86cpu-compat` on the include path, which
provides `lib86cpu.hpp`.  Remove lib86cpu's own include directory so the two
headers do not clash.  The core needs a C++20 compiler and Zydis (fetched
automatically); the frontend and tests are off by default in a subproject.

### What maps to what

| lib86cpu | Xermu |
|---|---|
| `cpu_new(ramsize, ...)` | Creates a CPU with `ramsize` bytes of RAM at physical 0 (a multiple of 64 KB, up to 256 MB).  `ram_alignment` is ignored. |
| `cpu_run_until` / `cpu_set_timeout` / `cpu_exit` | Same semantics; a halted CPU waits on the interrupt line until the timeout. |
| `get_regs_ptr` + `cpu_sync_state` | lib86cpu's `regs_t`, including the x87 (`fr`/`ftags` by physical register, as in lib86cpu) and SSE registers; applied by `cpu_sync_state` and before `cpu_run_until`, written back afterwards. |
| `hook_add` / `hook_remove` / `trampoline_call` | A host function runs instead of the guest function at the hooked address; it can run the original through `trampoline_call`. Adding or removing a hook drops all translated code. |
| `mem_init_region_io` | MMIO (`io_space == false`) or port I/O; `update` 1/2 replace the handlers of an existing region. Missing widths are synthesised from narrower handlers. |
| `mem_init_region_alias` | The Xbox RAM aliases run at RAM speed (they are applied in page walks); other aliases forward through a region. |
| `mem_init_region_rom` | A read-only copy of the buffer outside RAM; writes are ignored, code can run from it. |
| `mem_destroy_region` | Removes an I/O, ROM or alias region by start address. |
| `cpu_take_snapshot` / `cpu_restore_snapshot` | Full CPU state plus RAM.  The `state` blob is opaque and only valid for the same Xermu build. Restoring drops all translated code. |
| `register_log_func` | One complete line per call, as `(level, 1, "%s", line)`. |

### Not provided

* The debugger (`CPU_DBG_PRESENT` is ignored with a warning), A20 gating,
  suspend/resume.
* RAM regions other than the one created by `cpu_new`; aliases or ROM inside
  RAM.
* Non-flat segmentation: only the FS and GS hidden bases may be non-zero.

### Behavioural notes

* The CPU runs as a generic machine (`Executor::xbox == false`): no Xbox spin
  heuristics or built-in RAM mirror; the machine layout comes entirely from
  the `mem_init_region_*` calls.  Loops are linked with an iteration budget, so
  `cpu_exit`, timeouts and interrupts are still serviced promptly.
* Writes into guest code pages made through the memory API or device DMA are
  detected (the pages are write-protected) and invalidate the affected code.
* Several CPUs may exist in one process; each has its own code cache and
  address window.

### Threads

One thread runs the CPU (`cpu_run_until`); the I/O handlers, hooks, the
interrupt-vector callback and the log function are called on that thread.
From other threads (device, timer, UI threads) you may call:

* `cpu_raise_hw_int_line` / `cpu_lower_hw_int_line`, `cpu_exit` and
  `cpu_set_timeout`;
* the `mem_read_block_*` / `mem_write_block_*` / `mem_fill_block_*` functions
  for RAM, e.g. DMA.  A write into a page with translated code lifts the page's
  write protection at once; the CPU thread drops the stale code at its next
  trace boundary (within one trace).  As on real hardware, a write racing the
  CPU's *first* fetch of that code may or may not be seen by it.

Everything else (region setup and removal, `tlb_invalidate`, hooks,
snapshots, `get_regs_ptr` / `cpu_sync_state`) must be called on the CPU
thread or while no `cpu_run_until` is running.  Port and MMIO handlers called
from other threads through `io_*` / `mem_*` functions run on those threads.

### Debugging: instruction trace

Set `XERMU_INSN_TRACE` in the environment before the CPU is created (or call
`xermu::Cpu::set_insn_trace` while it is not running).  Lines go to the log
handler at `LogLevel::info` (prefix `[insn]`), so raise the log level too.

- `translate`: each instruction once, when it is translated (what lib86cpu
  printed).  Instructions the Pentium III lacks are marked `#UD`.
- `execute`: every executed instruction, with the registers before it.  Each
  instruction runs as its own trace without block linking, which makes it
  slow, and the Xbox spin-loop heuristics do not fire.  Use it to find where
  the guest loops.

Configure with `-DXERMU_DISASM=ON` to format operands in Intel syntax (this
builds Zydis' formatter).  Without it each line shows the address, the
instruction bytes and the mnemonic.

See `src/tests/test_lib86cpu_compat.cpp` for usage of each function.
