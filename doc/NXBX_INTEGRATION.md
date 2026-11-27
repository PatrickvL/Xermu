# Using Xermu from nxbx

Xermu provides lib86cpu's API as the `xermu_lib86cpu` library, so nxbx (or
any other lib86cpu user) can run on Xermu's CPU core without source changes
for the functions it uses.

## Building against the shim

Replace lib86cpu in the build with Xermu:

```cmake
add_subdirectory(import/Xermu)          # builds only the libraries when not top level
target_link_libraries(nxbx PRIVATE xermu_lib86cpu)
```

`xermu_lib86cpu` puts `include/lib86cpu-compat` on the include path, which
provides `lib86cpu.hpp`.  Remove lib86cpu's own include directory so the two
headers do not clash.  The core needs a C++20 compiler and Zydis (fetched
automatically); the frontend and tests are off by default in a subproject.

## What maps to what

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

## Not provided

* The debugger (`CPU_DBG_PRESENT` is ignored with a warning), A20 gating,
  suspend/resume.
* RAM regions other than the one created by `cpu_new`; aliases or ROM inside
  RAM.
* Non-flat segmentation: only the FS and GS hidden bases may be non-zero.

## Behavioural notes

* The CPU runs as a generic machine (`Executor::xbox == false`): no Xbox spin
  heuristics or built-in RAM mirror; the machine layout comes entirely from
  the `mem_init_region_*` calls.  Loops are linked with an iteration budget, so
  `cpu_exit`, timeouts and interrupts are still serviced promptly.
* Writes into guest code pages made through the memory API or device DMA are
  detected (the pages are write-protected) and invalidate the affected code.
* Several CPUs may exist in one process; each has its own code cache and
  address window.

See `src/tests/test_lib86cpu_compat.cpp` for usage of each function.
