# NV2A renderer (Vulkan)

How Xermu turns the NV2A's command stream into pictures, as the code in
`src/gpu/` and `src/systems/microsoft/xbox/nv2a*.hpp` does it today. The NV2A's register
file, PFIFO, PTIMER, PCRTC and the other blocks are described in
[xbox-machine.md](xbox-machine.md); accuracy notes drawn from xemu's history
are in [nv2a-xemu-lessons.md](nv2a-xemu-lessons.md).

The goal is output identical to the hardware's. Enhancements (upscaling,
texture replacement) come later, as options, and must not change what the
guest sees.

## Overview

```
guest push buffer (PFIFO DMA, in guest RAM)
    │  parsed on the CPU (default) or by a compute shader: the same GLSL source
    ▼
state buffer: PGRAPH registers, CACHE1, up to 1024 draws per batch
with per-draw state snapshots, vertex program and constants
    │
    ▼  one iteration
clear pass ─▶ surface load ─▶ draws ─▶ surface store        (guest RAM ⇄ render targets)
                               │
         vertex pre-transform, vertex program / fixed-function T&L,
         texture stages + register combiners, depth / stencil / blend
         in the fragment shader
    ▼
scanout: the frame buffer latched at PCRTC_START, PVIDEO overlay, DAC gamma
    ▼
presentation (host window: aspect, overscan, scaling filter)
```

Work placement follows one rule: serial, state-tracking, guest-visible work
(method decode, PGRAPH state, the side effects the guest waits on) runs on
the CPU; per-vertex, per-texel and per-pixel work runs on the GPU, and the
CPU never touches per-element data. Where a stage can run on either
processor with bit-identical results, Xermu measures both on the machine
it runs on and picks the faster one (the push buffer parser does this now).

## The state buffer

A host-visible, persistently mapped buffer (about 7.9 MB, layout in
`GpuBufferLayout`, mirrored by `shaders/nv2a_common.glsl` and
`shaders/nv2a_draw_record.glsl`; one per state slot, 25 with the default
24 state slots) holds:

- the PGRAPH method registers;
- the PFIFO control block: pusher registers, the 128-entry CACHE1 ring,
  the dirty list, the clear list, 2D state, gamma and overlay state;
- 1024 indirect draw commands with a 512-byte state snapshot, a
  320-byte extension record and a 320-byte texture record each (the draw
  slot count is one constant, `MAX_DRAWS`, that sizes these areas);
- the vertex program and its constants, immediate-mode vertices, and a
  4 MB scratch area for indices and inline vertex data;
- 256 vertex-state versions, so a state change between draws does not end
  a batch.

A batch ends when the colour surface changes, when a clear follows draws,
or when its draw slots run out (no new draw starts past 960 of the 1024
slots). A run of clears with no draws between
them is one batch (up to 256 clears).

## Parsing the push buffer

The parser is one GLSL source, `shaders/pushbuf_parse.glsl`, built two ways:

- **On the CPU** (`src/gpu/nv2a_cpu_pusher.cpp`): the same source compiled as
  C++ through a small GLSL-in-C++ layer (`src/gpu/nv2a_glsl_cpp.hpp`). One
  `dispatch()` writes exactly what one compute dispatch would. It works on a
  host-memory copy of the state buffer; the GPU then runs only the raster
  passes.
- **On the GPU** (`shaders/pushbuf_parse.comp.glsl`): one invocation parses,
  and the workgroup copies each draw's state.

`XERMU_PUSHER=auto|cpu|gpu`, or **Settings → Emulation → Push buffer parser**,
chooses. **Auto** (the default) starts on the CPU while the GPU parser's
pipeline builds in the background, then measures the parse cost per method
in about one-second windows (CPU, GPU, CPU) and keeps the cheaper parser for
the rest of the title. Both keep the same state, so the switch happens
between renders.

Under the lag model (the default, below) the CPU parser is always used;
the GPU parser and Auto apply only to the sync model (`XERMU_GPU_MODEL=sync`).
In the sync model the parser runs on the emulation thread: once per frame
when the frontend asks for it, and synchronously when the guest needs a
result (a DMA_GET read that would see the parser behind, idle polling loops,
HLT, the release of a software-method trap). A software-method trap ends the
guest's time slice.

## Lag model and render thread

By default (`XERMU_GPU_MODEL=lag`, since da419de3) the GPU runs a fixed
emulated time behind the guest, as a real GPU works behind the CPU:

1. A kick (a write of DMA_PUT) or a stall release is an input event, handled
   in order at its device time. A guest write of GET, PUSH0/1, DMA_PUSH or
   SUBROUTINE starts the pusher too.
2. The pusher runs, and its guest-visible effects (registers, the trap,
   flip counters, fence writes to RAM) are committed on the device event
   queue at `max(now + LAG, last due)`. LAG is 72 device ticks (about
   0.1 ms; `XERMU_RENDER_LAG_TICKS`, not measured on hardware).
3. Register reads see committed state; PGRAPH STATUS and DMA_PUSH read busy
   while effects are pending. A guest write of a pusher register, the PGRAPH
   surface, or a capture is a barrier that commits everything first.

With device threads on, the parse and render of each input run as a job on
a **render thread** (`XERMU_VK_RENDER_THREAD`, on by default); the effects
still commit at the same due times, so the guest sees the same state as
with the thread off. The emulation thread waits for the render thread only
at a commit whose job is not done (unless the stall scanner, which walks
the run's methods at the input, already has all of the run's effects), at a
barrier, at a CPU store into a page a pending job reads (the RAM watch),
and at a PGRAPH RDI access. A store into a page that pending jobs read only
as a texture copies the page first (64 slots of 4 KB) instead of waiting:
those jobs' parses read the copy, later jobs read RAM (bb9f11b6); a page a
vertex array also reads, or a full pool, still waits. A batch's
vertex arrays are copied out of guest RAM at the parse into a **vertex
arena** (`XERMU_VK_VERTEX_ARENA`), and a render's surface store is deferred
until something reads its pages. `XERMU_GPU_MODEL=sync` brings back the
previous model, in which the GPU's work finishes at the kick.

Measured when it became the default (45 guest seconds, against the sync
model): Gauntlet, Zapper, Half-Life 2 and Smashing Drive took less wall
time; Galleon and Fuzion Frenzy took more, where the CPU waits for the
render thread at most commits.

## Shared GLSL and C++ sources

New shader code is written so that it also compiles as C++, with a
conformance test that runs the C++ build against references:

| Shared source | Also used for | Test |
|---|---|---|
| `pushbuf_parse.glsl` (+ `nv2a_common`, `nv2a_vsh`, `nv2a_fetch`) | the CPU parser | `nv2a_unorm` |
| `nv2a_xform.glsl` | the vertex pre-transform pass | `nv2a_xform` |
| `nv2a_texdecode.glsl` | texel decode (shader and texture cache) | `nv2a_texdecode` |
| `nv2a_tex_key.glsl` | the fragment-shader variant key | `nv2a_tex_key` |
| `nv2a_filter.glsl` | the integer bilinear filter | `nv2a_filter` |
| the parser's `mark_dirty` | texture cache invalidation | `nv2a_texcache_dirty` |

Lookup tables (`NV_FMT_RECORD`, `NAMED_ATTRIBUTE`, `NV_METHOD_CODE`, the
dither mask, the fog EXP / EXP2 tables, the RCP / RSQ estimates, ILU
EXPP / LOGP) are defined once as `CONST_ARRAY`s. C++ indexes them
directly; shaders read them through `CTAB` / `CTAB4` (`nv2a_tables.glsl`)
from one read-only storage buffer at set 0 binding 12, which
`Nv2aCpuPusher::fill_const_tables()` fills at device init. A
constant-initialised array indexed at run time becomes a per-invocation
copy in glslang's SPIR-V; Mesa moves it to constant data, but Intel's
Windows compiler fills it in scratch memory on every invocation (Ford
Racing 2's fragment shader: 13.3 ns per fragment on Iris Xe against 1.8
on ANV before 36adcb1a). New shaders should not add such arrays.

## Drawing

An iteration runs a clear pass (compute, on guest RAM), a surface load
(compute: guest RAM to the render target, where formats are converted), the
draws, and a surface store (compute: render target back to guest RAM, only
inside the surface clip rectangle, and only for the rows a fragment reached:
each fragment flags its row before the depth and stencil tests). `shaders/surface.comp.glsl` holds the
load, store, clear and cull modes.

- **Draw submission.** With `drawIndirectCount` (and at least 1024 indirect
  draws) a batch is one `vkCmdDrawIndirectCount`. Otherwise a cull pass
  zeroes the unused slots, followed by one `multiDrawIndirect` call or one
  call per slot.
- **Submission size.** Each iteration's raster passes are recorded with the
  draw count the CPU already knows (`XERMU_VK_PIPELINED_RASTER=0` restores
  the older batched submissions). A submission is bounded to about 50 ms of
  GPU time, measured with timestamps (`XERMU_VK_SUBMIT_MS`), so a long batch
  does not trip a driver timeout.
- **Submissions in flight.** Up to 24 submissions are in flight
  (8138ec6e): a batch's later raster parts are recorded and submitted
  while the earlier ones still run (`XERMU_VK_SUBMIT_DEPTH=1` waits for
  each at once).
- **Host cost.** At debug log level a meter (`src/gpu/host_perf.hpp`)
  reports per half second of host time the shares the GPU was busy, the CPU
  waited for it and the renderer worked, so a host speed change (power
  plan, DVFS, thermal limits) shows up as a measurement on every OS.
- **Waiting.** A render waits on its fence in 2-second slices and gives up
  after 60 seconds, reporting a lost device instead of hanging
  (`src/gpu/gpu_fault.hpp`). The device is not recreated.

### Vertices

Vertex programs and fixed-function transform and lighting are
`nv2a_vsh.glsl` and `nv2a_xform.glsl`, run from `nv2a_draw.vert.glsl`. For
draws whose vertices the CPU knows, a compute pre-transform pass
(`nv2a_vxf.comp.glsl`) transforms each stream vertex once, and the draw
reads the results (`XERMU_VXF=0` turns this off).

### Fragments and raster operations

`nv2a_draw.frag.glsl` runs the texture stages and the register combiners and
does depth, stencil, blending and the zeta test in the shader itself: the
colour target is RGBA8 and the zeta target R32UI holding the raw Z16 or
Z24S8 word, so the arithmetic is the NV2A's, not the host GPU's fixed
function.
The signed blend equations (`FUNC_ADD_SIGNED`,
`FUNC_REVERSE_SUBTRACT_SIGNED`) add or subtract the source as a two's
complement byte and ignore the blend factors, as the hardware golden images
of `Blend_tests` show.

- With `VK_EXT_fragment_shader_interlock`, an ordered pixel interlock keeps
  primitive order.
- Without it, a portable build uses a per-pixel spinlock and a barrier after
  each draw slot (see [GPU requirements](#gpu-requirements-and-fallbacks)).
- Fragment-shader variants specialised on the combiner configuration and the
  texture-stage classes are built by a background thread; draws use the
  general shader until their variant is ready (at most 256 live,
  `XERMU_FS_VARIANTS=0` turns them off, `=2` builds each before its first
  draw).  A variant renders the same bytes as the general shader: the
  combiner arithmetic is `precise`, so the driver cannot fold a variant's
  constant control words into a differently rounded result.  Tested by
  rendering the golden disc both ways (`XERMU_FS_VARIANTS=0` and `=2`);
  `XERMU_FS_AXES=t` / `=c` key only the texture or the combiner axis, to
  find which one a difference comes from.
- Occlusion queries count passing fragments with atomics.

### Textures

By default each filter tap decodes its texel straight from guest RAM in the
fragment shader (`nv2a_texel.glsl`, `nv2a_texdecode.glsl`), and filtering is
integer-exact (`nv2a_filter.glsl`: 8-bit bilinear weights, rounding as the
hardware does).

A decoded-texture cache (`src/gpu/nv2a_vk_texcache.cpp`) is **on by default**
(`XERMU_TEXCACHE=0` turns it off). On an Intel Xe it once made Halo slower, so
that title is worth re-checking if it matters. When on, a compute pass decodes textures into a device-local arena, and entries
stay valid until the executor's page write watches (or a hash) show that
their guest memory changed. With the cache on and a driver that passes a
filter self-test, cached textures can also be sampled through the host GPU's
own filter.

### Render scale

Render targets can be allocated at up to 4× the guest resolution
(**Settings → Emulation → Render scale**, read when Xermu starts). The store
pass writes one sample per guest pixel back to RAM and scanout reads RAM,
so a higher scale does not yet give a sharper picture: upscaling is
planned.

## Scanout and presentation

Scanout copies the frame buffer at `PCRTC_START` out of guest RAM when the
display is latched, so a later write to that memory does not show early.
In the frontend the latch runs once per window frame on the emulation
thread, between time slices and while paused (`EmuThread::request_frame_hook`),
as a capture latches on its CPU thread: a page the GPU's pending work
guards faults into that thread's flush of the work and a wait for it
(`Executor::gpu_guard_fault`). Another thread must not run that flush; a
device thread reads such a page as it is, before the posted work's stores
(a picture half old). The window thread scans out the latest finished
latch and never reads guest RAM or takes the renderer lock, which a render
holds for as long as it takes. It shares only the device queue with the
renderer, under a lock of its own held for each submit, present or wait for
the device, and waits for its own frame and swapchain image one window
frame at a time (the window's messages go on meanwhile, over the last frame
shown). It acquires the swapchain image with a fence it waits for itself,
not a semaphore the submit waits for: on the shared in-order queue such a
GPU-side wait for the compositor would hold the guest's GPU work behind it.
A latch writes a display slot no frame in flight reads and is shown once
its copies are done.

When the window thread latched itself (until 2027-01), Jet Set Radio
Future on an Iris Xe stalled it for up to 4.3 s at such pages and up to
1.3 s behind renders (the window "did not update"), and it hung in the
fault handler at the game's loading screen (it ran the guest CPU thread's
flush beside that thread).

The mode comes from the kernel's `AvSetDisplayMode` values or the CRTC and
RAMDAC registers. Scanout also composites the PVIDEO overlay (YUY2/UYVY with
colour key, used for video playback) and applies the DAC gamma palette. A
720-wide mode scans out 720 pixels. Field-rendered displays are shown line
doubled (an interim "bob"; field parity is not modelled).

Presentation (`src/gpu/present_params.hpp`) is host-side only and never seen
by the guest: the Faithful preset (the default) shows the correct aspect
ratio, without cropping, sharply scaled. The settings for cable, signal,
interlace, colour and CRT looks exist (Authentic and Custom presets), but
those effects are **not applied yet**; neither is the guest's own flicker
filter, whose Conexant registers are decoded (`src/gpu/guest_display_filter.hpp`)
but only used by tests.

## Guest RAM and Vulkan

With `VK_EXT_external_memory_host` the renderer imports its own read-write
view of guest RAM (a second mapping of the same memory), zero copy, on Linux
and Windows. It does not import the emulator's own view, whose code pages
are write-protected for self-modifying-code detection. Without the extension
(or with `XERMU_VK_IMPORT=0`) guest RAM is mirrored into a host-visible
buffer before each render, and the ranges the GPU wrote are copied back.

## Pipelines

Pipelines are compiled on background threads when Xermu starts; the
frontend shows "Preparing the GPU shaders" and waits for them before it
starts a title. The GPU parser's pipeline is built only when it may be used.

## Checking accuracy

The renderer is compared against images captured on a console by abaire's
[nxdk_pgraph_tests](https://github.com/abaire/nxdk_pgraph_tests) (golden
results: [nxdk_pgraph_tests_golden_results](https://github.com/abaire/nxdk_pgraph_tests_golden_results)),
using `xermu_capture` headless with the `Raw` presentation preset. The test
XBEs and golden images are not part of this repository. Fixes record their
effect on the suites they touch in their commit messages, for example:

| Commit | Change | Effect on the golden pages |
|---|---|---|
| 36483fb | bump-environment matrix | Bump_map 3 → 32 of 41 |
| 5e8ef42 | ILU EXP/LOG and LIT from the hardware tables | 23 pages from mismatch to match, none the other way |
| f4d16f2 | cube map lookups with q = 0 | Texture_cubemap 65 → 83 of 83 |
| 3b1e911 | attributes at exact pixel centres | Depth_buffer_fixed_function 60 → 80 of 80 |

Speed-only changes (fragment-shader variants, the pre-transform pass, host
images) were checked to change no page in either direction.

Current scores and how to run the three legs: [testing.md](testing.md#nxdk_pgraph_tests-golden-images).

Beyond the golden images, the renderer and the NV2A's registers are checked
against values read on a console:

- The **Emusyne hardware research** probe (raddad772; results and notes
  CC-BY-4.0, [emusyne-hw-research](https://github.com/raddad772/emusyne-hw-research))
  reads registers and pixels on a retail console. Xermu runs the same probe
  and compares its output per section ([testing.md](testing.md#emusyne-hardware-probe)).
  Its results set, among others, the
  vertex fetch decoding of bytes and shorts, ARL, the pixel output
  conversions of the combiners, the PFIFO pusher's method state and
  shadows, PMC_ENABLE, the polygon offset slope and its depth clamp, the
  point sprite r coordinate, and the CPU's CPUID and CR0.ET.
- abaire's **nxdk_low_level_nv2a_tests** (public domain) check registers
  rather than images: PGRAPH RDI, M2MF strides and notifiers, the PTIMER
  alarm and ratio, and PFIFO's puller stop and 127-entry CACHE1
  ([testing.md](testing.md#nxdk_low_level_nv2a_tests)).
- Questions only hardware can answer are written as new nxdk_pgraph_tests
  and run on a console ([nv2a-xemu-lessons.md](nv2a-xemu-lessons.md)).
  The anti-aliased sample points come from the Smoothing_control hardware
  images.

The DMA pusher stops on a nested CALL, a RETURN with no subroutine, a
reserved command and GET past the push buffer's limit, stores the error
code in DMA_STATE as envytools documents it, and raises the DMA_PUSHER
interrupt. Each Kelvin method's parse path is
decided by one generated code per method (`nv2a_method_code.glsl`).

Known gaps: the sections the Emusyne probe still finds different (among
them point and line rasterisation, w-buffer values and texture filter
rounding), field parity, the guest flicker filter, and the hardware unknowns listed in
[nv2a-xemu-lessons.md](nv2a-xemu-lessons.md).

## Source map

| File | Role |
|---|---|
| `src/gpu/nv2a_vk_renderer.{hpp,cpp}` | device set-up and capabilities, buffers, pipelines, the render loop, latch and scanout |
| `src/gpu/nv2a_vk_frame.hpp` | glue between the NV2A model and the renderer: running the parser, display mode, overlay |
| `src/gpu/nv2a_cpu_pusher.{hpp,cpp}` | the CPU build of the GLSL parser |
| `src/gpu/nv2a_glsl_cpp.hpp`, `nv2a_texdecode_cpp.hpp` | GLSL types and built-ins for the C++ builds |
| `src/gpu/nv2a_vk_texcache.{hpp,cpp}` | decoded-texture cache, host images, self-tests |
| `src/gpu/nv2a_fs_key*.{hpp,cpp}` | fragment-shader variant keys |
| `src/gpu/present_params.hpp` | presentation presets |
| `src/gpu/gpu_fault.hpp` | lost-device handling |
| `src/gpu/nv2a_vk_profile.hpp` | `XERMU_GPU_PROFILE` timestamp profiler |
| `src/gpu/shaders/` | parser, draw, vertex, texture, surface, scanout and self-test shaders |
| `src/systems/microsoft/xbox/nv2a.hpp` | the NV2A register file and the parser hooks |
| `src/systems/microsoft/xbox/nv2a_thread.hpp` | an unused PFIFO thread |

## GPU Requirements and Fallbacks

**Required:** a Vulkan 1.2 device (the shaders are SPIR-V 1.5) with
`fragmentStoresAndAtomics`: the raster operations are storage-image writes in
the fragment shader. Every desktop driver, lavapipe/llvmpipe and MoltenVK have
both. The renderer also needs one storage-buffer binding as large as guest RAM.
Vulkan guarantees 128 MB of `maxStorageBufferRange`, which covers retail
(64 MB) and debug (128 MB) RAM. A 256 MB machine needs a driver that allows
more; lavapipe allows exactly 128 MB.

Everything else is optional. `Nv2aVkRenderer::prepare_device()` picks the paths
when the device is created, and logs them on the `[nv2a_vk] path:` line.
`XERMU_VK_DISABLE=interlock,dic,mdi,import,depthclamp,hostimg,uab,bc,timeline` (or `all`) forces the fallbacks on
a device that has the features, for testing.

| Optional feature | Without it | Cost |
|---|---|---|
| `VK_EXT_fragment_shader_interlock` (ordered pixel) | The portable build of the draw fragment shader. A per-pixel spinlock (one lock bit per pixel, R32UI image atomics) guards the raster operations instead; helper invocations skip it. Each draw slot is a separate call, with a fragment-to-fragment barrier after it. | Depth/stencil/blend updates stay atomic, and draws stay in primitive order. Overlapping primitives *within one draw* are applied in an order the hardware chooses. That is exact for opaque geometry, depth-tested geometry with distinct depths, and commutative operations. Blended self-overlap (text glyphs, particles) can differ in a few pixels. On the Intel Xe with interlock forced off, 0.003–0.03 % of the pixels differed. lavapipe shades in primitive order, so it showed no such differences. The runtime cost is small: NoSortAlphaBlend took 79 s instead of 74 s on ANV. |
| `drawIndirectCount` (with `maxDrawIndirectCount` ≥ 1024) | A compute pass (`surface.comp` mode 3) zeroes the instance count of the slots past the parser's draw count, then all 1024 slots are drawn. | Exact. The GPU walks 1024 commands per batch instead of the used ones. |
| `multiDrawIndirect` | The fixed-count fallback issues one `vkCmdDrawIndirect` per slot. | Exact. CPU recording time. |
| `VK_EXT_external_memory_host` | Guest RAM is mirrored into a host-visible buffer and synced around each render (also `XERMU_VK_IMPORT=0`). | Exact. A RAM copy per render (about twice the runtime on ANV with every fallback forced). |
| `depthClamp` | Depth is clipped by Vulkan instead of being culled or clamped per pixel as the NV2A does. | Primitives crossing the near or far plane may differ. |
| `textureCompressionBC`, descriptor indexing (with the texture cache on) | The cache keeps decoded RGBA8 data instead of BC images, and is not sampled through host images. | Speed only. |
| `pipelineStatisticsQuery`, timestamps | Profiling (`XERMU_GPU_PROFILE`) reports less. | None. |

Shader builds: the draw fragment shader is compiled to SPIR-V at build time
in three forms: with the ordered interlock, a portable one without it (the
interlock execution mode makes a module fail to load on devices without the
extension), and one for host-image sampling. The renderer creates pipelines
only for the forms the device can run; the other fallbacks use the same
modules. Fragment-shader variants are specialisations of these modules.

Timeline semaphores (Vulkan 1.2 `timelineSemaphore`) are used where the
device has them, with fences otherwise (`XERMU_VK_DISABLE=timeline` forces
the fences). The renderer does not use subgroup operations,
buffer device address, 8/16-bit storage, 64-bit types,
float controls, `vertexPipelineStoresAndAtomics` (the vertex shader reads its
buffers read-only), formatless storage images, or extended dynamic state. Its
storage-image formats (R8G8B8A8_UNORM, and R32_UINT with atomics) are ones
every Vulkan device supports. Its limits (2048² images, 16 bytes of push
constants, 64-invocation workgroups, 3 storage images and 2 storage buffers
per stage) are within the Vulkan minimums.

Not covered: a device without `fragmentStoresAndAtomics` (only some old
mobile GPUs) would need a compute rasterizer (binning plus per-tile in-order
raster operations in compute). That would be exact, but it is not
implemented.

## Planned

- Upscaling: keep render targets at the higher scale through scanout, then
  temporal upscalers; presentation only, allowed in online play.
- Texture dumping and replacement: disabled in online play (it can change
  what players see).
- Presentation effects (cable, CRT, the guest flicker filter) for the
  Authentic and Custom presets.

See [roadmap.md](roadmap.md).
