# Guided Executor

A JIT-based x86-32 CPU emulator targeting original Xbox (Pentium III / NV2A)
hardware, running on x86-64 hosts. Guest instructions execute almost natively —
only privileged and memory-sensitive instructions are rewritten. Host registers
*are* guest registers, with surgical interception points.

The goal is full Xbox emulation: boot the BIOS, load XBE executables, emulate
the NV2A GPU, APU, and all system peripherals — enough to run the Xbox Dashboard
and retail games.

## How It Works

1. **Decode** — Zydis decodes guest 32-bit x86 instructions from guest RAM
2. **Classify** — Each instruction is categorized: clean, memory, privileged, or
   trace terminator
3. **Emit** — Clean instructions are copied verbatim; memory instructions get an
   inline fastmem/MMIO dispatch sequence; terminators produce trace exit stubs
4. **Execute** — An assembly trampoline loads guest registers into host registers,
   calls the JIT'd trace, and saves them back

A 4 GB fastmem window covers the full 32-bit guest physical address space.
RAM is mapped at `[0, RAM size)` (128 MB for the Xbox, plus its RAM mirror at
`0x0C000000`); MMIO ranges are left inaccessible and caught
by a fault handler (a VEH on Windows, signal handlers on Linux) that decodes the faulting instruction and dispatches to
the appropriate device emulator. Clean memory accesses go through
`[R12 + R14]` (~3 cycle overhead).

## Project Structure

```
├── CMakeLists.txt                Build config (FetchContent deps, NASM tests)
├── README.md
├── doc/
│   ├── DESIGN.md                 CPU core design
│   ├── XBOX_MACHINE.md           Xbox devices, loaders and kernel modes (notes)
│   ├── PROGRESS.md               Step-by-step development log
│   └── NV2A_Emulation_Vulkan.md  NV2A GPU emulation design notes
├── data/
│   ├── xbox5838.bin              Xbox BIOS ROM (256 KB)
│   └── xbox dash orig_5960/      Dashboard XBE + assets
└── src/
    ├── main.cpp                  BIOS boot / XBE loader entry point
    ├── cpu/                      Intel Pentium III Coppermine JIT engine
    │   ├── context.hpp           GuestContext struct, register indices, StopReason
    │   ├── platform.hpp          OS memory (4 GB fastmem window, RWX slabs)
    │   ├── mmio.hpp              MMIO region dispatch table
    │   ├── code_cache.hpp        32 MB executable slab allocator
    │   ├── trace.hpp             Trace struct, TraceCache hash table
    │   ├── x64.hpp               Typed x86-64 encoder (checked against Zydis by test_x64)
    │   ├── emitter.hpp           Emitter, EA synthesis, guest access paths, memory rewriter
    │   ├── trace_builder.hpp     TraceBuilder, TraceArena, SharedStubs
    │   ├── trace_builder.cpp     Decode → flag liveness → emit loop
    │   ├── emit_handlers.cpp     Per-instruction emit handlers
    │   ├── trace_exits.cpp       Branch, CALL, RET and LOOP/JECXZ exits
    │   ├── shared_stubs.cpp      MMIO helpers, exception exit, indirect branch cache stub
    │   ├── insn_dispatch.hpp     Per-instruction emit handlers (386–SSE)
    │   ├── jit_helpers.hpp       Declarations for extern "C" JIT slow-path helpers
    │   ├── jit_helpers.cpp       MMIO dispatch, VA translation, ESP/string helpers
    │   ├── executor.hpp          Executor struct, I/O dispatch, HLE callback
    │   ├── executor.cpp          Run loop, interrupt delivery, SMC, block linking
    │   ├── privileged.cpp        Privileged instruction emulation (HLT, IN/OUT, …)
    │   ├── fault_handler.cpp     Fastmem/SMC/#DE/#UD faults, MMIO hot-patching (VEH + POSIX signals)
    │   ├── fault_handler.hpp     Fault handler interface + global executor pointer
    │   └── dispatch_trace.asm    MASM x86-64 trampoline (MSVC)
    ├── xbox/                     Xbox hardware device emulation
    │   ├── xbox.hpp              Umbrella header — includes all device headers
    │   ├── address_map.hpp       Physical address map definitions
    │   ├── setup.hpp             Hardware init (PCI, MMIO ranges, RAM mirrors)
    │   ├── nv2a.hpp              NV2A GPU register emulation
    │   ├── nv2a_thread.hpp       NV2A PGRAPH command processor thread
    │   ├── pgraph.hpp            PGRAPH state shadow + register dispatch
    │   ├── apu.hpp               APU (audio) register emulation
    │   ├── flash.hpp             Flash ROM controller
    │   ├── ide.hpp               IDE/ATA disk controller
    │   ├── usb.hpp               USB OHCI host controller
    │   ├── smbus.hpp             SMBus controller (SMC, EEPROM, video encoder)
    │   ├── pic.hpp               Dual 8259 PIC emulation
    │   ├── pit.hpp               8254 PIT timer
    │   ├── ac97.hpp              AC'97 controller (ACI)
    │   ├── pci.hpp               PCI config space
    │   ├── pe_loader.hpp         Win32 PE loader (for testing with native PEs)
    │   ├── ram_mirror.hpp        RAM mirror/tiling logic
    │   ├── misc_io.hpp           Miscellaneous I/O ports
    │   ├── nboxkrnl_boot.hpp     nboxkrnl PE loader and page table setup
    │   ├── nboxkrnl_host.hpp     Host I/O port protocol (0x200–0x210)
    │   ├── nboxkrnl_io.hpp       Async file I/O system for nboxkrnl
    │   ├── nboxkrnl_paths.hpp    Disk partition and XBE path setup
    │   ├── nboxkrnl_keys.hpp     EEPROM key configuration
    │   └── hle/                  Xbox kernel HLE (High-Level Emulation)
    │       ├── bootstrap.hpp     Shared boot logic, auto-detect, scan_boot_files
    │       ├── xbe_loader.hpp    XBE file parser, section loader, thunk resolver
    │       └── hle_kernel.hpp    Kernel ordinal handler (~150 stubs), XbeHeap
    ├── gpu/                      NV2A GPU rendering (Vulkan)
    │   ├── nv2a_vk_renderer.cpp  Vulkan renderer: swapchain, push buffer, scanout
    │   ├── nv2a_shaders.hpp      GLSL→SPIR-V compilation, pipeline creation
    │   ├── gen_shader_inc.cmake  CMake script: wraps .glsl as C++ raw string literals
    │   └── shaders/              GPU shaders (compute + vertex + fragment)
    │       ├── pushbuf_parse.comp.glsl   NV2A push buffer parser (compute)
    │       ├── nv2a_draw.vert.glsl       NV2A vertex transform
    │       ├── nv2a_draw.frag.glsl       NV2A fragment shader
    │       ├── scanout.vert.glsl         Framebuffer scanout (fullscreen tri)
    │       └── scanout.frag.glsl         Framebuffer scanout (color decode)
    └── tests/
        ├── harness.inc           NASM test macros (ASSERT_EQ, PASS, etc.)
        ├── test_runner.cpp       Test runner: loads .bin, runs in JIT, checks exit
        ├── test_pe_loader.cpp    PE loader unit test
        ├── test_pgraph.cpp       PGRAPH state unit test
        ├── test_nboxkrnl_boot.cpp  nboxkrnl PE loading and page table tests
        ├── test_nboxkrnl_e2e.cpp   nboxkrnl end-to-end boot test
        ├── test_nboxkrnl_io.cpp    nboxkrnl async I/O system tests
        ├── test_nboxkrnl_keys.cpp  EEPROM key loading tests
        ├── test_nboxkrnl_paths.cpp Partition and path setup tests
        ├── test_nboxkrnl_ports.cpp Host I/O port protocol tests
        └── *.asm                 50+ NASM test files (ALU, FPU, SSE, MMIO, HLE, …)
```

## Building

Requires CMake ≥ 3.21 and a C++20 compiler (MSVC, GCC, or Clang). All library
dependencies are fetched automatically via FetchContent. NASM is required for
assembling test binaries. A Vulkan-capable GPU is required at runtime.

```bash
cmake -B build -A x64 -DNASM_EXECUTABLE="C:/tools/nasm/nasm-2.16.03/nasm.exe"
cmake --build build --config Release
```

On Linux / macOS (GCC or Clang):
```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

## Running

### Self-test
```
./build/Release/xermu
```

### Test suite (52 tests)
```bash
ctest --test-dir build -C Release -LE known-failure --output-on-failure
```

Tests cover: ALU, FPU, SSE, memory, flow control, string ops, segments, paging,
interrupts, privileged instructions, Xbox hardware (PIC, PIT, SMBus, NV2A GPU,
APU, IDE, USB, Flash, AC'97, PCI, PFIFO, PCRTC, PRAMDAC, PVIDEO, PBUS),
HLE kernel stubs, fastmem, block linking, and more.

### Benchmarks
`bench/*.asm` holds small guest workloads (integer loop, memory loop with and
without paging, REP MOVS, calls, PUSH/POP, indirect jumps, x87, MMIO).
`tools/bench.py` runs them and reports median run times, or compares builds:
```bash
tools/bench.py build/test_runner                      # one build
tools/bench.py old/test_runner build/test_runner      # speed-up of the second
```
Run nothing else that loads the machine at the same time.

### Xbox Dashboard (XBE)
```
./build/Release/xermu data/xbox\ dash\ orig_5960/xboxdash.xbe
```

In nboxkrnl mode, the dashboard boots through the replacement kernel with full
NV2A GPU emulation. In HLE mode, it executes 305+ kernel calls with zero
unhandled ordinals.

### Boot Modes

Xermu supports four boot modes with automatic fallback:

| Mode | Description | Required Files |
|------|-------------|----------------|
| **nboxkrnl** | XBE runs under the nboxkrnl replacement kernel | `nboxkrnl.exe` + XBE |
| **LLE Kernel** | XBE runs with real `xboxkrnl.exe` (HLE fallback for missing exports) | `xboxkrnl.exe` + XBE |
| **LLE BIOS** | Full low-level boot from BIOS ROM through reset vector | BIOS ROM (+ optional MCPX) |
| **HLE** | XBE runs with high-level emulated kernel stubs | Dashboard XBE |

**nboxkrnl mode** (preferred): Loads the [nboxkrnl](https://github.com/ergo720/nboxkrnl)
replacement kernel as a Native PE into guest RAM. nboxkrnl implements Xbox
kernel exports natively, communicating with the host via I/O ports (0x200–0x210)
for file I/O, debug output, and timing. No HLE stubs are used.

**LLE Kernel mode**: Loads the real `xboxkrnl.exe` as a PE image into guest RAM.
XBE kernel thunks are resolved against the kernel's export table, so function
calls execute real kernel code. Exports not found in the PE fall back to HLE
stubs automatically.

**LLE BIOS mode**: Boots from the BIOS reset vector (`0xFFFFFFF0`), going
through real-mode init and protected-mode transition. Requires a BIOS ROM dump;
an MCPX boot ROM is optional.

**HLE mode**: Kernel calls are intercepted via `INT 0x20` stubs and
handled in C++. Fastest to set up — only needs an XBE file.

### Auto-Detect Boot Cascade

When no explicit boot mode flags are given, both `xermu` and `test_runner`
automatically scan `data/` for available files and try boot methods in
priority order:

1. **nboxkrnl** — if `nboxkrnl.exe` + dashboard XBE found
2. **BIOS LLE** — if a BIOS ROM is found
3. **HLE** — if a dashboard XBE is found

This means placing `nboxkrnl.exe` in `data/` is sufficient to boot the
dashboard — no flags needed.

#### Command-line usage

```bash
# Auto-detect (nboxkrnl → BIOS → HLE) — no flags needed if files are in data/
./build/Release/xermu
./build/Release/xermu data/xbox\ dash\ orig_5960/xboxdash.xbe

# Explicit nboxkrnl mode
./build/Release/xermu --nboxkrnl data/nboxkrnl.exe data/xbox\ dash\ orig_5960/xboxdash.xbe

# LLE Kernel mode — XBE with real xboxkrnl.exe
./build/Release/xermu --kernel data/xboxkrnl.exe data/xbox\ dash\ orig_5960/xboxdash.xbe

# LLE BIOS mode
./build/Release/xermu --bios data/xbox5838.bin [--mcpx data/mcpx_1.0.bin]

# Headless test runner (also supports auto-detect)
./build/Release/test_runner data/xbox\ dash\ orig_5960/xboxdash.xbe
./build/Release/test_runner --nboxkrnl data/nboxkrnl.exe data/xbox\ dash\ orig_5960/xboxdash.xbe
./build/Release/test_runner --xbox --kernel data/xboxkrnl.exe data/xbox\ dash\ orig_5960/xboxdash.xbe
./build/Release/test_runner --bios data/xbox5838.bin [--mcpx data/mcpx_1.0.bin]
```

### Auto-Detection of ROM and System Files

The GUI automatically scans for known files on startup. Place files in the
`data/` directory and they will be detected:

| File | Searched paths |
|------|---------------|
| nboxkrnl | `data/nboxkrnl.exe`, `data/nboxkrnl/nboxkrnl.exe` |
| Dashboard XBE | `data/xbox dash orig_5960/xboxdash.xbe`, `data/xboxdash.xbe`, `data/dashboard/xboxdash.xbe` |
| BIOS ROM | `data/bios.bin`, `data/xbox5838.bin`, `data/xbox5960.bin`, `data/xbox4627.bin`, `data/complex_*.bin`, `data/xboxrom.bin` |
| MCPX ROM | `data/mcpx_1.0.bin`, `data/mcpx_1.1.bin`, `data/mcpx.bin` |
| Kernel PE | `data/xboxkrnl.exe`, `data/xboxkrnl_5838.exe`, `data/xboxkrnl_5960.exe` |

When detected, the auto-boot cascade selects the best available mode
automatically. nboxkrnl is preferred when present.

## Current Status

**JIT engine:**
- Trace building with Zydis decode (IA-32 mode)
- Verbatim copy of clean instructions (with INC/DEC re-encoding for x64)
- Inline fastmem dispatch for all MOV sizes (8/16/32-bit)
- 4 GB fastmem window with VEH-based MMIO fault handling
- PUSH/POP, CALL, RET (including RET imm16), JMP, all Jcc
- High-byte register (AH/CH/DH/BH) memory access via C helpers
- Block linking with trace cache and SMC page-version validation
- Cross-platform: GCC/Clang (inline asm) and MSVC (MASM)

**Xbox hardware emulation:**
- NV2A GPU: PMC, PCRTC, PTIMER, PRAMDAC, PVIDEO, PBUS, PFIFO, PGRAPH shadow
- NV2A Vulkan renderer: compute-shader push buffer parser, indirect draws, scanout
- APU with voice processor registers
- IDE/ATA with DMA support
- USB OHCI host controller
- Flash ROM controller with command sequences
- Dual 8259 PIC, 8254 PIT, AC'97 controller
- SMBus (SMC, EEPROM, video encoder)
- PCI configuration space
- Full Xbox physical address map with RAM mirrors

**HLE kernel (xboxkrnl.exe):**
- 60+ stubbed kernel exports covering memory, threading, sync, I/O, HAL, Rtl
- HLE stub architecture: stubs at 0x80000, INT 0x20 intercept for dispatch
- Kernel data exports (KeTickCount, XboxHardwareInfo, etc.) at 0x81000
- KPCR/KTHREAD structures for TLS and exception handling
- XBE section loading with kernel thunk patching

See [doc/DESIGN.md](doc/DESIGN.md) for the CPU core design,
[doc/XBOX_MACHINE.md](doc/XBOX_MACHINE.md) for the Xbox machine,
and [doc/PROGRESS.md](doc/PROGRESS.md) for the development log.

## Dependencies

| Dependency | Version | Source | License |
|------------|---------|--------|---------|
| [Zydis](https://github.com/zyantific/zydis) | v4.1.0 | FetchContent | MIT |
| [SDL3](https://github.com/libsdl-org/SDL) | 3.2.14 | FetchContent | Zlib |
| [ImGui](https://github.com/ocornut/imgui) | v1.91.8 | FetchContent | MIT |
| [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers) | 1.4.313.0 | FetchContent | Apache-2.0 |
| [volk](https://github.com/zeux/volk) | latest | FetchContent | MIT |
| [glslang](https://github.com/KhronosGroup/glslang) | 15.2.0 | FetchContent | BSD-3-Clause |
| [NASM](https://www.nasm.us/) | ≥ 2.16 | External | BSD-2-Clause |

All library dependencies are fetched and built automatically by CMake. NASM is
only needed for assembling test binaries. The code emitter is hand-rolled byte
sequences — no external assembler at runtime.

## Using the CPU core as a library

The CPU core builds as the `xermu_cpu` static library, with its public
interface in [include/xermu/cpu.hpp](include/xermu/cpu.hpp) (`xermu::Cpu`:
guest RAM, MMIO and port I/O callbacks, interrupt and tick hooks, register
access, `run()` / `request_exit()`).  When Xermu is added with
`add_subdirectory()` or `FetchContent`, only Zydis is fetched: the frontend
and the tests are off unless `XERMU_BUILD_FRONTEND` / `XERMU_BUILD_TESTS` are
set.

```cmake
add_subdirectory(external/Xermu)
target_link_libraries(my_emulator PRIVATE xermu_cpu)
```

`xermu::Config` selects the guest RAM size (a multiple of 64 KB up to
256 MB, default 128 MB) and the memory mode: `fastmem` (default; guest RAM and
MMIO in one 4 GB host address window, MMIO handled through host page faults)
or `handlers` (RAM accesses checked inline, everything else through the MMIO
callbacks; no address-space tricks).  Xbox-specific behaviour (RAM aliases in page walks, spin-loop
heuristics) is off unless `Config::xbox` is set.

```cpp
xermu::Cpu cpu({xermu::MemoryMode::handlers});
cpu.add_mmio(0xFE000000, 0x1000, my_read, my_write, &my_device);
cpu.load(0x1000, code, code_size);
xermu::Registers r = cpu.registers();
r.eip = 0x1000;
cpu.set_registers(r);
cpu.run();
```

[examples/hello_cpu.cpp](examples/hello_cpu.cpp) is a complete small machine
(a console port, an MMIO timer with an interrupt, a guest that prints, sleeps
in HLT and takes interrupts); it builds with `XERMU_BUILD_EXAMPLES` (on for a
top-level build) and runs as the `example_hello` test.  `request_exit()` and
`load()` may be called from other threads while `run()` executes; everything
else belongs to the thread that calls `run()`.

For emulators written against lib86cpu (such as nxbx), the `xermu_lib86cpu`
library offers lib86cpu's API on top of the core: put
`include/lib86cpu-compat` on the include path instead of lib86cpu's
`include/` and link `xermu_lib86cpu`.  It covers the calls nxbx uses (CPU
lifetime, `cpu_run_until` with microsecond timeouts, the interrupt line and
vector callback, RAM/ROM/alias/I/O regions with 8/16/32-bit handlers,
`regs_t` with FPU/SSE, block memory access, snapshots, hooks, logging); the
debugger is not provided.  See [doc/NXBX_INTEGRATION.md](doc/NXBX_INTEGRATION.md)
and the header for the details.

Supported hosts are x86-64 Windows and Linux.

## License

Xermu is licensed under the GNU General Public License v3.0 or later —
see [LICENSE](LICENSE).

Third-party dependencies keep their own licences (see the table above).
