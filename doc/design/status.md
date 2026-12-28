# Progress and measured state

What has been measured, with the commit that recorded it. Newer commits may
have changed these numbers; the commit messages (`git log`) are the full
history. The user-facing summary is [Compatibility](../guide/compatibility.md).

## CPU

- Pentium III (Coppermine) instruction set: x87, MMX and SSE; later
  extensions raise #UD, as on the real CPU. Paging with a soft TLB,
  self-modifying-code detection, block linking, an indirect-branch cache
  (two-way since 34df9f47: in Morrowind's in-game window its misses fell
  from about 350k to 11k per second).
- Cycle-time timing by default under guest kernels (c3f5ff7), the HLE
  kernel (d5c16be2) and BIOS boots (af99a5ed). Host time to
  20 guest seconds under oxkrnl, cycle time off → on, for example: Zapper
  252 → 17 s, Rayman Arena 216 → 17 s, Gauntlet: Dark Legacy 80 → 14 s,
  Halo 14 → 9 s; a title check of 25 titles found none worse in reach or
  pictures. The cycle table is not calibrated against hardware.
- Counting loops and timer-polling loops are skipped only when the result
  is provably the same (`test_counter_loop`, `test_poll_loop`).
- abaire's nxdk_low_level_cpu_tests: 15 of 15 (x87 3, MMX 5, SSE 4,
  TestFloat 3), 2026-12-23.
- RDMSR and WRMSR of an MSR the Pentium III lacks raise #GP(0); the P6 MSRs
  not modelled read 0.
- Linux kselftests under Xbox Linux 5.8: 57 of 65 (2026-12-23). rtcpie
  fails because Xbox Linux forces the PIT clocksource: without
  high-resolution timers the RTC's emulated periodic interrupt follows
  10 ms ticks, about 70 ms where 16 Hz allows 68.75 ms; with
  `clocksource=tsc` the timers group passes 7 of 7.

## Kernels

- Kernel test suite minimum pass counts enforced by ctest: HLE 85 of 87 and
  331 of 378 (expanded suite); oxkrnl 84 of 87 and 331 of 378
  ([kernels.md](kernels.md#measured-against-the-kernel-test-suite)).
- Expanded suite measured on 2026-12-23 (main d8cb15e7; the suite's
  expand-kernel-api-tests build of 2026-12-18, 378 tests): HLE and oxkrnl
  both pass 338 of the 339 it counts; the other 39 skip themselves
  (dangerous, unobservable or devkit-only). The remaining one,
  XcVerifyPKCS1Signature, needs the retail public key: with a debug key it
  fails (its signature decodes only with the retail key), with the retail
  key from a user's BIOS it passes on both kernels (339 of 339).
- On 2026-12-27 (main 7d0ca25e), with a newer build of the suite (a pull
  request branch at 5b3173d that counts 100 tests): 97 of 100 on both
  kernels. The three that fail: XcVerifyPKCS1Signature (debug key, as
  above), RtlMultiByteToUnicodeN and RtlUnicodeToMultiByteN. Fixed
  for that run: Unicode case mapping as the retail kernel's table
  (f0a50674), RtlCaptureContext (7d0ca25e), RtlCreateUnicodeString
  (6af66381), oxkrnl pool blocks above 0xFD8 bytes (0917b8bb).
- oxkrnl in `xermu_capture --xkernel` runs of 2026-12-01: Halo reaches its
  first level, Blowout its mission select (dc8ba82, [oxkrnl.md](oxkrnl.md#games-under-the-kernel)).
- oxkrnl in `xermu_capture --xkernel` runs of 2026-12-14 (120 guest
  seconds, START / A presses): Halo plays its first level, Fuzion Frenzy a
  minigame.
- oxkrnl: 283 of the 378 exports implemented (073d00e), every one the tested titles
  and XDK samples import ([oxkrnl.md](oxkrnl.md#games-under-the-kernel)).

## NV2A

- The push buffer parser on the CPU by default: on an Intel Xe (Mesa ANV),
  host time over a fixed window 37.7 s → 29.6 s, parse time 8.4 s on the GPU
  → 0.48 s on the CPU (54e2c24). Auto selection measures both per title
  (b386888); on the XDK samples measured the CPU was 2.5 to 35 times faster
  per method on that machine.
- GPU parser fast paths: Gauntlet: Dark Legacy's GPU parse time over an
  in-game window 9.0 s → 3.85 s (9c66dd0).
- Two renderer submissions in flight (226e8d8), on an Intel Xe (ANV, on AC),
  host seconds for a fixed guest workload: the Dolphin XDK sample 79.4 / 84.0
  → 43.6 / 45.5 (the GPU clock rose from about 600 to 1050 MHz), Halo 33.1 /
  37.7 → 30.9 / 27.6, Gauntlet: Dark Legacy (CPU-bound) unchanged; images
  identical.
- The surface store writes back only rows that fragments reached (b0b491c):
  on the Dolphin sample its GPU time fell by about 40 % (normalised for the
  GPU clock), golden results unchanged.
- nxdk_pgraph_tests, round-6 disc, 131 suites, measured on 2026-12-23
  (main 82a44dd1): 4,154 of 4,198 pages match up to raster-edge pixels
  (98.95 %); the CPU and the GPU push buffer parser give identical images.
- nxdk_pgraph_tests, all 115 suites, measured on 2026-12-15 (main 1df399f to
  5e8dde5): 3833 of 3953 images match up to raster-edge pixels (96.96 %), 119 differ, 1 missing; 86
  suites match fully. On 2026-12-11: 3797 (96.05 %), 79 suites fully. Newly
  full since: Volume_texture, TextureWrapMode, Surface_format, Stipple_tests,
  Fog_eye_space_W, Attrib_setter, Antialiasing_tests; W_param 19 → 7
  differing, W_buffering 63 → 53, Texture_anisotropy 3 → 2.
- nxdk_low_level_nv2a_tests on 2026-12-23 (main d8cb15e7, suite main
  973a4cd): 86 of 86 pass, with the CPU and with the GPU push buffer parser
  (m2mf 19/19, pfifo 8/8, pfifo_kick_latency 1/1,
  pfifo_pusher_subroutines 3/3, pgraph_ctx_switch 1/1, pgraph_flip_stall
  1/1, ptimer_alarm 16/16, vsh 37/37). The investigatory clock,
  pfifo_cache1 and xemu_guest_info builds write no results and are not
  counted: clock and xemu_guest_info run until a controller button is
  pressed; pfifo_cache1 runs to its end.
- The Emusyne hardware research probe (2c16bdc), HLE kernel, on
  2026-12-28 (main 04717f9a): 62 of the 143 sections that have a console
  reference match; 19,605 compared lines match, 1,923 differ, 458 are
  missing and 289 extra.
- Golden-image results per fix: see [nv2a-renderer.md](nv2a-renderer.md#checking-accuracy).

## Speed

Real-time factor (guest time over wall time, unprofiled 45 s windows on a
fixed input route per title, HLE kernel, default settings) on main
ce4c76b9, 2026-12-28, with an Intel Xe GPU (Mesa ANV, on AC, GPU clock
pinned at 1000 MHz): Jet Set
Radio Future 1.53x (0.64x with its 720p and widescreen patches), Gauntlet:
Dark Legacy 1.63x (one window), Galleon 1.58x, Zapper 1.50-1.55x, The
Simpsons: Road Rage 1.09-1.10x, Midtown Madness 3 1.02x, Ford Racing 2
0.91-0.92x. Morrowind's window in that table turned out to show a loading
screen, so its figure is left out here.

## APU

- The DSP56300 interpreter, compared with register and memory results
  captured on MCPX silicon, matches 527 of 562 cases (d8cb15e7,
  2026-12-23; first d57cd45); the 35 others are known core-fault cases. Cycle counts follow the DSP56300 manual's Table A-1.
- Host 5.1 output measured headless in Ultra Bust-A-Move, Halo and Galleon (a83ea83);
  not yet tried on a real 5.1 device. More in [apu.md](apu.md).

## Devices

- The 8254 PIT and MC146818 RTC modelled from their data sheets; IDE PIO
  and DMA transfers, hard-disk seek and rotation, DVD positioning, USB
  frames and NIC wire time take bus time. The bus costs are estimates or
  data-sheet values, not console measurements.
