# Building, testing and packaging

## Requirements

CMake 3.21 or newer and a C++20 compiler: GCC, Clang or MSVC on x86-64
Linux, FreeBSD or Windows, or Apple Clang on macOS. CMake fetches Zydis,
SDL3, Dear ImGui, the Vulkan headers, volk, glslang and, on Windows and
Linux, SPIRV-Tools (with SPIRV-Headers; its build needs Python 3). NASM is needed only for the
assembly tests; `lld-link` (LLVM) for the guest kernel in `oxkrnl/`.

Running the frontend needs a Vulkan 1.2 driver with
`fragmentStoresAndAtomics` (every desktop driver, lavapipe and MoltenVK);
optional features and their fallbacks are listed in
[nv2a-renderer.md](nv2a-renderer.md#gpu-requirements-and-fallbacks).

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build -LE known-failure --output-on-failure
```

- **Windows**: the Visual Studio generator (`cmake -B build -A x64`) and
  `--config Release`. With Ninja and the tests on, cap the parallel jobs
  (`cmake --build build -j 6`): at Ninja's default job count, measured at 22
  on a 32 GB machine, MSVC ran out of compiler heap (C1060) in the heaviest
  test files.
- **FreeBSD 14** (amd64): base clang, after
  `pkg install cmake ninja pkgconf git nasm vulkan-loader libX11 libXext libXrandr libXcursor libXi libXfixes libXScrnSaver libxkbcommon wayland wayland-protocols evdev-proto`
  (add `llvm19` for `lld-link`).
- **aarch64 Linux**: the tree builds, CMake reports that there is no CPU
  backend, and the tests that run guest code are labelled
  `needs-cpu-backend`. `cmake/toolchains/zig-linux-aarch64.cmake`
  cross-compiles with zig. See [arm64-host.md](arm64-host.md).

### macOS

The JIT generates x86-64 code, so Xermu is an x86-64 program on every Mac:
CMake builds `x86_64` by default, and on Apple silicon the build and the app
run under Rosetta 2 (`softwareupdate --install-rosetta`). The frontend is
`build/Xermu.app`. macOS has no system Vulkan: the app loads MoltenVK from
its `Contents/Frameworks`, or else a Vulkan SDK's loader. Homebrew's
`molten-vk` is arm64 only on Apple silicon and cannot be loaded by an
x86-64 process; use the pinned universal release instead:

```bash
brew install ninja nasm
packaging/macos/fetch-moltenvk.sh "$PWD/moltenvk"
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DXERMU_MOLTENVK="$PWD/moltenvk/libMoltenVK.dylib"
cmake --build build
build/Xermu.app/Contents/MacOS/Xermu --vulkan-info
```

macOS 12 to 14 are the deployment target but untested.

## Options

| Option | Default | Meaning |
|---|---|---|
| `XERMU_BUILD_FRONTEND` | on (top level) | `xermu` frontend and `xermu_capture` (SDL3, ImGui, Vulkan) |
| `XERMU_BUILD_TESTS` | on (top level) | tests and `test_runner` |
| `XERMU_SPIRV_OPT` | on (Windows, Linux) | SPIRV-Tools, to pre-specialise the draw fragment variants (`XERMU_VK_SPECIALIZE`); off: not fetched or built, and the variants go to the driver as built. Off on macOS (MoltenVK translates to MSL, whose compiler folds the constants) |
| `XERMU_BUILD_EXAMPLES` | on (top level) | examples of the public CPU interface |
| `XERMU_WARNINGS_AS_ERRORS` | off | warnings as errors (CI turns it on) |
| `XERMU_DISASM` | off | disassembly in the instruction trace (Zydis formatter) |
| `XERMU_STATIC_RUNTIME` | off | link the C++ runtime statically (release packages) |
| `XERMU_VERSION_OVERRIDE` | (git describe) | version string shown by `xermu --version` and in the window title |

When Xermu is included in another project with `add_subdirectory()`, only
the libraries are built ([cpu-library.md](cpu-library.md)).

## Tests

Suite scores and how to run the hardware-referenced suites:
[testing.md](testing.md).

`ctest -LE known-failure` runs the unit tests, the NASM suites (each in
fastmem and handler mode, the non-Xbox ones also as a generic machine), the
shader conformance tests and the boot tests. Tests that need data you supply
(the kernel test suite, a BIOS) skip without it. Labels: `known-failure`
(listed with reasons in `XERMU_KNOWN_FAILING_TESTS` in `CMakeLists.txt`),
`needs-cpu-backend`, `kernel`. Run them with `XERMU_DEVICE_THREADS=1` and
`=0`. The `no_raw_prints` test keeps raw `printf` / `std::cout` out of
production code (use `xlog`).

CI (`.github/workflows/ci.yml`) builds and tests every push with GCC,
Clang with ASan/UBSan, MSVC, a MinGW build run under Wine, on FreeBSD, and
natively on Linux ARM64; it builds the guest kernel with clang on Linux and
Windows, and renders pages of the nxdk_pgraph_tests disc on lavapipe
(`tools/ci_frames.py`: hardware captures and exact hashes, with the CPU
push buffer parser). The macOS jobs have been switched off since
2026-12-07 (5e5aca4f: the hosted macOS runners kept failing); the
`Release` workflow still builds the macOS package.

## Packages

The `Release` workflow (`.github/workflows/release.yml`) builds test
packages: a Linux `.tar.gz` and AppImage (glibc as new as Ubuntu 24.04's;
the Vulkan driver, display and audio come from the system at run time), a
Windows `.zip` (no other files or runtime needed) and a macOS `.dmg`
(MoltenVK included, signed ad hoc, not notarised;
`.github/workflows/macos-package.yml` starts it on Intel and Apple silicon
runners). Running the workflow by hand produces them as workflow
artifacts; pushing a tag `v*` attaches them to a draft GitHub Release.
Versions follow Semantic Versioning (`vMAJOR.MINOR.PATCH`, optionally with a
pre-release suffix). A package holds `xermu`, the README, the licence and an
empty `data` folder: no kernels, BIOS images or keys.

Publishing releases for end users waits for the project's release bar:
faster than real hardware and fully accurate, so that every title works out
of the box.  How releases and updates would work then: [releases.md](releases.md).

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DXERMU_STATIC_RUNTIME=ON
cmake --build build --target xermu
cd build && cpack          # .tar.gz on Linux, .zip on Windows
```

On macOS, `packaging/macos/make-dmg.sh build/Xermu.app xermu.dmg` signs the
app and makes the disk image, and `packaging/macos/check-app.sh` checks it.

## Headless tools

- `test_runner` runs assembly test binaries or XBEs without a window, using
  the CPU-side GPU command processor:
  `test_runner [--ram 64|128|256] [--run-steps N] game.xbe`.
- `xermu_capture` (also `xermu --headless`) runs a title with the Vulkan
  renderer offscreen and writes native-resolution PNGs:
  `xermu_capture --out dir --capture-at 200,1000 game.xbe`. Scripted
  controller input: `--press` (in steps) or `--press-ms` (in guest
  milliseconds); images at fixed guest times: `--capture-every-ms`;
  `--xkernel` boots oxkrnl; `--guest-seconds` bounds a run. A title slow
  to read (an archive, a title in one, a CHD) is converted first into the
  conversion cache, as the frontend does, and the run boots the converted
  image (a later run finds it there; the conversion is not counted in
  `--time-limit`): `--convert cci|cso|xiso|off` (default cci, or
  `XERMU_CONVERT`; off: read from the source, an archive unpacked into the
  disc cache), `--cci-cache DIR` and `--cci-cache-gb N` (or
  `XERMU_CCI_CACHE`, `XERMU_CCI_CACHE_LIMIT_GB`).
  `--video-modes 480p,720p,1080i,widescreen` sets the console's video
  modes in the EEPROM as the frontend's Video modes setting does (only
  while the EEPROM holds no choice of its own, unless `--video-override`);
  the kernel offers the HD modes with the HDTV AV pack, the default
  `--av-pack`. Images are written at the mode's size (1280x720 at 720p).
  `--raster-from N` is a diagnostic fast-forward: before step N the parser
  only parses and nothing is drawn, so a title that reads rendered surfaces
  or occlusion results may behave differently before step N.
  `--gdb PORT` starts a GDB remote stub on localhost
  ([gdb-stub.md](gdb-stub.md)).
  At log level `debug` the renderer logs a `[host-perf]` line every half
  second: the shares of wall time the GPU ran its submissions, the CPU
  waited for them and the renderer worked, measured on the host (also
  smoothed), the frames presented, the submission depth and budget.
- `test_xkernel_boot` boots oxkrnl headless ([oxkrnl.md](oxkrnl.md#testing)).
- `tools/`: `mkxiso.py` builds disc images from folders; the kernel-suite,
  title and frontend UI test drivers used by ctest; `bench.py`.
- `xermu --ui-script` runs a scripted UI test (hotkeys and menu actions,
  checked against the machine's state) under both kernels.

The headless tools always log to the console.

## Command-line options of `xermu`

| Option | Effect |
|---|---|
| `<title>` | an XBE, a game folder, a disc image or an archive, or a path inside an archive (`set.zip!/Disc 2.iso`) |
| `--xkernel`, `--nboxkrnl`, `--kernel`, `--bios`, `--mcpx`, `--dvd` | boot modes ([kernels.md](kernels.md)) |
| `--hdd <image>` | (BIOS and guest-kernel boots) a raw or qcow2 hard-disk image, written in place; `:memory:` a disk in RAM, dropped at exit |
| `--hdd-format qcow2\|raw` | the persistent disk's format: `retail_disk.qcow2` (default) or `retail_disk.img` |
| `--hdd-dir <dir>` | the hard disk folder (the HLE's partition folders, the persistent disks) |
| `--dashboard <path>` | (repeatable) a folder or archive with dashboards; a hard disk without one gets the chosen version |
| `--import-hdd <disk.qcow2> [<disk.img>]` | convert a qcow2 image into a sparse raw image, then quit |
| `--fullscreen`, `--windowed` | how the window starts |
| `--log-level`, `--log-file`, `--debug` | logging |
| `--config <file>` | another settings file |
| `--headless` | run as `xermu_capture` |
| `--version`, `--vulkan-info`, `--input-test` | information and an input check |

## Environment variables

| Variable | Effect |
|---|---|
| `XERMU_HDD_DIR` | host folder backing the virtual hard disk |
| `XERMU_DEVICE_THREADS=0` | run device emulation on the CPU thread (deterministic) |
| `XERMU_INPUT_RECORD=1\|<file>\|0` | frontend: record controller 1 to an input script `xermu_capture --input-script` replays (default file: `perf/input/<Title>.txt` in the data folder); device threads off |
| `XERMU_BOOT_TIME=<unix-seconds>` | set the console clock at boot (UTC; default: the host clock; never earlier than 2002-01-01) |
| `XERMU_INSN_TRACE=translate\|execute` | instruction trace |
| `XERMU_HLE_TRACE=1` | trace every HLE kernel call (default: the first 16 per ordinal) |
| `XERMU_GPU_PUSHER_TRACE=1..4` | renderer/push-buffer diagnostics |
| `XERMU_AUDIO=0` | no host audio |
| `XERMU_AUDIO_WAV=file` | write the audio output to a WAV file |
| `XERMU_AUDIO_SURROUND=1` | host 5.1 output (headless tools; the frontend has a setting) |
| `XERMU_AUDIO_MODE=surround\|dolby_digital` | console audio mode (headless tools; the frontend has a setting) |
| `XERMU_POLL_FF=0` | do not skip repeated timer-poll loop iterations |
| `XERMU_CYCLE_TIME=0\|1` | cycle-time timing off or on, whatever the kernel (default: on, under guest kernels and HLE) |
| `XERMU_HLE_CALL_TIME=0\|1` | HLE kernel calls take the retail kernel's measured cycles as guest time (default: on; `0` turns it off) |
| `XERMU_KCALL_METER=FILE` | xermu_capture under a BIOS or guest kernel: write each kernel export call's cycles to FILE (`tools/gen_hle_call_costs.py`) |
| `XERMU_INLINE_IF=0` | cycle time: run every CLI / STI as a stop to the run loop, not in the trace (A/B checks) |
| `XERMU_HLE_PAGED_VM=0\|1` | HLE: map user memory through page tables from boot (`1`) or never (`0`); by default page mapping starts when identity reservations run out |
| `XERMU_PAGED_FASTMEM=0` | guest kernels: the soft-TLB lookup for paged JIT accesses instead of guest pages mapped at their virtual addresses in a second host window (the default on POSIX hosts with 4 KB pages; doc/design/cpu-jit.md) |
| `XERMU_LINK=0` | no trace linking (tests: under cycle time guest state must not change) |
| `XERMU_HOST_PAD=n` | n NOPs in front of each guest instruction's host code (tests: guest state must not change) |
| `XERMU_CODE_CACHE_MB=n` | code cache size (default 32; small values force frequent flushes, for tests) |
| `XERMU_CPU_STATS=<seconds>` | log the CPU's costly paths every window and in total: run-loop dispatches by cause (privileged instruction, fault, link budget, unlinked exit, indirect branch; the busiest trace → target pairs in the total), interrupts, device ticks (and those while halted), HLE calls, translations and invalidations, self-checking traces, soft-TLB hits (and those with the guest flags live) and misses, page-straddling accesses, MMIO accesses (busiest regions), host exceptions by cause and the time in the fault handler (`src/cpu/cpu_stats.hpp`) |
| `XERMU_PERF_MAP=1` | Linux: write `/tmp/perf-<pid>.map` so `perf report` names JIT code by guest EIP (`trace_<eip>`); a code-cache flush reuses host addresses, so profile runs that do not flush |
| `XERMU_JIT_DUMP=<dir>` | write each trace's host code to `<dir>/<eip>_<n>.bin` (e.g. for `ndisasm -b 64`) |
| `XERMU_NO_BMI2=1` | paged guests: the soft-TLB lookup that parks the guest flags even where the host has BMI2 (to compare it with the flag-free one) |
| `XERMU_IDE_TIMING=accurate\|instant` | IDE transfer timing (default `accurate`; `instant` is faster and inaccurate, ignored while online) |
| `XERMU_VIDEO_STANDARD=auto\|ntsc-m\|ntsc-j\|pal-i\|pal-m` | the console's video standard (default `auto`: the imported EEPROM's, else NTSC-M) |
| `XERMU_PAL60=1` | PAL 60 Hz (with PAL-I) |
| `XERMU_PUSHER=auto\|cpu\|gpu` | parse the push buffer on the CPU or the GPU, or (`auto`, default) measure both on the title and keep the faster (overrides the setting) |
| `XERMU_VK_SUBMIT_DEPTH=1\|2` | renderer submissions in flight (default 2: a batch's later raster parts are submitted while the earlier ones run; 1: each submission is waited for at once) |
| `XERMU_VK_SUBMIT_MS=<ms>` | GPU time the renderer aims for per submission (default 50) |
| `XERMU_HOST_PERF=1` | log the renderer's `[host-perf]` measurements at info level (without the rest of the debug log) |
| `XERMU_VK_IMPORT=0` | mirror guest RAM into Vulkan instead of importing it |
| `XERMU_VK_DISABLE=interlock,dic,mdi,import,depthclamp,hostimg,uab,bc,timeline\|all` | test the renderer's fallbacks for missing GPU features |
| `XERMU_VK_PIPELINE_STATS=1` | log the driver's statistics of each compiled draw pipeline (instructions, spills, SIMD width; drivers with `VK_KHR_pipeline_executable_properties`) |
| `XERMU_VK_SPECIALIZE=0\|1` | pre-specialise the draw fragment shader's variants with SPIRV-Tools before the driver compiles them (constants frozen, inlined, dead code removed); default on for Intel's Windows driver, which does not fold specialisation constants far enough itself (~10x fewer instructions, no scratch); a build without `XERMU_SPIRV_OPT` logs that it is not built in and goes on without |
| `XERMU_VK_SPEC_CACHE=<dir>\|0` | where the pre-specialised modules are kept (default: Xermu's cache directory, `spirv-spec`; ~1 MB per variant); 0: no disk cache |
| `XERMU_VK_SPEC_CACHE_MB=<n>` | that cache's size, trimmed oldest-used first at start-up (default 1024) |
| `XERMU_VK_PIPELINE_CACHE=<dir>\|0` | where the Vulkan pipeline cache is kept, one file per GPU (default: Xermu's cache directory, `vk-pipeline`); discarded when the driver version changes; 0: not kept between runs |
| `XERMU_VK_PIPELINE_CACHE_MB=<n>` | that folder's size, trimmed oldest-used first at start-up (default 1024) |
| `XERMU_VK_SPECIALIZE_PASSES="<spirv-opt flags>"`, `XERMU_VK_SPECIALIZE_DUMP=<dir>` | tuning: the passes after the freeze; each variant's input module and constants written to the directory |
| `XERMU_NET=nat` | connect the network port through the user-mode NAT |
| `XERMU_NET=tap:NAME` | bridge the network port to the existing host tap device NAME (Linux; set up by the user, see xbox-machine.md "Bridged networking") |
| `XERMU_TITLE_UPDATES=block\|allow` | keep title updates from being installed or run (default `block`), or allow them |
| `XERMU_REPORT_EMUREADY_URL=<url>` | the API base the Report dialog's EmuReady target uses (default `https://www.emuready.com/api/mobile/trpc`); HTTPS, or `http://127.0.0.1:<port>/...` for a local mock server ([compat-reports.md](compat-reports.md)) |
| `XERMU_EEPROM=file` | import your console's EEPROM dump (headless tools; the frontend has a setting) |
| `XERMU_EEPROM_KEY=file` | your BIOS's EEPROM key, to decrypt the EEPROM's HDD key |
| `XERMU_CERT_KEY=file` | your console's certificate key (16 bytes), from which title keys derive (save signatures, system link); else the second half of a 32-byte EEPROM key file; else, with `XERMU_CERT_KEY_BIOS=1`, the one in your BIOS (its 2BL decrypted with your MCPX 1.0 ROM's key: [kernels.md](kernels.md)); without one the key is zero and matches no console |
| `XERMU_MAC=02:12:34:56:78:9A` | the console's MAC address without an EEPROM file (a unicast address): wins over the settings' (the frontend's per-settings-file one); `xermu_capture` and the tests otherwise keep the fixed `00:50:F2:00:00:01` |
| `XERMU_CERT_KEY_BIOS=1` | opt in to the certificate key from your BIOS (the setting **Certificate key from BIOS**, `xermu_capture --cert-key-from-bios`); off by default, as title keys change with it: saves signed under the zero key may not load under the BIOS's key, and the other way round |
| `XERMU_LOG=error\|warning\|info\|debug` | log level of the headless tools (default warning); at `debug` the renderer also logs a `[host-perf]` line every half second: the shares of wall time the GPU was busy, the CPU waited for it, and the renderer worked (measured, smoothed) |
| `XERMU_VFS_CACHE=<dir>`, `XERMU_VFS_CACHE_LIMIT_GB=<n>` | where games read from archives are cached, and its size cap (64 GB; the cache also leaves 2 GB of its disk free) |
| `XERMU_CONVERT=cci\|cso\|xiso\|off` | `xermu_capture`: what a title slow to read is converted to before it starts (default cci; off: none), as `--convert` |
| `XERMU_CCI_CACHE=<dir>`, `XERMU_CCI_CACHE_LIMIT_GB=<n>` | where discs converted before their first start are kept, and its size cap (overrides the setting **Conversion cache**, 64 GB by default; conversion also leaves 2 GB of its disk free) |
| `XERMU_REGION=title` | HLE: a title is told a game region its certificate allows (the setting **Game region follows the title**) |
| `XERMU_TEXCACHE=0` | turn off the decoded-texture cache (on by default) |
| `XERMU_VK_SPIN_US=<n>` | poll the renderer's fence for up to n µs before sleeping on it (default 100; 0 turns it off) |
| `XERMU_VXF=0`, `XERMU_FS_VARIANTS=0` | turn off the vertex pre-transform pass, the fragment-shader variants |
| `XERMU_VK_PIPELINED_RASTER=0` | the older batched submissions |
| `XERMU_GPU_PROFILE=1` | GPU timestamp profile of the renderer's passes |
| `XERMU_XKERNEL_TRACE=1\|all` | oxkrnl: trace kernel calls (see [oxkrnl.md](oxkrnl.md#testing)) |
| `XERMU_XKERNEL_CACHE_MB=<16..750>` | oxkrnl test disks: size of the cache partitions |

## Repository layout

| Path | Contents |
|---|---|
| `src/cpu/` | JIT, executor, fault handler, privileged-instruction emulation |
| `src/api/`, `src/compat/`, `include/` | `xermu::Cpu` and the lib86cpu-compatible shim |
| `src/systems/microsoft/xbox/` | Xbox hardware: NV2A, APU and DSP, USB, AC'97, PIC/PIT, SMBus, IDE, PCI, … |
| `src/systems/microsoft/xbox/hle/` | HLE kernel, XBE loader, host-backed file system, boot logic |
| `src/gpu/` | Vulkan NV2A renderer and its shaders |
| `src/vfs/` | disc images, archives and the format registry |
| `src/frontend/`, `src/main.cpp` | library, settings, input mapping, window |
| `src/tools/` | `xermu_capture` |
| `src/tests/`, `tools/` | unit tests, NASM suites, fuzzer, test drivers |
| `oxkrnl/` | the open guest kernel (standalone) |
| `packaging/` | Linux, Windows and macOS packaging |
| `bench/`, `examples/` | benchmarks; examples of the CPU interface |
| `doc/` | the [user guide](../guide/README.md) and these design notes |
