# Testing: suites, scores and open hardware questions

This is the one place that records test-suite results. Every figure names
the date and the commit it was measured on; newer commits may have changed
it. Figures that were not re-run since are labelled so. Other notes link
here instead of repeating numbers; per-fix effects stay in the commit
messages (`git log`, their "Tested:" sections).

## Summary

| Suite | Reference | Score | % | Measured |
|---|---|---|--:|---|
| [nxdk_pgraph_tests](#nxdk_pgraph_tests-golden-images) | images captured on a console | 4,163 of 4,202 pages, CPU parser, GPU parser and uber legs | 99.07 % | 2026-12-31, efe8f342 with the two fixes of that day |
| [Xbox kernel test suite](#xbox-kernel-test-suite) | results recorded on a console | 339 of 339 counted, HLE and oxkrnl (retail key from a user BIOS) | 100 % | 2026-12-29, PFIFO reset |
| [nxdk_low_level_nv2a_tests](#nxdk_low_level_nv2a_tests) | console register behaviour | 86 of 86, both parsers | 100 % | 2026-12-29, PFIFO reset |
| [SingleStepTests 80386](#singlesteptests-80386-real-mode-sst386) | 386EX hardware captures | 1,542,832 pass, 0 fail, 215,867 n/a | 100 % (of those that apply) | 2026-12-28, 6f05b238 |
| [Emusyne hardware probe](#emusyne-hardware-probe) | console register and pixel reads | 69 of 143 referenced sections | 48.3 % | 2026-12-29, aef91264 + edge flags |
| [DSP56300 silicon goldens](#dsp56300-silicon-goldens) | MCPX DSP results | 562 of 562 | 100 % | 2026-12-29, 2a09fee0 |
| [nxdk_low_level_cpu_tests](#nxdk_low_level_cpu_tests) | console CPU results | 15 of 15 | 100 % | 2026-12-23, d8cb15e7 |
| [Linux kselftests](#linux-kselftests-under-xbox-linux) | upstream self-checks | 59 of 65; the other 6 explained, none an emulator gap | 90.8 % | 2026-12-29, 236c967d |
| [XODK APU effects](#xodk-apu-effects) | XODK reference models | 35 of 35 | 100 % | 2026-12-19, commit not recorded |
| [ctest](#ctest) | unit, NASM, conformance, boot tests | 362 of 362 run pass (4 skipped) | 100 % | 2026-12-29, 36adcb1a |
| [Frame md5 gate](#frame-md5-gate) | main's own output | equal to main | n/a | per landing |

## nxdk_pgraph_tests golden images

abaire's [nxdk_pgraph_tests](https://github.com/abaire/nxdk_pgraph_tests)
(MIT) render NV2A state; the
[golden results](https://github.com/abaire/nxdk_pgraph_tests_golden_results)
were captured on a console. Covers the 3D engine: combiners, texture
formats and filtering, vertex programs, fixed-function T&L, fog,
rasterisation, depth/stencil, blending, surfaces.

- **Disc built at upstream b7f2e3890, goldens c7efad4, 129 suites,
  2026-12-31, Windows host and Linux host with Mesa (the figures below
  this bullet are from the Linux host):** the disc has 4,202 pages with a golden, the
  round-6 disc's 4,198 and Lighting_accumulation ColorPrecision-Threshold,
  Smoothing_control UnsmoothedLineCoverage and Specular
  HalfVectorAttenuation and Limits.
  - f828f7b8, CPU parser leg, 83 of the 129 suites (2,280 pages; the 10
    suites the new disc and goldens change are among them): 2,265 match.
    The 15 that fail are 12 of the 40 below, with the same count of
    differing core pixels, and three pages that match on the Linux host
    on the same commit: High_vertex_count LongPrimitives-inlineelements
    (a vertex batch larger than the vertex arena read guest RAM after
    the guest had stored the next primitive's vertices) and Huge_screen_xy
    HugeXY_FixedFunction and HugeXY_Program (the far triangle was not
    drawn). GPU parser and uber legs on the 10 changed suites: only
    Specular and Specular_back ControlFlags_VS fail.
  - efe8f342 with the two fixes for those three pages (the arena grows
    and the batch is filled again; the vertex shader's screen-to-clip
    arithmetic is `precise`), CPU parser leg, all 129 suites: 4,163 of
    4,202 match (99.07 %), none missing. The 39 that fail are 39 of the 40
    below, with the same core pixel counts but for W_param tiny_w_readout
    (4 apart); Specular_back SpecParams_FF_Pow2_0 matches. No page that
    matched on f828f7b8 fails.
  - The same tree on the Linux host, CPU parser, GPU parser and uber
    legs, all 129 suites: 4,163 of 4,202 match on each leg, the same 39
    fail, and the three legs give identical images on all 4,202 pages.
    Against a90c71da no page goes from matching to failing.
- **2026-12-30, f828f7b8, the pages of nxdk_pgraph_tests #462-#464**
  (disc built at upstream b7f2e3890, goldens c7efad4, all 3 legs; not
  among the round-6 disc's 4,198 pages): all 15 new or changed golden
  images match. Specular HalfVectorAttenuation and Limits and the six
  ZPassLineWidth tests with sub-pixel lines (0x0000 to 0x0010, colour and
  depth images) are pixel-exact on the CPU parser leg; Smoothing_control
  UnsmoothedLineCoverage differs there in 46 of 307,200 pixels, each by
  one colour level. The GPU parser and uber legs give 0 core pixels on
  every one of these pages, and the two Specular pages byte-identical
  images on the three legs.
- **Round-6 disc, 131 suites, 2026-12-30, a90c71da, all 3 legs:**
  4,158 of 4,198 pages match up to raster-edge pixels (99.05 %) on the
  CPU parser, GPU parser and uber legs alike; the three legs give
  identical images on all 4,198 pages. The same 40 pages as on afbb60f1
  fail (causes in the next bullet); no page changed state.
- 2026-12-29, afbb60f1, CPU parser leg: 4,158 of 4,198 (99.05 %). Of the
  four more than on 82a44dd1, one (Color_Zeta_Disable MaskOff_ZB, a test
  with only a depth golden) was not run before. The 40 others: rasteriser
  attribute and w interpolation (W_buffering 14, W_param 5, Alpha_func 2:
  open hardware questions), vertex cache (Overlapping_draw_modes 3),
  vertex-program lighting that is not deterministic on hardware
  (Specular, Specular_back ControlFlags_VS), Color_zeta_overlap 2 (marked
  nondeterministic by the test), Texture_BRDF 3 (the test loads no vertex
  program), Texgen_normal_map 2 (coordinates at exactly 1.0, hardware
  question), Texture_anisotropy 2, ExplicitQ_UnitRatio (texture unit
  reciprocal), Image_blit BlitBeyondWidth (tiled memory beyond the pitch),
  Inline_array_attribute_alignment Mid_Packed (one far triangle not
  drawn, cause not found), 3D_primitive LineLoop-inlinearrays-ls (line
  ends), Specular_back SpecParams_FF_Pow2_0 (two triangles).
- **2026-12-29, hardware rules from abaire's console runs (c6750896,
  2f5a9a6f, b4578197 on 36adcb1a), 26 affected suites, all 3 legs
  (full disc re-run on a90c71da: first bullet):**
  ZPassLineWidth (#463) 144 of 144 lines (main 128); the 8 Point_size
  PointSmoothOff pages pixel-exact; Lighting_accumulation
  ColorPrecision-Threshold 65 of 65 cells (main 12). Differing pixels
  against the goldens went down in every changed suite (Shade_model
  3,973,411 → 2,936,591, Lighting_normals 199,926 → 99,505, Line_width
  835,641 → 822,445, 3D_primitive 3,606,051 → 3,596,054); no page went
  from ok to BAD. Rules: [nv2a-xemu-lessons.md](nv2a-xemu-lessons.md#settled-by-hardware).
- Aliased lines (multisample enable clear) follow the Emusyne probe's
  console lines since 2026-12-29 (lines with the enable set keep the
  quad). 2D_Lines, 3D_primitive,
  Antialiasing_tests, Line_width, Edge_flag, Smoothed_line_coverage,
  Smoothing_control, ZPass_pixel_count, W_param and Overlapping_draw_modes
  give main's CPU-parser pages on the CPU parser, GPU parser and uber legs
  (3D_primitive LineLoop-inlinearrays-ls still differs by 33 pixels).
- 2026-12-23, 82a44dd1: 4,154 of 4,198 (98.95 %); the CPU and GPU push
  buffer parser legs give identical images.
- Earlier (not re-run on those discs): 2026-12-19 on f5ec80a1, 4,110 of
  4,165 (98.68 %), both parsers; 2026-12-15 on 1df399f..5e8dde5, 115
  suites, 3,833 of 3,953 (96.96 %), 86 suites fully; 2026-12-11 (commit not
  recorded), 3,797
  (96.05 %), 79 suites fully.
- Uber-shader leg: first full-disc figure on a90c71da (first bullet);
  before that run on targeted suites per change only.

How to run: `xermu_capture` headless with the `Raw` presentation preset, one
run per disc page, compared with the goldens; the sweep harness, test XBEs
and golden images are not in this repository. Three legs:

| Leg | Environment |
|---|---|
| CPU parser (default) | none |
| GPU parser | `XERMU_GPU_MODEL=sync XERMU_PUSHER=gpu` (`XERMU_PUSHER=gpu` alone still runs the CPU parser) |
| uber shader | `XERMU_FS_VARIANTS=0` |

"Match" counts pages whose only differences are raster-edge pixels.
CI renders selected pages on lavapipe with exact hashes
(`tools/ci_frames.py`, CPU parser). Per-question page counts and what each
round settled: [nv2a-xemu-lessons.md](nv2a-xemu-lessons.md#settled-by-hardware).

## Xbox kernel test suite

The [Xbox kernel test suite](https://github.com/Cxbx-Reloaded/xbox_kernel_test_suite)
(GPL-3.0), with results recorded on a console, covers kernel exports:
dispatcher objects, timers, DPCs/APCs, memory, I/O, Rtl, crypto. Run under
the HLE kernel and oxkrnl.

- **2026-12-29, PFIFO reset on afbb60f1:** 339 of 339 counted under both
  kernels, same key and suite build as below.
- 2026-12-28, 4ba952eb and 40bdecb8: 339 of 339 counted under both
  kernels, board 1.2, retail public key from a user-supplied 5838 BIOS.
  Suite build not recorded in the commits.
- 2026-12-27, 7d0ca25e, a newer suite build (pull request branch at
  5b3173d, 100 tests counted): 97 of 100 on both kernels; failing
  XcVerifyPKCS1Signature (debug key), RtlMultiByteToUnicodeN,
  RtlUnicodeToMultiByteN. Not re-run since.
- 2026-12-23, d8cb15e7, expand-kernel-api-tests build of 2026-12-18 (378
  tests): 338 of 339 counted on both kernels, 39 skip themselves; 339 of
  339 with the retail key.
- 2026-12-15, 1df399f..5e8dde5, no retail key: 332 pass, 1 fail
  (RtlWalkFrameChain), 2 skip for the key, 43 skipped by the suite.

How to run: ctests `hle_kernel_test_suite` (original 87 tests,
`XERMU_TEST_KERNEL_SUITE_XBE`), `hle_kernel_test_suite_full` (expanded,
`XERMU_TEST_KERNEL_SUITE_FULL_XBE`) and `xkernel_test_suite` (oxkrnl,
expanded, `XERMU_TEST_KERNEL_SUITE_XBE`); drivers
`tools/hle_suite_test.py` and `tools/xkernel_suite_test.py`. Minimum pass
counts enforced: HLE 85 of 87 and 331 of 378; oxkrnl 84 of 87
(`XERMU_TEST_KERNEL_SUITE_MIN=84`) and 331 of 378.

Skips: without the suite's XBE the ctests skip. XcVerifyPKCS1Signature and
XePublicKeyData need the retail XBE public key, found at run time in a BIOS
the user supplies (`XERMU_TEST_KERNEL_SUITE_BIOS`); without one they report
skipped. The suite itself skips tests that are dangerous, unobservable or
devkit-only. Details: [kernels.md](kernels.md#measured-against-the-kernel-test-suite),
[oxkrnl.md](oxkrnl.md).

## nxdk_low_level_nv2a_tests

abaire's [nxdk_low_level_nv2a_tests](https://github.com/abaire/nxdk_low_level_nv2a_tests)
(Unlicense) check NV2A registers rather than images: PGRAPH RDI, M2MF
strides and notifiers, PTIMER alarm and ratio, PFIFO puller and CACHE1,
pusher subroutines, context switch, flip stall, vertex shader (vsh).

- **2026-12-29, PFIFO reset on afbb60f1, suite 973a4cd:** 86 of 86, both
  parsers. Newer builds, CPU and GPU parser alike: pgraph_errors 4 of 4
  (suite cfc2e84); from branches not yet upstream, pmc_reset 2 of 2 (1 of
  2 before), pgraph_trapped 2 of 2 and pgraph_ctx_switch with the
  context-control cases 2 of 3 (CTX_CONTROL / CHANNEL_CTX_POINTER after
  pbkit's load still fail: no context switch interrupt).
- 2026-12-23, d8cb15e7, suite 973a4cd: 86 of 86 with the CPU and the
  GPU (sync) parser: m2mf 19, pfifo 8, pfifo_kick_latency 1,
  pfifo_pusher_subroutines 3, pgraph_ctx_switch 1, pgraph_flip_stall 1,
  ptimer_alarm 16, vsh 37.
- Earlier, not re-run: 81 of 81, both parsers (2026-12-19; recorded with
  b19e66e in the coordinator's notes, which does not say whether that is
  the Xermu or the suite commit); 70 of 78 (2026-12-15, commit not
  recorded).

How to run: build the suite with nxdk and run each XBE in Xermu headless;
the run harness is not in this repository. Not counted: the clock and
xemu_guest_info builds loop until a controller button is pressed, and
pfifo_cache1 runs to its end; none writes results.

## SingleStepTests 80386 real mode (sst386)

[SingleStepTests 80386](https://github.com/SingleStepTests/80386)
`v1_ex_real_mode` (386EX hardware captures, public domain): each test sets
registers and RAM, runs one instruction, and compares registers, flags,
RAM and, for faults and INT n, the vector and pushed frame. Bus activity
and cycle counts are not compared. Tests are transposed to the core's flat
32-bit mode; what cannot be transposed counts as n/a with a reason, never
as a pass.

- **2026-12-28, d3330c58..6f05b238 (the runner and the CPU fixes after
  it):** 941 files, 1,758,700 tests: 1,542,832 pass, 0 fail, 215,867 n/a,
  1 revoked.
- On 04717f9a, before the fixes: 1,462,612 pass, 58,483 fail in 84 files,
  22 files crashed.

How to run: `XERMU_SST386_DIR=<suite clone> ctest -R sst386` (or
`test_sst386 <dir>`). Without the data the test exits 77 and ctest counts
it skipped. n/a classes: segment loads and far transfers, segment-limit
#SS/#GP, 16-bit SP/BP/offset wraps, the 386 SIB quirk, CS RPL != 0,
386-only behaviours; the masks are listed in `src/tests/test_sst386.cpp`.

## Emusyne hardware probe

The probe of [emusyne-hw-research](https://github.com/raddad772/emusyne-hw-research)
(Emusyne hardware research, raddad772; results and notes CC-BY-4.0) reads
registers and pixels on a retail console (kernel 1.0.5838.1, board 1.2/1.3
class): NV2A rendering, PGRAPH/PFIFO/PMC state, system devices (PCI, SMBus,
IDE, USB, ACPI), CPU (CPUID, MXCSR), sound. Xermu runs the probe's emulator
build and compares output per section.

- **2026-12-28, 04717f9a, HLE kernel, probe 2c16bdc:** 62 of the 143
  sections that have a console reference match; 19,605 lines match, 1,923
  differ, 458 missing, 289 extra. Main gaps: point and line rasterisation,
  depth and w-buffer values, texture filter rounding, RDI and context
  load/save, PCI/ACPI/SMBus registers, device timing.
- Later per-section gains (console build, board 1.2, from commit "Tested:"
  sections; no full re-run): sy_pci 61 → 111 of 117 lines, sy_pm 0 → 1 of 6
  sections, sy_hdd 0 → 1 of 31, rdi 8 → 10 of 14, xf_reset 345 → 631 lines,
  ctx_load 432 → 579 lines, pmc_clear 983 → 987 lines (4ba952eb to
  40bdecb8, 2026-12-28).
- **2026-12-28, 40bdecb8, emulator build, full run:** 63 of 143 sections;
  20,070 lines match, 1,492 differ, 424 missing, 255 extra.
- **2026-12-28, 40bdecb8 with the probe batch (FXSAVE MXCSR_MASK, fog
  register alpha, wrap before scaling, lighting rounding), emulator build:**
  64 of 143; 20,098 lines match, 1,472 differ, 416 missing, 167 extra.
  sy_mxcsr now matches; px_c8 50 → 53 of 55 lines, tx_coords 100 → 112 of
  118, tx_lights 47 → 48 of 55, tx_twoside 12 → 16 of 20.
- **2026-12-29, d0d97bd1, emulator build, full run:** 64 of 143; 20,093
  lines match, 1,469 differ, 424 missing, 175 extra. With probe batch 3
  (sample masks of 0, method errors for partial 16-bit clears, reversed
  window clips and combiner alpha conflicts): 66 of 143; 20,103 match,
  1,463 differ, 420 missing, 186 extra. px_c7 and px_r4 now match;
  px_r8_formats and px_r20 match in every data line and error count, and
  differ only by their error lines: the reference run logged 40 error
  lines in all and none after px_c8.
- **2026-12-29, 7e95fbdc with aliased line coverage (multisample enable
  clear), emulator build, full run:** 68 of 143; 20,175 lines match, 1,391
  differ, 420 missing, 185 extra. px_lines (69 → 128 of 128 lines) and
  px_r17 (17 → 18 of 18) now match; px_r19 27 → 39 of 40.
- **2026-12-29, aef91264 with immediate-mode edge flags (SET_EDGE_FLAG in
  the LINE polygon mode), emulator build, full run:** 69 of 143; 20,176
  lines match, 1,390 differ, 420 missing, 185 extra. px_r19 now matches
  (40 of 40); no other section changed.

How to run: build the probe with `-DPROBE_EMULATOR`, run its XBE in Xermu
headless until it prints "complete", and compare with the repository's
`xbox/reference` files using its `compare.py` (timing lines normalised).
The harness is not in this repository. Some sections are skipped by the
emulator build itself (ports E9/EB/5000).

## DSP56300 silicon goldens

The [dsp56300](https://github.com/xemu-project/dsp56300) project (MIT)
publishes test programs with results captured on MCPX silicon. Reference
only: none of it is in this tree.

- **2026-12-29, 2a09fee0, goldens 425e1cd:** 562 of 562 cases match. The
  last 35 were the stack-error delivery (taken after a shadow of fetch
  words, REP inside it, SE latched) and DO FOREVER's LC count.
- 2026-12-23, d8cb15e7: 527 of 562. First measured 2026-12-01.

How to run: `XERMU_DSP56300_GOLDENS=<clone>/tools/difftest/goldens ctest -R
apu_dsp_silicon`; skipped without it. Details: [apu.md](apu.md).

## nxdk_low_level_cpu_tests

abaire's [nxdk_low_level_cpu_tests](https://github.com/abaire/nxdk_low_level_cpu_tests):
x87, MMX, SSE and TestFloat on the console's Pentium III.

- **2026-12-23, d8cb15e7:** 15 of 15 (x87 3, MMX 5, SSE 4, TestFloat 3).

How to run: build with nxdk, run each XBE in Xermu headless; harness not
in this repository.

## Linux kselftests under Xbox Linux

The 5.8 kernel's selftests (x86, timers, breakpoints, ptrace, futex,
membarrier, proc, rtc, exec, vm; 65 programs, static musl builds) run from
the kernel's initramfs under Cromwell, results on the serial console.

- **2026-12-29, 236c967d:** 59 of 65 pass,
  1 is skipped, 5 fail. Main 43f59e58 with the same image: 58 of 65 (the
  difference is `x86:ldt_gdt_32`, fixed by 236c967d).
- 2026-12-23, d8cb15e7: 57 of 65 with the earlier image.

Changes since 2026-12-23:

- Emulator fix: `x86:ldt_gdt_32`. Loading DS, ES, FS or GS did not check
  the descriptor, so a selector whose TLS entry `set_thread_area` had just
  cleared stayed loaded (the kernel relies on the load faulting).
- Harness fixes, not emulator progress: `vm:on-fault-limit` now runs as
  `nobody`, as upstream's `run_vmtests.sh` does (root's `CAP_IPC_LOCK`
  bypasses the limit under test). `exec:execveat` had 12 failed checks
  because the image had no `/dev/fd`; 1 is left (below). `posix_timers`
  passed by its exit code but printed `[FAIL]` for the ITIMER_PROF check,
  because musl's `brk()` always fails; it is now built with one that calls
  the kernel, and the check passes. Each test's output is now written to
  the console line by line, so long outputs are no longer cut off.

The other six, none an emulator gap:

| Test | Result | Cause | Class |
|---|---|---|---|
| `timers:rtcpie` | fail | Xbox Linux forces the PIT clocksource, which high-resolution timers cannot use, so the RTC core's periodic timer fires on 10 ms ticks: 16 Hz periods measure about 70 ms where at most 68.75 ms is allowed. With `clocksource=tsc` the timers group passes 7 of 7 (2026-12-23, d8cb15e7). | kernel configuration |
| `proc:proc-self-syscall` | fail | 5.8 bug on 32-bit kernels: `collect_syscall()` stores the `unsigned long` arguments into a `u64` array, so `/proc/self/syscall` prints fd and buffer as one 64-bit number (`0xbfba602000000003`). | kernel bug |
| `ptrace:vmaccess` | fail (`attach`) | The `attach` case waits for a de_thread / cred_guard_mutex deadlock fix that 5.8 does not have; the same binary also times out on an x86-64 host running Linux 6.1. | kernel limitation |
| `proc:proc-pid-vm` | skip | The test is x86-64 only. | expected |
| `proc:thread-self` | fail | musl's `clone()` refuses `CLONE_THREAD` (EINVAL); with a raw clone, the test's one-page thread stack overflows in musl's `snprintf`. Same on an x86-64 host. | test environment (libc) |
| `exec:execveat` | 1 check fails | The long-path script check expects bash's exit code (127 or 126); busybox `sh` exits 2, as dash does on the host. | test environment (shell) |

The kernel rows follow from the kernel's own code and would take the same
path on a console running this kernel; that is reasoned from the source,
not measured on a console.

How to run: the image (kernel `.config`, initramfs list, busybox, the test
binaries and the initrd overlay with the harness fixes) is kept outside the
repository; `XERMU_TEST_CROMWELL=<cromwell.bin> XERMU_TEST_LINUX_ISO=<iso>
XERMU_TEST_LINUX_GUEST_S=600 build/test_linux_boot`.

## XODK APU effects

`test_apu_gp_effects` runs XODK's GP effects program (`tests/xodk`, MIT)
and compares each frame with XODK's `dsp_frame_runner`; with `--runner`,
XODK's `tests/apu_effects_host` compares with its reference models.

- 2026-12-19: 35 of 35 equal (commit not recorded; not re-run since).

## ctest

`ctest --test-dir build -LE known-failure --output-on-failure`: unit tests,
NASM suites (fastmem and handler mode), shader conformance tests, boot and
kernel tests, the frontend UI test driver. Run with
`XERMU_DEVICE_THREADS=1` and `=0`. Labels: `known-failure` (reasons in
`XERMU_KNOWN_FAILING_TESTS`, `CMakeLists.txt`), `needs-cpu-backend`,
`kernel`. More: [building.md](building.md#tests). `stall_timing` stalls
the host for up to 500 ms on purpose, so it takes about 1.5 s.

- **2026-12-29, 36adcb1a:** 362 of 362 passed, 4 skipped (data not
  configured). On b4578197 361 of 361 with `vfs` excluded (nearly full
  disk, see below).
- 2026-12-28, 04717f9a: 359 of 359 passed, 3 skipped.
- 2026-12-28, cf894143 series: 359 of 360, sst386 skipped without data.
- 2026-12-28, 40bdecb8: all pass except `vfs`, whose large-file check
  fails on a nearly full disk (host condition, not a code change).

Skips: tests that need user-supplied data (kernel test suite XBE, BIOS,
DSP56300 goldens, SingleStepTests data) skip without it. CI runs ctest on
every push (GCC, Clang ASan/UBSan, MSVC, MinGW under Wine, FreeBSD, Linux
ARM64); macOS jobs are off since 2026-12-07.

## Frame md5 gate

Before landing, frames and step counts of a candidate are compared with
main's at fixed guest times, default settings, scripted START/A presses:
The Simpsons: Road Rage, Ford Racing 2 and Gauntlet: Dark Legacy at 20
guest seconds, Midtown Madness 3 at 60. Changes meant to alter output
name the differing titles in their commit. It checks determinism against
main, not against a console. The script is not in this repository. Latest
recorded: 36adcb1a equal to main 517ea738 (2026-12-29, also Galleon and
Morrowind); b4578197 changes Gauntlet (63 pixels, at most 2 levels) and
Midtown Madness 3 (9 pixels, 1 level) by the colour rounding rule, Road
Rage and Ford Racing 2 equal.

## Open hardware questions

Questions only a console can answer, grouped by the repository a test
would go to. Nothing here is measured yet; each is a planned test.

### NV2A rendering → [nxdk_pgraph_tests](https://github.com/abaire/nxdk_pgraph_tests)

- **Spot curve precision.** The specular curve's precision is settled
  (ColorPrecision-Threshold, 2026-12-29); the spot curve uses the same
  rule in Xermu but no page checks it on its own.
- **Interpolated colour width.** Xermu truncates interpolated vertex
  colours to 15 mantissa bits before rounding to 8, a fit to gradient
  pages (Line_width, Shade_model); a ramp read back per pixel would give
  the interpolator's width.
- Round-6 candidates already written up (attribute interpolation
  precision, texture unit reciprocal, fog
  EXP/EXP2 tables): [nv2a-xemu-lessons.md](nv2a-xemu-lessons.md#needs-hardware).

### NV2A non-rendering and timing → [nxdk_low_level_nv2a_tests](https://github.com/abaire/nxdk_low_level_nv2a_tests)

Register state and performance-only behaviour (caches, swath, Z-cull,
timing) go here, not to nxdk_pgraph_tests.

- **Vertex cache.** After an indexed draw the "current" attribute is the
  last vertex fetched; its size and replacement decide which. Test:
  element lists that repeat an index after 1 to 32 others.
- **PGRAPH TRAPPED_ADDR/DATA.** The console seems to update them on every
  method, not only on a trap.
- **PMC reset of PGRAPH and PFIFO.** Which registers take which values
  when the engine's enable bit drops (some PFIFO values are seen in the
  probe; the full set is unknown).
- **Context switch.** Xermu raises CONTEXT_SWITCH before a pusher run
  whenever PGRAPH does not hold the channel, and a context save writes
  CTX_USER into image word 0 (which reproduces the development kit's
  CTX_CONTROL 10110000, pointer 111D and word 0 = 0 after the pbkit of its
  day loaded its context). Open: whether any method raises it or only an
  object switch, which method TRAPPED_ADDR names, what a save writes besides
  word 0, and FFINTFC_ST2 during the wait (PR #35's forced case).
- **Vblank against CPU time.** Xermu's vblank period is a whole number of
  device ticks (11945 at 59.94 Hz, 36 ppm short of 60000/1001 s); the
  console's video and CPU clocks come from separate crystals, so the real
  ratio, and its spread between consoles, is unmeasured. Test: PTIMER and
  RDTSC across 10,000 vblanks.
- **Field bit in progressive modes.** Whether 0x80C0 bit 5 still toggles
  per vblank at 480p/720p, and which level is the even field at 1080i.

### Kernel API quirks → [xbox_kernel_test_suite](https://github.com/Cxbx-Reloaded/xbox_kernel_test_suite)

- **IO_STATUS_BLOCK.Information after disk reads.** The console reports
  the byte count plus a small number that varies by pass and size.

### System and CPU timing → [emusyne-hw-research](https://github.com/raddad772/emusyne-hw-research)

- **Reference console RAM:** 128 MB reported but a 64 MB-style AGP
  prefetch limit; is it a modded unit?
- **Port 61:** no refresh toggle seen and bit 3 set; does the MCPX toggle
  at all?
- **Board 1.0 MCPX function revisions:** assumed, no 1.0 dump.
- **GPU AGP register 0x4C:** launch state or set by titles?
- **Video encoder readback:** per-mode register values the kernel
  programs.
- **P6 timing** (planned RDTSC micro-benchmarks on a retail console):
  REP MOVS/STOS against count, alignment and direction (fast strings);
  decode patterns and loop minimum; FDIV/FSQRT by precision, integer and
  SSE divides; microcoded and serialising instructions (CPUID, INT n +
  IRETD, LOCK ops, FXSAVE, transcendental x87); SSE port overlap; L1/L2,
  RAM and uncached MMIO latency; a few kernels lifted from game code. The
  cycle table is not calibrated against hardware until then.
