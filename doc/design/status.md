# Progress and measured state

What has been measured, with the commit that recorded it. Newer commits may
have changed these numbers; the commit messages (`git log`) are the full
history. The user-facing summary is [Compatibility](../guide/compatibility.md).
Test-suite scores are in [testing.md](testing.md).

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
- RDMSR and WRMSR of an MSR the Pentium III lacks raise #GP(0); the P6 MSRs
  not modelled read 0.

## Kernels

- Kernel test suite scores: [testing.md](testing.md#xbox-kernel-test-suite).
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
- Golden images, low-level NV2A tests and the Emusyne probe: [testing.md](testing.md).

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

- The DSP56300 interpreter is compared with results captured on MCPX
  silicon ([testing.md](testing.md#dsp56300-silicon-goldens)). Cycle counts follow the DSP56300 manual's Table A-1.
- Host 5.1 output measured headless in Ultra Bust-A-Move, Halo and Galleon (a83ea83);
  not yet tried on a real 5.1 device. More in [apu.md](apu.md).

## Devices

- The 8254 PIT and MC146818 RTC modelled from their data sheets; IDE PIO
  and DMA transfers, hard-disk seek and rotation, DVD positioning, USB
  frames and NIC wire time take bus time. The bus costs are estimates or
  data-sheet values, not console measurements.
