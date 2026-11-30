# Xbox Machine — Development Notes

Notes on the Xbox devices, the XBE loader and the HLE/LLE kernel modes,
moved out of DESIGN.md (which now describes the CPU core).  They were written
as the pieces were built and may lag the code in `src/xbox/`; the section
numbers are the old DESIGN.md ones.  For the planned Vulkan renderer see
NV2A_Emulation_Vulkan.md, for nboxkrnl NBOXKRNL_INTEGRATION.md.

#### 5.15 Xbox Physical Address Map ✅
```
Guest PA          Size       Type
──────────────────────────────────────────
0x00000000       64/128 MB   RAM (retail/devkit)
0x0C000000       128 MB      RAM mirror (NV2A tiling)
0xF0000000         1 MB      Flash ROM
0xFD000000        16 MB      NV2A GPU registers (MMIO)
0xFE800000         4 MB      APU / AC97 (MMIO)
0xFEC00000         4 KB      AC'97 controller, ACI (MMIO)
0xFED00000         4 KB      USB0 OHCI (MMIO); USB1 at 0xFED08000
0xFEF00000         1 KB      NVNet Ethernet (MMIO), IRQ 4
0xFF000000         1 MB      BIOS shadow (Flash alias)
```

Implemented in `src/xbox/` component files with `xbox_setup()` in `src/xbox/setup.hpp`:
- **RAM mirror** at 0x0C000000: reads/writes alias main RAM (modulo 64 MB).
- **Flash ROM** at 0xF0000000: 1 MB read-only, defaults to 0xFF (empty).
- **BIOS shadow** at 0xFF000000: maps to Flash ROM.
- **NV2A GPU stub**: register reads return realistic defaults (PMC_BOOT_0 chip
  ID, PFB_CFG0 memory config, PTIMER, PCRTC, PVIDEO). Writes update state.
- **APU stub**: all-zero reads, writes silently dropped.
- **AC'97 controller (ACI)**: codec mixer registers (AC'97 defaults, vendor ID
  of an ALC650; a write to the reset register resets them) and the bus master
  block: channel registers whose reset bit clears itself, Global Status
  reporting the primary codec ready, a free codec access semaphore.  No DMA
  or audio.  Named constants in the `ac97::` namespace.
- **PCI configuration space**: I/O ports 0xCF8/0xCFC with Xbox device table
  (Host Bridge, LPC, SMBus, NV2A, APU, USB×2, IDE, AGP bridge).  Named
  constants in `pci_cfg::` namespace.  All devices have correct BARs, IRQ lines,
  and class codes.  AGP bridge has Type 1 header with secondary bus.  Non-existent
  devices return 0xFFFFFFFF per PCI spec.
- **SMBus**: I/O ports 0xC000–0xC00E, status/control/address/data registers,
  auto-complete transactions, EEPROM read stub (device 0x54).
- **PIC**: full 8259A dual PIC (§5.18).
- **PIT**: full 8254 timer, ch0 → IRQ 0 (§5.18).
- **System Port B**: stub (timer 2 output bit).
- **Debug console**: I/O port 0xE9 (bochs-style putchar).

Test runner supports `--xbox` flag to use the full Xbox address map.
`MAX_IO_PORTS` increased from 16 to 64.

#### 5.16 NV2A GPU
**Priority: CRITICAL for games** — 16 MB of MMIO registers at `0xFD000000`.
Responsible for all graphics. The NV2A is an NV20-class GPU (GeForce 3 derivative).
This is by far the largest single implementation effort.

**Architecture:** per-block flat register arrays in `Nv2aState`, each indexed by
block-relative offset / 4.  Named constants in per-block namespaces (`pmc::`,
`pfifo::`, `ptimer::`, `pfb::`, `pcrtc::`, `pramdac::`, `pgraph_ctl::`, `pvideo::`,
`pbus::`).  Block routing in `nv2a_read`/`nv2a_write` maps the full NV2A offset to
the correct block array.  Special cases: W1C for interrupt status registers,
computed `PMC_INTR_0` and `PFIFO_CACHE1_DMA_STATE`, and PTIMER time reads from
the 64-bit nanosecond counter.  PFIFO CALL/RETURN uses the hardware-accurate
`CACHE1_DMA_SUBROUTINE` register (bits[28:2] = return addr, bit[0] = active).

**PTIMER (freerunning counter)** ✅ DONE

`Nv2aState::ptimer_ns` is a 64-bit monotonic nanosecond counter, advanced by
100 ns per executor tick (via `hw_tick_callback`).  MMIO reads:

| Register           | Offset     | Behaviour                                 |
|--------------------|-----------|-------------------------------------------|
| `PTIMER_NUMERATOR` | 0x009200  | Read/write clock multiplier               |
| `PTIMER_DENOMINATOR`| 0x009210 | Read/write clock divider                  |
| `PTIMER_TIME_0`    | 0x009400  | Low 32 bits of counter (bits [4:0] = 0)   |
| `PTIMER_TIME_1`    | 0x009410  | High 29 bits of counter (ns >> 32)        |
| `PTIMER_INTR_0`    | 0x009100  | Interrupt status (alarm fires bit 0)  |

This prevents Xbox kernel and game busy-wait loops that spin on PTIMER.

**PCRTC (vblank interrupt)** ✅ DONE

Periodic vblank interrupt (~60 Hz) from the NV2A CRTC:

- `PCRTC_INTR_0` (0x600100): bit 0 = vblank pending.  Write-1-to-clear.
- `PCRTC_INTR_EN_0` (0x600140): bit 0 = vblank interrupt enable.
- `PMC_INTR_0` (0x000100): read-only summary; bit 24 = PCRTC pending.
- `PMC_INTR_EN_0` (0x000140): master interrupt enable; bit 24 = PCRTC.
- **IRQ delivery**: when vblank fires and both PCRTC and PMC enables are set,
  the combined tick callback raises IRQ 1 on the PIC.  Games receive the
  interrupt, clear PCRTC_INTR_0 via W1C, send EOI to PIC.
- **Tick rate**: VBLANK_PERIOD = 16667 ticks (~60 Hz at 1 tick/trace).

**PFIFO (command FIFO engine)** ✅ DONE (DMA pusher + command parser + dedicated thread)

The DMA pusher reads NV2A push buffer commands from guest RAM and dispatches
them through a pluggable `MethodHandler` callback.  PFIFO runs on a dedicated
host thread (`src/xbox/nv2a_thread.hpp`), mirroring the real NV2A where the
PFIFO DMA engine operates independently from the CPU.  The guest CPU's only
interaction is writing `CACHE1_DMA_PUT`; the thread wakes via a condition
variable, drains the push buffer until `DMA_GET == DMA_PUT`, and goes back to
sleep.  This decouples GPU command processing from the CPU tick callback,
allowing true parallel execution.

Command format:

- **INCREASING** (type 0): `count` data dwords dispatched to consecutive
  methods starting at `method` (method, method+4, method+8, …).
- **NON_INCREASING** (type 4): `count` data dwords all dispatched to the
  same `method` (used for FIFO-style registers like vertex data submission).
- **JUMP** (bit [31:30] = 01): redirects DMA_GET to the target address.
- **CALL** (bits [1:0] = 10): saves DMA_GET to subroutine return register,
  jumps to target address. Single-level (no nested calls).
- **RETURN** (0x00020000): restores DMA_GET from saved return address.
- **NOP** (all-zero dword): silently skipped.

Each dispatched method calls `method_handler(user, subchannel, method, data)`.
When no handler is installed (default), methods are counted but discarded.
Diagnostic counters exposed as emulator extension registers:

| Extension Register    | Offset     | Description                      |
|-----------------------|-----------|----------------------------------|
| `FIFO_METHODS`       | 0x003F00  | Cumulative methods dispatched    |
| `FIFO_DWORDS`        | 0x003F04  | Cumulative dwords consumed       |
| `FIFO_JUMPS`         | 0x003F08  | Cumulative JUMP commands         |
| `FIFO_CALLS`         | 0x003F0C  | Cumulative CALL commands         |

Standard PFIFO registers:| Register              | Offset     | Behaviour                        |
|-----------------------|-----------|----------------------------------|
| `PFIFO_INTR_0`       | 0x002100  | Interrupt status (W1C)           |
| `PFIFO_INTR_EN_0`    | 0x002140  | Interrupt enable                 |
| `PFIFO_CACHES`       | 0x002500  | Reassign enable (bit 0)          |
| `PFIFO_MODE`         | 0x002504  | Per-channel DMA/PIO mode         |
| `CACHE1_PUSH0`       | 0x003200  | Push access enable (bit 0)       |
| `CACHE1_PUSH1`       | 0x003210  | Channel ID (bits 4:0)            |
| `CACHE1_DMA_PUSH`    | 0x003220  | DMA pusher enable (bit 0)        |
| `CACHE1_DMA_STATE`   | 0x003228  | Bit 0 = busy (GET ≠ PUT)        |
| `CACHE1_DMA_PUT`     | 0x003240  | DMA put pointer                  |
| `CACHE1_DMA_GET`     | 0x003244  | DMA get pointer                  |
| `CACHE1_PULL0`       | 0x003250  | Pull access enable (bit 0)       |
| `CACHE1_STATUS`      | 0x003214  | Bit 4 = empty (init: 0x10)       |
| `PFIFO_RUNOUT_STATUS`| 0x002400  | Bit 4 = empty (init: 0x10)       |

**PGRAPH (3D engine)** ✅ DONE (register file + state shadow)

Flat register file (`src/xbox/pgraph.hpp`) that captures GPU method calls
from the PFIFO DMA pusher.  `PgraphState` stores a `uint32_t regs[2048]`
array indexed by `method / 4`, covering the full 8 KB NV097 method space.
Some slots contain integer data, others IEEE 754 floats (e.g. viewport
offset/scale); typed access helpers `reg()`, `reg_float()`, `set_reg_float()`
read/write them appropriately.  Most methods store directly into the array;
special cases (BEGIN_END draw counting, CLEAR_SURFACE counting, VS program/
constant streaming uploads) have dedicated handling.

The register file covers:

- **Surface**: format, pitch, colour/zeta offsets, clip dimensions
- **Blend**: enable, src/dst factors, equation, colour
- **Depth/stencil**: test enable, function, mask, stencil ops
- **Rasterizer**: cull face, front face, shade mode, colour mask
- **Textures**: offset, format, control, filter, image rect (4 stages)
- **Vertex shader**: program upload (136 slots × 4 dwords), constant upload
  (192 × vec4)
- **Register combiners**: colour/alpha ICW/OCW (8 stages), specular/fog
- **Primitive**: BEGIN_END mode, draw count, clear count

The state shadow is wired via `Nv2aState::method_handler` so that every
method dispatched by the PFIFO thread updates the shadow automatically.
58-assertion C++ unit test (`src/test_pgraph.cpp`) verifies end-to-end:
push buffer commands → PFIFO parse → PGRAPH state capture.

| Register              | Offset     | Behaviour                        |
|-----------------------|-----------|----------------------------------|
| `PGRAPH_INTR`        | 0x400100  | Interrupt status (W1C)           |
| `PGRAPH_INTR_EN`     | 0x400140  | Interrupt enable mask            |
| `PGRAPH_FIFO`        | 0x400720  | FIFO access enable (bit 0)       |
| `PGRAPH_CTX_CONTROL` | 0x400170  | Channel context status           |

**PRAMDAC (PLL / video clock)** ✅ DONE (stub)

PLL coefficient registers for clock generation.  Defaults match the Xbox
retail hardware (crystal reference = 16.667 MHz):

| Register              | Offset     | Default      | Description           |
|-----------------------|-----------|--------------|-----------------------|
| `NVPLL_COEFF`        | 0x680500  | 0x00011C01   | GPU core PLL (~233 MHz) |
| `MPLL_COEFF`         | 0x680504  | 0x00011801   | Memory PLL (~200 MHz)   |
| `VPLL_COEFF`         | 0x680508  | 0x00031801   | Video pixel PLL (~25 MHz)|
| `PLL_TEST_COUNTER`   | 0x680514  | 0            | PLL test readback       |
| `GENERAL_CONTROL`    | 0x680600  | 0x00000101   | DAC control (read-only) |

#### 5.16a NV2A Rendering via Vulkan
**Priority: CRITICAL for visual output** — the NV2A GPU is emulated by
translating its fixed-function and programmable pipeline into Vulkan shaders
on the host GPU.  The design targets a **GPU-driven architecture** where the
CPU is entirely absent from the rendering data path after submitting dirty
pages and a Vulkan command buffer.

**Architecture overview:**

The NV2A is an NV20-class GPU (GeForce 3 derivative) with a fixed-function
transform & lighting pipeline, 4 texture combiners, vertex shaders (vs.1.1),
and register combiners for pixel shading.  Rather than software-rasterising
guest GPU commands, we translate them into equivalent Vulkan draw calls:

```
Guest push buffer (PFIFO DMA)
    │
    ▼
┌────────────────────┐
│  PFIFO Thread       │  Dedicated host thread; wakes on DMA_PUT write.
│  (host CPU thread)  │  Parses push buffer, dispatches NV097 methods.
└────────┬───────────┘
         │  (future: migrate to GPU compute shader)
         ▼
┌────────────────────┐
│  PGRAPH State       │  Shadow NV2A register state (combiners, textures,
│  Tracker            │  transforms, vertex formats, render targets)
└────────┬───────────┘
         │
         ▼
┌────────────────────┐
│  Shader Interpreter │  NV2A vertex shader → interpreted in SPIR-V VS/CS
│  (SPIR-V)           │  NV2A register combiners → interpreted in SPIR-V FS
└────────┬───────────┘
         │
         ▼
┌────────────────────┐
│  Vulkan Renderer    │  Dynamic state, GPU-generated draw calls
│                     │  Framebuffer → swapchain present
└────────────────────┘
```

---

**Memory model — single VkDeviceMemory allocation:**

The guest's 64 MB unified RAM is represented as one `VkDeviceMemory` allocation.
Multiple `VkResource` handles (buffers for vertex fetch / push buffer parsing,
images for textures) are bound to overlapping ranges of this allocation at
identity-mapped offsets — something Vulkan explicitly supports.

- A `VkBuffer` with `STORAGE_BUFFER | UNIFORM_TEXEL_BUFFER | SHADER_DEVICE_ADDRESS`
  usage covers the full 64 MB range for shader access.
- `VK_KHR_buffer_device_address` (core 1.2) provides a `uint64_t` GPU VA for the
  buffer.  Compute shaders dereference this directly via GLSL
  `buffer_reference` — the NV2A's flat address model maps one-to-one onto
  Vulkan's device address space, so surface/vertex/push-buffer pointers need
  no translation.
- On resizable-BAR hardware (all current discrete GPUs), the allocation uses
  `HOST_VISIBLE | DEVICE_LOCAL` and is **persistently mapped**.  Guest CPU writes
  from the JIT go directly into GPU memory at cache-line granularity with no
  driver involvement.  Dirty page tracking uses the page-protection system (§2.6).
- On non-BAR hardware, a staging buffer with `vkCmdCopyBuffer` for dirty ranges
  provides the fallback path.

---

**Texture handling — zero-copy Morton sampling:**

The NV2A stores textures in Morton (Z-order) swizzled layout.  Vulkan can bind
a `VkImage` and a `VkBuffer` to the same `VkDeviceMemory` region at the same
offset.  Combined with `VK_EXT_image_drm_format_modifier`, a `VkImage` is
created with a custom memory layout describing the Morton swizzle pattern.  The
hardware sampler then traverses NV2A-format memory directly — **no deswizzle
compute shader, no texture pool, no copy of any kind.**

- The `VkImage` shares physical memory with the guest RAM buffer.  JIT guest CPU
  writes go into the persistently-mapped buffer; the `VkImage` view at the same
  offset reads the same bytes.
- DXT1/DXT3/DXT5 compressed textures map directly to `VK_FORMAT_BC1/BC2/BC3`
  (native hardware decode).
- Each mip level and cube face has its own base address in PGRAPH.  Each level
  is a separate `VkImage` bound to `xboxMemory` at the level's guest base address.
- **Fallback:** on drivers without the specific Morton DRM format modifier, a
  small CS writes directly into `VkImage` memory (not a separate staging
  buffer).  This CS is triggered only on dirty pages — in the common case the
  `VkImage` view is already valid.
- **Invalidation:** tracked via the page-protection system (§2.6).  When a page
  containing texture data is written by the guest CPU, the texture is marked
  dirty and re-uploaded (modifier path) or re-deswizzled (fallback) on next GPU
  use.

---

**Pipeline state — extended dynamic state:**

`VK_EXT_extended_dynamic_state3` (core in Vulkan 1.3, universal desktop support)
exposes a `vkCmd*` call for nearly every NV2A pipeline state register, eliminating
PSO creation and state-object caching entirely:

| NV2A PGRAPH Register            | Vulkan Dynamic Command               |
|----------------------------------|--------------------------------------|
| `NV_PGRAPH_BLEND` (equation)    | `vkCmdSetColorBlendEquationEXT`      |
| `NV_PGRAPH_CONTROL_0` (alpha)   | `vkCmdSetAlphaToOneEnableEXT`        |
| `NV_PGRAPH_SETUPRASTER` (cull)  | `vkCmdSetCullModeEXT`                |
| `NV_PGRAPH_ZCOMPRESSOCCLUDE`    | `vkCmdSetDepthCompareOpEXT`          |
| `NV_PGRAPH_CONTROL_2` (stencil) | `vkCmdSetStencilOpEXT`               |
| `NV_PGRAPH_CONTROL_0` (fill)    | `vkCmdSetPolygonModeEXT`             |
| `NV_PGRAPH_CONTROL_0` (zbias)   | `vkCmdSetDepthBiasEnableEXT`         |
| `NV_PGRAPH_BLEND` (write mask)  | `vkCmdSetColorWriteMaskEXT`          |
| `NV_PGRAPH_BLEND` (logic op)    | `vkCmdSetLogicOpEXT`                 |

A pipeline is created once per render-pass configuration (colour format, depth
format, sample count) — a handful of variants total — and reused forever.
Zero PSO creation per draw, zero state-object cache, zero stalls on first-seen
state combinations.

---

**Push buffer replay on GPU:**

`VK_EXT_device_generated_commands` (cross-vendor since 2024: Nvidia, AMD, Intel)
allows a compute shader to write Vulkan command tokens into a buffer that the
GPU then executes directly, including state changes, descriptor updates, push
constant writes, and draw calls.

A CS parses the Xbox push buffer from guest RAM and emits one token per NV097
method:

- `NV097_SET_BLEND_EQUATION` → emit `TOKEN_SET_COLOR_BLEND_EQUATION`
- `NV097_DRAW_ARRAYS` → emit `VkDrawIndirectCommand` with topology-adjusted
  vertex count
- `NV097_SET_TEXTURE_OFFSET` → write texture descriptor into descriptor buffer
  via `VK_EXT_descriptor_buffer` (GPU-side descriptor updates, no CPU involvement)
- All other NV097 methods → corresponding dynamic state tokens or PGRAPH
  shadow writes

The CPU's per-frame sequence becomes:
1. `memcpy` dirty pages into persistently-mapped `xboxMemory` (near-free on BAR)
2. `vkCmdDispatch` push buffer parser CS
3. `vkCmdExecuteGeneratedCommandsEXT`
4. `vkQueueSubmit`

Every state change, descriptor update, and draw call within the frame is
determined and executed by the GPU.  The CPU issues ~6 Vulkan calls per frame.

---

**GPU-driven draw calls:**

The push buffer parser CS writes `VkDrawIndirectCommand` structs into a buffer.
`vkCmdDrawIndirectCount` executes all draws from this buffer in a single call —
the CPU never computes vertex counts or issues individual draw calls.

---

**Register combiner interpreter (fragment shader):**

The NV2A's 8-stage register combiner is translated to a GLSL fragment shader
ubershader that interprets raw PGRAPH register state at runtime.  This avoids
per-draw shader compilation — one precompiled shader handles all combiner
configurations.  Key design from the reference HLSL implementation:

- **Register file:** `vec4 Regs[16]` — all 16 PS register indices (ZERO, C0, C1,
  FOG, V0, V1, T0–T3, R0–R1, V1R0_SUM, EF_PROD) mapped to a flat array.
  Direct indexing replaces all switch-based register dispatch.  Writes to
  slot 0 (ZERO/DISCARD) are silently dropped.
- **Per-stage combiner:** Each stage decodes 4 packed uint32 registers from
  PGRAPH (COMBINECOLORI, COMBINEALPHAO, COMBINECOLORO, COMBINEALPHAO) into
  8 input bytes (A/B/C/D for RGB and alpha).  Each input byte encodes a 4-bit
  register index, 1-bit channel select (RGB vs alpha replicate), and 3-bit
  input mapping (unsigned identity/invert, expand, halfbias, signed identity,
  negate).  AB and CD products are computed (with optional dot-product mode),
  then MUX or SUM'd with bias/scale output mapping.
- **Input mapping:** 8 modes encoded in bits [7:5] of each input byte.
  Implemented as branchless movc chains — no switch, uniform wavefront
  execution.  Scalar `ApplyInputMappingScalar` variant for alpha path avoids
  ~12 wasted float ops per stage.
- **Output mapping:** Bias (subtract 0.5) and scale (×1/×2/×4/÷2) decoded
  once per stage via `exp2((m+1)&3 - 1)` — single SFU instruction.
- **NV2A math:** `nv2a_mul(a, b)` enforces 0 × anything = 0 per component,
  even when the other operand is inf or NaN.  Standard GPU math produces NaN
  for 0 × inf, breaking vertex transforms and combiner blending.
- **Final combiner:** EFG phase computes `E*F → EF_PROD` and
  `V1 + R0 → V1R0_SUM` (with optional complement/clamp), then ABCD phase
  produces `saturate(lerp(C, B, A) + D)` for RGB and `G` for alpha.
- **Texture stages:** 19 texture modes (PROJECT2D/3D, CUBEMAP, PASSTHRU,
  CLIPPLANE, BUMPENVMAP, BUMPENVMAP_LUM, BRDF, DOT_ST, DOT_ZW,
  DOT_RFLCT_DIFF, DOT_RFLCT_SPEC, DOT_STR_3D, DOT_STR_CUBE, DPNDNT_AR/GB,
  DOTPRODUCT, DOT_RFLCT_SPEC_CONST) with conditional pre-loads for source
  registers — early modes skip register reads entirely.
- **Dot mapping:** `ApplyDotMapping()` handles 8 modes (ZERO_TO_ONE,
  MINUS1_TO_1 D3D/GL/generic, HILO_1, HILO_HEMISPHERE D3D/GL/generic)
  with NV2A-accurate two's complement conversion.
- **Post-processing:** Per-stage `ApplyTexFmtFixup` (5 fixup modes for
  BGRA/ABGR/luminance/alpha-luminance/opaque-alpha), `PerformColorSign`
  (Xbox X_D3DTSS_COLORSIGN extension: expand [0,1]→[-1,1] or contract),
  `PerformColorKeyOp` (alpha/RGBA kill at 8-bit precision), `PerformAlphaKill`.
- **Alpha test:** Emulated in shader (`PerformAlphaTest`) since Vulkan has no
  fixed-function alpha test.  Quantizes both alpha and reference to 8-bit
  before D3DCMPFUNC comparison (NEVER/LESS/EQUAL/.../ALWAYS).
- **Fog:** Register file FOG slot carries fog color in RGB (from
  NV_PGRAPH_FOGCOLOR) and vertex fog factor in alpha.  Table fog modes
  (EXP, EXP2, LINEAR) computed per-vertex in the VS; result interpolated and
  blended in the PS.
- **Specialisation constants:** `NUM_STAGES` (1–8) and `NUM_TEXTURE_STAGES`
  (1–4) control loop unrolling.  The pipeline cache deduplicates variants.
- **Unique C0/C1 per stage:** When `PS_COMBINERCOUNT_UNIQUE_C0/C1` flags are
  set, each stage loads its own constant from the PGRAPH factor register array
  (COMBINEFACTOR0/1, stride 4 per stage).  Otherwise all stages share stage 0.
- **PGRAPH register access:** A `StructuredBuffer<uint>` (GLSL: SSBO) at
  binding t12 provides direct access to the full PGRAPH register file
  (2048 uint32, 8 KB).  Both VS and PS bind the same buffer.  Accessors:
  `PG_UINT(byteOff)`, `PG_FLOAT(byteOff)`, `PG_COLOR(byteOff)` (ABGR
  unpack: bits [0:7]=R, [8:15]=G, [16:23]=B, [24:31]=A → float4 RGBA).

---

**Vertex shader interpreter:**

Rather than recompiling each Xbox vertex shader program into host SPIR-V, a
single precompiled interpreter ubershader executes the raw NV2A microcode at
runtime.  Reference design from the HLSL implementation:

- **NV2A vertex ISA:** 136 instruction slots (XFPR — Transform Program RAM),
  each a 128-bit container with 92 bits of instruction data.  Dual-issue:
  MAC unit (13 opcodes: NOP/MOV/MUL/ADD/MAD/DP3/DPH/DP4/DST/MIN/MAX/SLT/SGE/ARL)
  and ILU unit (8 opcodes: NOP/MOV/RCP/RCC/RSQ/EXP/LOG/LIT) can execute in
  parallel.  Each instruction encodes 3 source inputs (A/B/C) with independent
  mux (R/V/C), register index, 8-bit swizzle, and negate bit, plus output
  destination with 4-bit writemask, temp register address, and output register
  address.
- **Interpreter state:** Per-vertex: `r[14]` (12 temp registers + 2 zero
  guards), `v[16]` (input attribute registers), `oRegs[16]` (output registers:
  oPos, oD0, oD1, oFog, oPts, oB0, oB1, oT0–oT3), `c[194]` (192 constants
  + 2 guards), `a0` (address register).
- **Guard register optimisation:** `r[]` and `c[]` are padded with zero-valued
  guard elements at both ends.  Runtime indices are biased by +1 and clamped,
  so out-of-bounds accesses (e.g. `c[-1]` via a0.x, or r13–r15) silently read
  zero — matching NV2A hardware behaviour without a branch.
- **Program start:** Read from `NV_PGRAPH_CSV0_C` register (CHEOPS_PROGRAM_START
  field, bits [15:8]).  Interpreter loops from start slot until FLD_FINAL bit
  or max 136 slots.
- **Dual-issue correctness:** When paired (both MAC and ILU active), all 3
  input values (A/B/C) are snapshot **before** either unit writes back.  ILU
  always writes to r1 when paired; otherwise shares the output address with MAC.
- **Context writes:** Output with `out_orb=0` writes back to the constant
  register shadow array (writable `c[]`), not to output registers.  Subsequent
  reads from the same program see the updated value.
- **ARL (Address Register Load):** `floor(a.x + 0.001)` with bias to compensate
  for GPU float precision on byte-normalised vertex attributes (NV2A normalises
  e.g. 17 to 17/255; GPU float may represent 16.9999 after ×255, yielding
  floor=16 without bias).
- **ILU special functions:**
  - `RCC`: sign-preserving clamp `clamp(|1/s|, 5.42e-20, 1.84e+19)` with sign
    bit copy.
  - `EXP`: returns `(2^floor(s), s-floor(s), 2^s, 1)` — exact floor (no ARL bias).
  - `LOG(0)`: returns `(-inf, 1, -inf, 1)` matching xemu consensus.
  - `LIT`: specular power clamped to ±(128 - 1/256).
- **Fog output remapping:** NV2A remaps oFog writes so the most significant
  masked component ends up in `.x` (the only component the rasterizer reads).
- **Output footer:** `reverseScreenspaceTransform(oPos)` reverses the Xbox
  screen-space scale+offset convention, `TEXCOORDINDEX` remapping routes
  texture coordinates to stages, and `xboxTextureScaleRcp` applies per-stage
  reciprocal texture coordinate scaling.

---

**Fixed-function vertex shader:**

For draws that don't use a programmable VS, a fixed-function pipeline shader
replicates NV2A's T&L hardware:

- **Vertex blending:** 1–4 world-view matrices blended with per-vertex weights
  from the weight attribute.  `VertexBlend_CalcLastWeight` computes the final
  weight as `1 - sum(prior weights)`.
- **Lighting:** Up to 8 lights (point, spot, directional) with per-light
  attenuation, range cutoff, spotlight falloff (`cos(alpha) - cos(phi/2)` /
  `cos(theta/2) - cos(phi/2)`).  Blinn-Phong specular with `SpecularEnable`
  zeroing specular colours when disabled.  Two-sided lighting: back-face
  uses `-Normal` for NdotL/NdotH.
- **ColorVertex:** Material sources (ambient/diffuse/specular/emissive) can
  read from vertex colour (D3DMCS_COLOR1/COLOR2) instead of material state,
  independently for front and back faces.  Only applied when the corresponding
  vertex register is declared present.
- **Fog:** Depth mode (Z, W, range-based, or vertex fog passthrough) and
  table mode (EXP, EXP2, LINEAR) computed per-vertex.

---

**Fixed-function pixel shader:**

For draws not using the register combiner (D3D8-style texture stage state):

- Up to 4 texture stages with D3DTEXTUREOP operations (22 ops: SELECTARG,
  MODULATE/2X/4X, ADD/ADDSIGNED/SUBTRACT/ADDSMOOTH, BLEND variants,
  DOTPRODUCT3, MULTIPLYADD, LERP, BUMPENVMAP).
- D3DTA arguments: DIFFUSE, CURRENT, TEXTURE, TFACTOR, SPECULAR, TEMP — with
  ALPHAREPLICATE and COMPLEMENT modifiers.
- Per-stage: color sign conversion, color key, alpha kill, bump environment
  matrix (2×2), format fixup (BGRA/ABGR/luminance/alpha-luminance/opaque-alpha).
- Alpha test emulated in shader.

---

**Passthrough vertex shader:**

For pre-transformed vertices (2D/HUD draws): vertex attributes are fetched from
the buffer, output registers assigned directly from input slots, and the screen-
space transform is reversed to produce clip-space coordinates.

---

**Vertex fetch and topology conversion:**

NV2A vertex data lives in guest RAM and is fetched directly via buffer device
address in the vertex shader.  The VS receives only `gl_VertexIndex`
(`SV_VertexID`) — all 16 vertex attributes are fetched from a storage buffer
containing the raw Xbox vertex stream data.

Per-attribute descriptors (byte offset, stride, format, stream base) drive a
format decode switch covering 20 Xbox vertex formats:

| Format           | Decode                                              |
|------------------|-----------------------------------------------------|
| FLOAT1/2/3/4     | Direct `uintBitsToFloat` loads                      |
| D3DCOLOR         | BGRA→RGBA byte unpack + normalise                   |
| SHORT2/4         | Signed 16-bit unnormalised → float                  |
| SHORT2N/4N       | Signed 16-bit normalised (÷32767)                   |
| NORMPACKED3 (CMP)| 11+11+10 signed packed: `(raw<<21)>>21` etc.        |
| PBYTE1/2/3/4     | Unsigned byte(s) normalised (÷255)                  |
| FLOAT2H          | Xbox "half" with W: {x,y,w} stored as 3 floats     |
| SHORT1/3/1N/3N   | 1 or 3 signed 16-bit values with W=1.0              |
| NONE             | Use sticky default value (NV2A register persistence) |

Topology conversion (no index buffer rewrite — VS computes source index from
host triangle vertex ID):

| NV2A Topology    | Host Topology | Index Arithmetic                     |
|------------------|---------------|--------------------------------------|
| Quad list        | Triangle list | 6 verts/quad: LUT `{0,1,2,0,2,3}`   |
| Triangle fan     | Triangle list | Apex=0, `(0, tri+1, tri+2)`          |
| Quad strip       | Triangle list | `{+0,+1,+2,+2,+1,+3}` per quad      |
| Line loop        | Line list     | `(seg, (seg+1) % N)` per segment     |
| Indexed (16/32)  | Passthrough   | Index buffer indirection + base vertex|

Unaligned reads are handled with shift-merge (`ReadU32`/`ReadU16`) since Xbox
vertex data is not guaranteed to be 4-byte aligned within streams.

---

**Shader caching:** NV2A programs are short (max 136 vertex shader instructions,
max 8 register combiner stages).  Compiled SPIR-V is cached keyed by the full
NV2A program state hash.  Cache hit → reuse `VkPipeline`; miss → compile + link.

---

**Framebuffer readback:** When the guest CPU reads from the framebuffer address
(`PCRTC_START`), a `VkBuffer` readback copies the rendered image into guest RAM
for CPU-side compositing or screenshot capture.

---

**Render pass architecture:**

Xbox games frequently render to a surface and then read it as a texture in the
same frame.  Vulkan render passes with explicit subpass dependencies declare
these transitions upfront, and `VK_DEPENDENCY_BY_REGION_BIT` keeps data in tile
cache between subpasses.  `VK_KHR_dynamic_rendering` (core 1.3) allows
attachment changes without pre-compiled `VkRenderPass` objects.

---

**Upscaling:**

- **Spatial upscalers** (bilinear blit, integer scale, FSR 1, NIS): no motion
  vectors required; work immediately.
- **Temporal upscalers** (FSR 2, FSR 3, XeSS, DLSS 3): require motion vectors
  and jitter injection.  All have native Vulkan SDKs.
  - **DLSS 3 frame generation** (Nvidia): available in Vulkan — combines
    temporal upscaling with optical-flow-based frame generation via
    `VK_NV_optical_flow`, effectively doubling output frame rate.
  - **FSR 3 frame generation** (AMD): also available in Vulkan — cross-vendor
    frame generation.
- **Jitter injection:** In the GPU-driven path, VS constants flow directly from
  guest CPU writes into guest RAM.  A two-pass approach handles this:
  (1) parser CS writes constants unconditionally; (2) a small serial CS scans
  completed constant writes for projection matrix candidates (perspective
  divide row, rotation column magnitudes, near/far ratio) and applies Halton
  jitter.  For known titles, a per-title override table lets the CPU write
  jitter directly into the mapped buffer before the parser runs.
- **Motion vectors:** The VS reprojects world-space vertex positions through
  the previous frame's VP matrix.  `prevVP` is maintained by copying the
  identified projection matrix slot at frame boundaries (64-byte `memcpy`).
- **Reactive mask:** The combiner interpreter fragment shader outputs a second
  attachment flagging reflection/emissive pixels for reduced temporal weight.
- **2D / HUD pass detection:** The `NV097_SET_TRANSFORM_EXECUTION_MODE` method
  in the push buffer identifies 2D passes.  Rendering switches to a native-
  resolution attachment via `vkCmdBeginRendering` parameter change.

---

**Texture replacement:**

- **Hashing:** xxHash64 over raw guest RAM bytes at the texture's surface
  address.  Computed on CPU from the persistently-mapped pointer with no GPU
  synchronisation.  Recomputed only when the texture's dirty page bit is set.
- **Replacement loading:** When a replacement asset is ready (loaded on a
  background thread), a standalone `VkImage` at replacement resolution with
  `VK_IMAGE_TILING_OPTIMAL` replaces the modifier-path image for that address.
  Descriptor buffer entry is updated atomically.
- **Non-replaced textures** continue using the modifier path (zero-copy).
- **Render target surfaces** skip the hash lookup — flagged when the surface
  address appears in a push buffer `NV097_SET_SURFACE_*` method.

---

**Per-frame CPU work summary:**

| Task                | Approach                                           |
|---------------------|----------------------------------------------------|
| Dirty page upload   | `memcpy` into BAR-mapped memory (near-free)        |
| Texture deswizzle   | None — VkImage reads NV2A memory directly           |
| Pipeline state      | GPU emits dynamic state tokens from push buffer     |
| Draw calls          | GPU writes+executes `VkDrawIndirectCommand`         |
| Vertex fetch        | VS from guest RAM device address                   |
| Topology convert    | In-shader `gl_VertexIndex` arithmetic              |
| Combiner interpreter| GLSL, specialisation constants                     |
| CPU per-frame calls | ~6 total                                           |

---

**Required Vulkan extensions:**

| Extension                              | Status              | Purpose                              |
|----------------------------------------|---------------------|--------------------------------------|
| `VK_KHR_buffer_device_address`         | Core 1.2            | Device address for guest RAM pointer |
| `VK_EXT_extended_dynamic_state3`       | Core 1.3 / universal| Replace PSO state objects            |
| `VK_EXT_image_drm_format_modifier`     | Universal desktop   | VkImage over Morton memory           |
| `VK_EXT_device_generated_commands`     | Nvidia/AMD/Intel    | GPU push buffer replay               |
| `VK_EXT_descriptor_buffer`             | Universal desktop   | GPU texture descriptor updates       |
| `VK_KHR_dynamic_rendering`            | Core 1.3            | Subpass-free render passes           |

All extensions marked "universal desktop" are available on RTX 20+, RX 5000+,
and Intel Arc.

---

**Implementation phases:**
1. Push buffer parser — decode NV2A methods from DMA push buffer (GPU-side CS)
2. PGRAPH state shadow — track all register combiner / vertex shader state
3. Vertex shader → SPIR-V compiler
4. Register combiner → SPIR-V fragment shader compiler
5. Vulkan render pass assembly — vertex buffers, textures, draw calls
6. Swapchain presentation — present rendered frame to host window
7. Upscaler integration — FSR 2/3, DLSS 3, jitter + motion vectors
8. Texture replacement — hash-based lookup, async background loading

---

**Known remaining NV2A items** (independent of Vulkan backend):
- `PSCompareMode` — per-stage 4-bit RSTQ clip-plane comparison (LT vs GE per
  component).  Reference implementation: `ApplyCompareMode()` in the RC
  interpreter's CLIPPLANE texture mode.
- `PSDotMapping` — 8 dot-product remapping modes (ZERO_TO_ONE, MINUS1_TO_1
  D3D/GL/generic, HILO_1, HILO_HEMISPHERE D3D/GL/generic).  Reference:
  `ApplyDotMapping()` and `ApplyDotMappingForStage()`.
- `PSInputTexture` — dependent-texture source stage routing (stage 2: 1-bit
  selector, stage 3: 2-bit selector, decoded from NV_PGRAPH_SHADERCTL bits
  12–27).  Reference: `GetSourceStage()`.
- `DOT_RFLCT_SPEC` — eye vector from VS output q-components (iT1.w, iT2.w,
  iT3.w), saved before DOTPRODUCT stages overwrite T registers.  Reference:
  `eyeVec` in the RC interpreter main().
- `DOT_RFLCT_SPEC_CONST` — simplified variant: eye=(0,0,1), saves one
  normalize() and one dot vs the general case.  Reference: implemented.
- Full `BUMPENVMAP` — perturbation via 2×2 BEM matrix (BUMPMAT00/01/10/11)
  from PGRAPH, with optional luminance (BUMPSCALE/BUMPOFFSET).  Reference:
  implemented in FetchTexture.
- Full `BRDF` mode — requires eye and light sigma vector inputs (stubbed in
  reference as simple 2D sample).
- Framebuffer readback — GPU→CPU path for guest CPU surface reads.
- `PREMODULATE` texture op — multiplies next stage's CURRENT by its texture.
- Fixed-function PS texture coordinate transforms (VS-side, per-stage
  TEXTURETRANSFORMFLAGS count + projected flag).
- Point sprite size attenuation (PointScaleABC in the fixed-function VS).

**Reference shader file inventory** (`doc/reference/`):

| File                                     | Purpose                             |
|------------------------------------------|-------------------------------------|
| `CxbxRegisterCombinerInterpreter.hlsl`   | RC ubershader (8-stage combiner + final combiner + texture fetch) |
| `CxbxRegisterCombinerInterpreterState.hlsli` | RC auxiliary cbuffer layout (C++/HLSL shared) |
| `CxbxVertexShaderInterpreter.hlsl`       | VS interpreter ubershader (136-slot NV2A microcode executor) |
| `CxbxVertexShaderInterpreterState.hlsli` | VS instruction field constants (C++/HLSL shared) |
| `CxbxFixedFunctionVertexShader.hlsl`     | Fixed-function T&L (lights, blending, materials, fog) |
| `CxbxFixedFunctionVertexShaderState.hlsli` | FF VS state block (transforms, lights, materials, modes) |
| `CxbxFixedFunctionPixelShader.hlsl`      | Fixed-function PS (D3DTEXTUREOP stages) |
| `CxbxFixedFunctionPixelShader.hlsli`     | FF PS state block (stage ops, args, bump env, fog, alpha test) |
| `CxbxVertexShaderPassthrough.hlsl`       | Pre-transformed vertex passthrough (2D/HUD) |
| `CxbxVertexFetch.hlsli`                 | Vertex fetch from ByteAddressBuffer (20 formats, topology) |
| `CxbxVertexShaderCommon.hlsli`           | VS I/O structs, fog formula, TEXCOORDINDEX |
| `CxbxVertexOutputFooter.hlsli`           | VS output: screen→clip, fog, texcoord remap, scale |
| `CxbxScreenspaceTransform.hlsli`         | Reverse Xbox screen-space transform |
| `CxbxPixelShaderInput.hlsli`             | PS_INPUT struct (matches VS_OUTPUT) |
| `CxbxPixelShaderFunctions.hlsli`         | Pure-math PS helpers (color sign, color key, alpha test, dot mapping, tex fmt fixup) |
| `CxbxPGRAPHRegs.hlsli`                  | PGRAPH register offsets + StructuredBuffer accessors |
| `CxbxNV2APixelShaderConstants.hlsli`     | PS_REGISTER/PS_CHANNEL/PS_INPUTMAPPING/PS_TEXTUREMODES constants (C++/HLSL shared) |
| `CxbxNV2AMathHelpers.hlsli`             | NV2A-accurate mul (0×anything=0), dot3, dot4 |

#### 5.17 APU (Audio Processing Unit) ✅ DONE (stub)

MCPX APU register stub at `0xFE800000` (4 MB).  The Xbox audio processor
has three sub-units: Voice Processor (VP), Global Processor (GP), and
Encode Processor (EP), plus a front-end and setup engine.

**Architecture:** flat `uint32_t regs[5120]` register array indexed by
MMIO offset / 4, with named constants in the `papu::` namespace.  Same
pattern as PGRAPH and NV2A.  MMIO handlers are trivial: reads return
`regs[off/4]`, writes store `regs[off/4] = val`.  Special cases:
W1C for `ISTS`/`GPISTS`/`EPISTS`, and `FETFORCE1` read always ORs in
`SE2FE_IDLE_VOICE` (bit 7) so games don't hang waiting for the voice
processor.

**Register blocks implemented:**

| Register              | Offset     | Behaviour                        |
|-----------------------|-----------|----------------------------------|
| `NV_PAPU_ISTS`       | 0x1000    | Interrupt status (W1C)           |
| `NV_PAPU_IEN`        | 0x1004    | Interrupt enable mask            |
| `NV_PAPU_FECTL`      | 0x1100    | Front-end control (method mode)  |
| `NV_PAPU_FECV`       | 0x1110    | Front-end current voice (read)   |
| `NV_PAPU_FESTATE`    | 0x1108    | Front-end state (0 = idle)       |
| `NV_PAPU_FESTATUS`   | 0x110C    | Front-end status (0 = not busy)  |
| `NV_PAPU_FETFORCE1`  | 0x1504    | FE test force 1 (bit 7 = idle)   |
| `NV_PAPU_SECTL`      | 0x2000    | Setup engine control (XCNTMODE)  |
| `NV_PAPU_XGSCNT`     | 0x200C    | Global sample counter            |
| `NV_PAPU_VPVADDR`    | 0x202C    | VP voice list base address       |
| `NV_PAPU_VPSGEADDR`  | 0x2030    | VP scatter-gather base           |
| `NV_PAPU_VPSSLADDR`  | 0x2034    | VP sample start list             |
| `NV_PAPU_GPSADDR`    | 0x2040    | GP scratch address               |
| `NV_PAPU_GPFADDR`    | 0x2044    | GP frame address                 |
| `NV_PAPU_EPSADDR`    | 0x2048    | EP scratch address               |
| `NV_PAPU_EPFADDR`    | 0x204C    | EP frame address                 |
| `TVL2D..NVLMP`       | 0x2054–74 | Voice list descriptors (2D/3D/MP)|
| `GPSMAXSGE..EPFMAXSGE`| 0x20D4–E0| SGE limits (GP/EP scratch/frame) |
| `NV_PAPU_GPRST`      | 0x3000    | GP reset control                 |
| `NV_PAPU_GPISTS`     | 0x3004    | GP interrupt status (W1C)        |
| `GPOFBASE0..GPOFCUR3` | 0x3024–5C| GP output FIFO (4 channels)      |
| `GPIFBASE0..GPIFCUR1` | 0x3064–7C| GP input FIFO (2 channels)       |
| `NV_PAPU_EPRST`      | 0x4000    | EP reset control                 |
| `NV_PAPU_EPISTS`     | 0x4004    | EP interrupt status (W1C)        |
| `EPOFBASE0..EPOFCUR0` | 0x4024–2C| EP output FIFO (1 channel)       |
| `EPIFBASE0..EPIFCUR0` | 0x4064–6C| EP input FIFO (1 channel)        |

All registers read sane defaults (0 = idle/no interrupts).  Writes are
accepted silently.  `ISTS` uses write-1-to-clear semantics.  This is
sufficient for games that probe audio hardware during init and don't hang
waiting for DSP status transitions.

**PCI identity:** Bus 0, Device 3, Function 0 — Vendor 0x10DE, Device 0x01B0.

**APU thread** (`src/xbox/device_events.hpp`, `apu.hpp`): each frame's work
(the setup engine's voice-list scan and the GP DSP run) is a job on the APU
thread, started by the CPU thread at the frame's device time with a copy of
the registers it uses.  Its guest-visible results (XGSCNT, voice-list and
FIFO pointers, idle voices and so FE traps, ISTS and the interrupt) are
committed on the CPU thread `APU_COMMIT_LAG_TICKS` (one frame) later, through
the device event queue; the CPU waits there if the frame is not done.  The
register file stays the CPU thread's; CPU accesses to the GP window wait for
the frame job.  `XERMU_DEVICE_THREADS=0` (or `XboxOptions::device_threads =
false`) runs the jobs inline on the CPU thread, deterministically: the same
results at the same device times.

**Test:** `tests/apu.asm` — 20 assertions covering init defaults, R/W, W1C,
FETFORCE1 idle-voice, VP addresses, voice lists, SGE limits, GP/EP FIFOs.

**Audio backend — Cubeb (cross-platform):**

Host audio output uses [Cubeb](https://github.com/mozilla/cubeb) (Mozilla's
cross-platform audio library, used by Firefox).  Cubeb provides a single C
callback API that wraps native backends:

| Platform | Cubeb backend |
|---|---|
| Windows | WASAPI |
| Linux | PulseAudio / ALSA |
| macOS | CoreAudio |
| Android | AAudio / OpenSLES |

Integration via CMake `FetchContent` (same pattern as Zydis).

The Cubeb stream model maps to the MCPX APU pipeline:

| MCPX sub-unit | Cubeb equivalent | Role |
|---|---|---|
| VP (Voice Processor) | Software mixer input (up to 256 voices) | Per-voice ADPCM decode, pitch shift, volume envelope |
| GP (Global Processor) | Mix buffer + DSP callback | Global mix, reverb/chorus DSP effects |
| EP (Encode Processor) | Output stream → host device | Final stereo/5.1 output |

**Mixbin architecture:**

The Xbox APU does **not** mix voices directly to speaker channels.  Instead,
each voice routes its output to one or more of 32 **mixbins** — numbered
intermediate accumulation buffers.  The GP DSP program then reads mixbins
as inputs and writes processed audio to the EP output channels.

Standard mixbin assignments (set by `DirectSound::SetMixBinVolumes`):

| Mixbin | Channel / Purpose |
|---|---|
| 0 | Front Left |
| 1 | Front Right |
| 2 | Center (5.1 only) |
| 3 | LFE / Subwoofer (5.1 only) |
| 4 | Rear Left (surround) |
| 5 | Rear Right (surround) |
| 6–19 | Xbox DSP effect sends (reverb, chorus, etc.) |
| 20–31 | Custom / game-defined |

Each voice descriptor contains a `MixBinVolumes[8]` array specifying
which mixbins receive output and at what volume (0x0000–0xFFFF linear).
A typical stereo voice writes to mixbins 0+1; a 3D-positioned voice
writes to mixbins 0–5 with computed panning coefficients.

**Implementation with Cubeb:**

The Cubeb output stream must be **multi-channel** (not just stereo) to
preserve the mixbin routing:

1. Query host channel layout via `cubeb_get_preferred_channel_layout()`.
2. Create output stream with matching channel count (stereo, 5.1, or 7.1).
3. In the software mixer:
   - Accumulate each active voice into its target mixbin buffers.
   - Apply per-voice `MixBinVolumes[]` coefficients during accumulation.
   - Run a minimal GP stub: sum mixbins 0–5 into the 6-channel output.
     Mixbins 6–19 (DSP sends) are processed by a software reverb/chorus
     if enabled, otherwise silently dropped.
4. Downmix to the host channel count if needed (e.g. 5.1→stereo).

This preserves spatial audio information through the pipeline rather than
premixing everything to stereo at the VP stage.

Implementation plan:
1. `cubeb_init()` on xbox_setup(), create a multi-channel output stream
   (48 kHz float32, channel count matching host, ~10 ms latency target).
2. VP voice activation: when guest writes a voice descriptor with
   `NV_PAPU_VOICE_ON`, add the voice to an internal active-voice list.
   Each voice tracks format (PCM8/PCM16/ADPCM), pitch, volume,
   buffer pointer into guest RAM, and mixbin routing (8 destinations +
   volumes from the voice descriptor).
3. GP mixing: the Cubeb data callback (fired from audio thread) iterates
   active voices, decodes/resamples, and accumulates into 32 mixbin
   buffers weighted by `MixBinVolumes[]`.  Mixbins 0–5 map to output
   channels; mixbins 6+ feed a software reverb/chorus if present.
   Single lock-free ring buffer for voice-list thread safety.
4. EP output: Cubeb writes the final mixed/downmixed buffer to the host
   audio device.  Downmix matrix applied if host has fewer channels
   than the active mixbin set (e.g. 5.1→stereo fold-down).
5. Tick integration: VP voice list scanned each frame (~60 Hz) to
   start/stop voices matching guest state changes.  No per-sample
   emulation of the DSP — software mixing in the Cubeb callback.

**Input backend — SDL2/SDL3:**

Controller and keyboard input uses SDL (Simple DirectMedia Layer).  SDL
provides cross-platform gamepad support with hot-plug, rumble, and
dead-zone handling:

| Platform | SDL backend |
|---|---|
| Windows | XInput / DirectInput |
| Linux | evdev / udev |
| macOS | IOKit / GameController.framework |
| Android | NDK input |

The Xbox has 4 USB gamepad ports.  Each maps to an SDL `GameController`
instance.  Guest reads gamepad state via the OHCI USB controller or XInput
HLE stubs — the input backend translates host button/axis state into the
Xbox gamepad report format (digital buttons, analog triggers, thumbsticks).

**UI framework — Dear ImGui:**

Debug/configuration overlay uses [Dear ImGui](https://github.com/ocornut/imgui).
ImGui integrates directly with the Vulkan rendering backend (same swapchain):

- Trace cache inspector (hit counts, hot traces)
- Register/memory watch windows
- GPU state viewer (NV2A PGRAPH, PFIFO status)
- Performance counters (traces/sec, JIT compile rate)
- Configuration: controller mapping, video settings, upscaling options

Rendered as an overlay pass after the guest framebuffer presentation.
No separate window system dependency — ImGui uses the existing Vulkan
device/swapchain created for NV2A rendering.

#### 5.18 Other Devices ✅ DONE

**8259A PIC (Programmable Interrupt Controller)** ✅ DONE

Dual 8259A PIC (master at 0x20-0x21, slave at 0xA0-0xA1) with full
initialization and operation:

- **ICW1-4 init sequence**: cascade/single mode, vector base programming,
  cascade identity, 8086 mode, auto-EOI option.
- **IRR/ISR/IMR registers**: interrupt request, in-service, and mask registers
  with proper read-back via OCW3.
- **OCW2 EOI**: non-specific and specific end-of-interrupt commands.
- **Priorities**: fully nested; a request interrupts only above every line
  in service.  INTA with nothing pending gives IR7's vector (spurious).
- **Cascade**: slave on master IRQ 2, which follows the slave's INT output;
  slave provides vector on cascade ack (IR7's on the slave if spurious).
- **Edge/level (ELCR 0x4D0/0x4D1)**: read/write, masked as xemu's (PIIX)
  ELCRs: IRQ 0-2, 8 and 13 are edge only.  An edge line latches IRR when
  raised (Xermu devices raise again for each event) and INTA consumes it.  A
  level line (ELCR bit, or LTIM in ICW1) requests while it is held: INTA
  leaves IRR set, so a line still asserted at the EOI interrupts again, and
  ICW1 keeps the held level lines' requests (it clears only edge latches).
  Lowering a line withdraws its request in both modes.  oxkrnl and
  nboxkrnl set the bits of LevelSensitive interrupts (D3D's NV2A IRQ 3);
  nboxkrnl's CMOS IRQ 8 stays edge (masked).  The HLE does not use the
  PIC: it calls ISRs from device state (`line_pending`, bootstrap.hpp).
- **Integration**: `PicPair` struct in `src/xbox/pic.hpp`, wired to executor via
  `irq_check`/`irq_ack` function pointers.  Devices call `pic.raise_irq(N)`
  and `pic.lower_irq(N)` to drive lines.  Test-only I/O port 0xEB triggers
  IRQs for testing; `test_pic8259` covers edge against level, a line held
  across INTA, ICW1 re-initialisation, priorities and the cascade.

Remaining devices:

**8254 PIT (Programmable Interval Timer)** ✅ DONE

3-channel 8254 PIT (ports 0x40-0x43), channel 0 wired to IRQ 0 on the PIC:

- **Mode/command register** (port 0x43): channel select, access mode
  (lobyte/hibyte/both), operating mode, BCD/binary.
- **Operating modes**: mode 0 (one-shot interrupt on terminal count),
  mode 2 (rate generator / periodic), mode 3 (square wave).
- **Counter latch**: OCW latch command for reading counter mid-count.
- **Tick callback**: `pit_tick_callback` wired to executor's `tick_fn`,
  called once per trace dispatch.  Decrements ch0 counter; fires IRQ 0
  on the PIC when counter reaches zero.
- **Backward-edge linking suppressed**: `try_link_trace` skips backward
  edges (`target_eip ≤ source_eip`) so loops always return to the run
  loop for device ticks and IRQ delivery.

Remaining devices:
- SMBus — implemented (see below)
- IDE controller — implemented (see below)
- USB OHCI — implemented (see below)
- NVNet Ethernet and the user-mode NAT — implemented (see below)
- PCI configuration space — implemented
- MCPX boot ROM — implemented (see below)

**IDE Controller (ATA)** ✅ DONE

Dual-channel ATA controller (PCI Bus 0, Dev 9) with standard I/O ports
(`src/xbox/ide.hpp`):

- **Primary channel** (HDD): 0x1F0–0x1F7 (task file), 0x3F6 (control/alt status), IRQ 14
- **Secondary channel** (DVD): 0x170–0x177 (task file), 0x376 (control/alt status), IRQ 15
- **Bus master** (BAR4 = 0xFF60): command, status, PRD table address; primary at +0, secondary at +8

Only device 0 exists on each channel: with device 1 selected, status reads 0
and commands are ignored.  Port 1 reads ERROR and writes FEATURES (separate
registers); port 7 reads STATUS (acknowledging INTRQ) and writes COMMAND.
Commands complete synchronously; BSY is only seen during a software reset.

**ATA commands (hard disk, LBA28):**

| Command | Opcode | Behaviour |
|---|---|---|
| READ SECTORS | 0x20, 0x21 | PIO data-in, one sector per DRQ block |
| WRITE SECTORS | 0x30, 0x31 | PIO data-out, one sector per DRQ block |
| READ / WRITE MULTIPLE | 0xC4 / 0xC5 | PIO, SET MULTIPLE MODE sectors per block (aborted while disabled) |
| SET MULTIPLE MODE | 0xC6 | 0 (off) or a power of two up to 16 (IDENTIFY word 47); word 59 follows |
| READ / WRITE DMA | 0xC8, 0xC9 / 0xCA, 0xCB | Bus-master DMA |
| READ VERIFY, SEEK, RECALIBRATE | 0x40, 0x41, 0x70, 0x10 | No data; IDNF past the capacity |
| IDENTIFY DEVICE | 0xEC | PIO data-in of the identify block |
| SET FEATURES | 0xEF | Transfer mode (0x03) shows in IDENTIFY words 63 / 88 |
| EXECUTE DEVICE DIAGNOSTIC | 0x90 | Signature, error = 0x01 |
| Power management, FLUSH CACHE, INITIALIZE DEVICE PARAMETERS | 0xE0–0xE7, 0x91 | Succeed; CHECK POWER MODE reports active |
| Unknown | * | ERR + ABRT (status = 0x51, error = 0x04) |

**PIO sequencing** (ATA PIO data-in / data-out protocols): a data-in command
raises DRQ and INTRQ for each block, and none after the last; a data-out
command raises DRQ without INTRQ for the first block, then INTRQ after each
block it took, the last one included.  The sector count counts down and the
LBA registers hold the sector in the buffer, so at the end the count is 0 and
the LBA is the last sector transferred.  A sector count of 0 means 256.  The
data port takes 16- and 32-bit accesses.

**Bus-master DMA:** the transfer runs when both the DMA command is issued and
the bus master is started (either order), through the PRD table in guest RAM
(address, byte count with 0 = 64 KB, end-of-table bit 31).  At the end the
bus-master status has IRQ set and ACTIVE cleared, or ACTIVE still set when the
table describes more than the transfer (PIIX semantics); a table that runs out
first leaves the command waiting; a region outside RAM sets the error bit and
aborts the command.

**Interrupts:** INTRQ is asserted while an interrupt is pending, nIEN is clear
and device 0 is selected; reading STATUS (not the alternate status) clears
it.  It reaches the PIC through `IdeState::set_irq` (setup.hpp).

**Software reset:** SRST set makes the channel busy and ends any transfer;
clearing it loads the signature (sector count / LBA low = 1, LBA mid/high =
0 or 0x14/0xEB for ATAPI), error = 0x01 and status = 0x50.

**Disk backing:** Set `IdeChannel::image_data` / `image_size` to a raw
sector image (512 bytes per sector).  No image, or a sector past its end,
reads as zeros and writes are discarded; past `capacity` (IDENTIFY words
60–61, 16383×16×63 sectors by default) a command fails with IDNF.

**Device identity:** Primary master = "XBOX HDD" (LBA, DMA, multiple up to
16), secondary master = "XBOX DVD" (ATAPI CD/DVD).  The DVD drive aborts ATA
commands other than its own set and shows the PACKET signature.

**DVD drive (ATAPI):** IDENTIFY PACKET DEVICE (ATAPI, CD/DVD, removable,
12-byte packets, DMA), DEVICE RESET, EXECUTE DEVICE DIAGNOSTIC, and PACKET.
PACKET raises DRQ for the packet without INTRQ (DRQ type 00) with interrupt
reason C/D = 1.  A PIO data phase goes in DRQ blocks of at most the byte
count limit given with PACKET (LBA mid/high; 0 or 0xFFFF taken as 0xFFFE),
each with its byte count, interrupt reason I/O and INTRQ; the status phase
has interrupt reason C/D + I/O and INTRQ.  With features bit 0 the data goes
through the bus master instead.  Errors are CHECK CONDITION: ERR, the sense
key in error bits 7:4, the details for REQUEST SENSE.

| Packet command | Opcode | Behaviour |
|---|---|---|
| TEST UNIT READY | 0x00 | NOT READY / MEDIUM NOT PRESENT without a disc |
| REQUEST SENSE | 0x03 | 18-byte fixed-format sense, then cleared |
| INQUIRY | 0x12 | CD/DVD device, removable, "XBOX DVD" |
| START STOP UNIT, PREVENT ALLOW MEDIUM REMOVAL | 0x1B, 0x1E | Succeed |
| READ CAPACITY | 0x25 | Last LBA, 2048-byte blocks |
| READ(10), READ(12) | 0x28, 0xA8 | 2048-byte sectors; LBA OUT OF RANGE past the end |
| SEEK(10) | 0x2B | Range check |
| MODE SENSE(10) | 0x5A | Pages 0x01, 0x2A, 0x3E, 0x3F (all); changeable = none; saved values not supported |
| MODE SELECT(10) | 0x55 | Parameter list taken and ignored |
| Others | * | ILLEGAL REQUEST / INVALID COMMAND OPERATION CODE |

The disc is read only: `IdeChannel::attach_disc` (memory) or `open_disc`
(a file, read on demand).  The BIOS and guest-kernel boots open
`BootConfig::dvd_path` (`--dvd <image>`, or Settings → General → DVD drive);
HLE boots keep their host-folder D: and leave the drive empty.  An XISO has the XDVDFS volume descriptor at
sector 32; a full disc dump has its game partition at 0x18300000, which then
becomes LBA 0, as the drive presents it after authentication.  The Xbox
security page (0x3E, the DVDX2 authentication page) reports what a drive
reports for an authenticated Xbox disc (partition area, CDF valid,
authenticated = 1), and zeros for other media; the challenge/response is not
emulated (nboxkrnl and Cxbx-R answer the same way at the IOCTL level; xemu
has no 0x3E page).  No unit attention is posted.

**Tests:** `tests/ide.asm` (init status, task-file R/W, IDENTIFY, SET
FEATURES, unknown command, alternate status, software reset, ATAPI PACKET +
INQUIRY), `tests/ide_dma.asm` (bus-master registers),
`src/tests/test_ide_ata.cpp` (multi-sector PIO, READ/WRITE MULTIPLE, DMA,
nIEN, SRST, device 1, IDNF) and `src/tests/test_ide_atapi.cpp` (the packet
command set, byte-count-limited PIO, DMA, sense data, a synthetic XDVDFS
image in memory and in a file).

**SMBus Controller** ✅ DONE

I/O ports 0xC000–0xC00F (MCPX), devices on the I²C bus:

**Architecture:** flat `uint8_t regs[16]` array indexed by `(port & 0xF)`,
with named constants in the `smbus::` namespace.  Reads return `regs[r]`,
writes store `regs[r] = val`.  STATUS is W1C; CONTROL write triggers the
SMBus transaction (auto-complete with status bit 4 set).

- **EEPROM (24C02)** at address 0x54: 256-byte Xbox EEPROM with factory defaults
  — game region (NTSC-NA), serial number, MAC address, video standard
  (NTSC-M), language (English), DVD region.  Byte read and byte write.
- **SMC (PIC16LC)** at address 0x10: system management controller stub.
  Reports version (0xD0 = v1.0 retail), tray state (closed), CPU/MB
  temperatures, AV pack (HDTV, 0x01 as in xemu).  Write commands silently accepted.
- **Video encoder**: one of Conexant CX25871 (0x45, the default), Focus
  FS454 (0x6A) or Xcalibur (0x70), chosen by `XboxOptions::video_encoder`
  (the frontend's `video_encoder = conexant|focus|xcalibur`).  The one
  present is a 256-byte register file as in xemu (byte, word, send/receive
  and block-read protocols); the absent two do not acknowledge: status bit
  2 (protocol error) instead of the done bit.
- **Protocol**: address + command + data registers, control write triggers
  transaction, status W1C with done bit.

**USB OHCI Controllers** ✅ DONE (stub)

Two OHCI USB host controllers (PCI Bus 0, Dev 4 and Dev 5), each with a
4 KB MMIO register space:

- **USB0** at `0xFED00000`: gamepad ports 1-2
- **USB1** at `0xFED08000`: gamepad ports 3-4

OHCI operational registers:

| Register            | Offset | Behaviour                                |
|---------------------|--------|------------------------------------------|
| `HcRevision`        | 0x00   | Read-only: 0x0110 (OHCI 1.1)            |
| `HcControl`         | 0x04   | Host controller functional state          |
| `HcCommandStatus`   | 0x08   | Bit 0 = reset (auto-clear, re-inits)     |
| `HcInterruptStatus` | 0x0C   | Interrupt event bits (W1C)                |
| `HcInterruptEnable` | 0x10   | Enable mask                               |
| `HcInterruptDisable`| 0x14   | Write-only: clears enable bits            |
| `HcFmInterval`      | 0x38   | Frame interval (default 0x27782EDF)       |
| `HcFmRemaining`     | 0x3C   | Remaining bit-times (stub: returns ~10K)  |
| `HcRhDescriptorA`   | 0x48   | NDP = 2 (2 downstream ports)              |
| `HcRhPortStatus[N]` | 0x54+  | Per-port status (no devices attached)     |

PCI config: vendor 0x10DE, device 0x01C2, class 0x0C/0x03/0x10.
BAR0 pre-set to the MMIO base address.

12-assertion test (`tests/usb.asm`): register defaults, reset, W1C,
enable/disable, PCI vendor/device/BAR readback.

**NVNet Ethernet** ✅

`src/xbox/nvnet.hpp`: the MCPX Ethernet controller at `0xFEF00000` (PCI
0:7.0, 10DE:01C3; IRQ 4), driven by XNet's driver, which titles link in.

- Transmit and receive descriptor rings in guest RAM (8 bytes: buffer,
  length, flags).  A frame may span transmit descriptors up to LASTPACKET;
  receive buffers are handed over with AVAIL and come back with the
  frame's length and DESCRIPTORVALID.  `TX_RX_CONTROL` kicks, resets the
  ring pointers and clears the interrupts.
- PHY 1 on the MDIO bus: with a backend attached the link comes up an
  autonegotiation time after a reset, with a MII link-change interrupt.
  `PhyInitialize` and `PhyGetLinkState` (HLE) use the same PHY.
- Receive filtering (broadcast, the MAC, masked multicast, promiscuous);
  `IRQ_STATUS & IRQ_MASK` on IRQ 4, write one to clear.
- A `NetBackend` takes transmitted frames; received frames are queued from
  any thread and moved into the ring every millisecond of device time.

`src/xbox/net_nat.hpp` is the backend (`XboxOptions::network`): a user-mode
NAT with the guest at 10.0.2.15 (DHCP), the gateway 10.0.2.2 (the host's
127.0.0.1) and DNS at 10.0.2.3 (answered from the host resolver), a host
UDP socket per guest source port, and TCP connections the guest opens made
from the host (non-blocking connect; the bytes relayed in order within the
guest's window, retransmitted toward it).  No ICMP or inbound connections;
LAN broadcasts stay inside.

The EEPROM (`src/xbox/eeprom.hpp`) can be the user's own dump: its serial,
MAC, online key, video standard and user settings back
`ExQueryNonVolatileSetting` and the SMBus EEPROM, and with the user's
EEPROM key its security section (HDD key → `XboxHDKey`, game region).

Tests: `test_nvnet`, `test_net_nat` (host loopback only), `test_eeprom`.

**Title updates (HLE)** ✅

Online, a title can download a title update and run it from then on.  The
mechanism, read from the XAPI and XONLINE code linked into the titles
(Ultra Bust-A-Move, XDK 5849) and from Cxbx-Reloaded's kernel
(`CxbxKrnl.cpp` XeImageFileName, `XLaunchNewImageA` in
`Xapi.cpp.unused-patches`):

- *Relaunch.*  `XLaunchNewImage` writes `LaunchDataPage`, a 4 KB page from
  `MmAllocateContiguousMemory` (+0 launch type, +4 title id, +8
  `szLaunchPath[520]` as `<directory>;<file>` for `D:\` images or a full
  object name, +0x210 flags, +0x400 launch data), and calls
  `HalReturnToFirmware(QuickReboot)`.  XAPI accepts only `D:\...`,
  `T:\$u\...` (as `\Device\Harddisk0\Partition1\TDATA\<id>\$u\...`) and,
  for the dashboard, `Y:\...`.  The next kernel sets `XeImageFileName` from
  the path (`\Device\CdRom0\default.xbe` on a cold boot from the disc).
- *Install.*  When sign-in reports a required update the title calls
  `XOnlineTitleUpdate`, which relaunches into the update installer:
  `T:\$u\update.xbe` if a valid one is installed, else the disc's
  `D:\update.xbe`.  The installer writes the update to `T:\$u` with a signed
  `contentmeta.xbx`.
- *Run.*  On every boot of an image started from `D:` (`XeImageFileName`
  under the `D:` device), XAPI checks `T:\$u\contentmeta.xbx` (signature,
  title id, the base versions it applies to) and `T:\$u\<own name>` (same
  title id), then relaunches into it with the same launch data.

Xermu's HLE kernel now relaunches: `HalReturnToFirmware(1 or 2)` with a
launch path records the page (`XbeHeap::relaunch`) and halts the CPU; the
frontend boots the image (`plan_relaunch`, `src/xbox/hle/relaunch.hpp`)
with the page as its `LaunchDataPage` and `D:` still the disc.  An empty
path (the dashboard) halts as before.  `XeImageFileName` names the running
image.  `xermu_capture` reports a relaunch (`end=relaunch`) without
following it.

The policy (`src/xbox/hle/title_updates.hpp`; the frontend's **Title
updates** setting or `XERMU_TITLE_UPDATES=block|allow`) is **block** by
default, online or not:

| What the title does | What it sees when blocked |
|---|---|
| XAPI's start-up check opens `T:\$u\contentmeta.xbx` | `STATUS_OBJECT_PATH_NOT_FOUND` (`T:\$u` itself: `..._NAME_NOT_FOUND`): no update, the disc image runs |
| Enumerates `T:\` or queries `T:\$u` attributes | no `$u` |
| An installer creates `T:\$u` or files in it, or renames into it | `STATUS_DISK_FULL`: its own "not enough space" error, then back to the title |
| Deletes in `T:\$u` | `STATUS_OBJECT_NAME_NOT_FOUND`; nothing is deleted |
| Relaunches into `TDATA\<id>\$u\*.xbe`, or into an image on the hard disk with the disc title's id | the disc image boots instead, with the launch data and `\Device\CdRom0;<disc image>` as its path; logged and shown as a toast.  More than three in a row stop the title with an error |
| Relaunches into another disc image (`D:\other.xbe`) | launched |

Files already in `$u` on the host stay as they are, and `$c`
(downloadable content), `UDATA` (saves) and the rest of `TDATA` are not
touched.  The frontend shows a toast the first time a title is refused.
**allow** behaves as a console: the update installs and runs.  The
trade-off: Insignia (as Xbox Live did) may refuse sign-in to a title that
needs a minimum update; those titles need **allow** to go online.  "Ask"
is not offered: the start-up check runs inside the guest's file I/O,
where the emulator cannot stop to ask.  Of the test corpus only Ultra
Bust-A-Move links XONLINE (title 4D4A000C, version 1); AMF Extreme
Bowling, Galleon and Namco Museum 50th Anniversary have XAPI's start-up
check but no online library.

Tests: `test_title_updates` (policy parsing, the hidden directory, the
relaunch plan), `test_frontend` (the setting).

**Online fairness: the online-safe gate** ✅

Networked play only works when every machine runs the original game logic
at the original speed.  A title patched to tick faster (FPS unlocks to 60 or
120, tick-rate or physics patches) moves in steps the unmodified game of the
other players cannot follow: on real hardware and other emulators its
players teleport and are nearly impossible to hit; players with different
patches fall out of step with each other the same way.  A machine running
faster than real time is the same problem.  Rules while the network is on
(`src/xbox/online_session.hpp`):

- `XboxHardware::online` (an `OnlineSession`) is held while a network
  backend is attached; `xbox::online_session_active()` says whether any
  machine is online.  Every feature that would change guest code or guest
  timing — patches, cheats, frame-rate unlocks, speed-up, fast-forward —
  must call `xbox::online_safe_allows(feature, &why)` and refuse (show
  `why` as a toast) when it returns false.  None exists yet; the gate is
  there so none can be added without it.
- Guest timing stays hardware-accurate: the TSC (733 MHz), vblank (59.94 Hz)
  and kernel time all follow the device clock.  The wall clock at boot (the
  base for `KeQuerySystemTime` and the CMOS RTC) comes from the host's UTC
  time (`XERMU_BOOT_TIME` overrides it for reproducible runs), never from the
  Xbox's launch date: XNet's DHCP stack rejects a lease when the system time
  is before 2002-01-01, which hangs titles such as XCAT at "Initializing
  networking...".  Online the emulation
  thread (and `xermu_capture`) hold the device clock to the wall clock with
  `RealtimePacer` (sleeping while ahead, resynchronising after a stall
  instead of catching up at speed).  Offline the device clock runs free, as
  before.  The executor's spin-loop fast-forwarding only skips guest delay
  loops in device time and does not change this.
- Presentation-only enhancements (render scale; texture or mesh replacement
  later) are allowed: they change neither guest code nor guest timing.
- A modified XBE on disk is warned about, not blocked: `xbe_integrity.hpp`
  checks each section against the SHA-1 digest in its header (over the
  32-bit raw size and the data).  The frontend logs and toasts it when such
  a title starts with the network on, and the Network tab says so.  All
  titles of the test corpus pass except Gauntlet Dark Legacy, whose `.text`
  does not match (a patched dump).  A patcher that rewrites the digests too
  breaks the header's RSA signature instead, which Xermu cannot check.

**Network settings (frontend)**

Settings (F2) → Network: **Online (NAT)** (one toggle), **Title updates**
(Block / Allow), the **EEPROM** and its key (file pickers, or drop
`eeprom.bin` on the window: a 256-byte file with a valid factory checksum is
taken as the EEPROM, a 16- or 32-byte key file as its key), with the
serial, MAC, checksums and whether the key decrypts the security section;
a status line for the running guest (link, DHCP lease, DNS answers, last
NAT error, from `NetBackend::status()`); `XERMU_NET` and
`XERMU_TITLE_UPDATES` shown as set by the environment; a short Insignia
note with a link.  Settings are saved in `xermu.ini` ([network] mode,
title_updates, eeprom, eeprom_key) and apply when a title starts; when they
differ from the running title's, **Apply and restart title** restarts it.
Headless tools use the environment variables.

**Flash ROM / MCPX Boot ROM** ✅ DONE

Implemented in `src/xbox/flash.hpp`:

- **Flash ROM** (1 MB at PA `0xF0000000`, aliased at `0xFF000000`):
  read-only MMIO region containing the BIOS image.  Initialized to `0xFF`
  (empty).  `FlashState::load_bios(path)` loads a 256 KB image (mirrored
  4× to fill 1 MB) or a full 1 MB image from a file.
- **MCPX hidden ROM** (512 bytes at PA `0xFFFFFE00`): secret boot ROM baked
  into the MCPX southbridge die.  Contains the x86 reset vector at
  `0xFFFFFFF0`, which decrypts and jumps to the 2BL in flash.
  `FlashState::load_mcpx(path)` loads a 512-byte dump.  When loaded, reads
  in the `0xFFFFFE00–0xFFFFFFFF` range return MCPX data; otherwise they
  return normal flash content from the top of the 1 MB region.
- **HLE mode**: neither image is needed; the XBE loader patches the kernel
  thunk table directly.
- **LLE mode** (planned): load a real BIOS dump → execution starts at the
  BIOS entry point, or load an MCPX dump → execution starts at the reset
  vector `0xFFFFFFF0`.

4-assertion test (`tests/flash.asm`): 32-bit and sub-word reads from both
the flash base and BIOS shadow regions verify the default `0xFF` fill.

#### 5.19 XBE Loader ✅

Implemented in `src/xbe_loader.hpp`:

- **XBE header parsing**: validates magic (`XBEH`), extracts base address
  (typically `0x00010000`), section count, entry point, kernel thunk address.
- **Section loading**: copies raw data to virtual addresses, zero-fills padding.
- **XOR key decoding**: entry point and kernel thunk address are XOR-encoded
  with retail (`0xA8FC57AB` / `0x5B6D40B6`) or debug keys. Loader tries retail
  first, falls back to debug.
- **Kernel thunk resolution**: the thunk table is an array of ordinal entries
  (bit 31 set + ordinal number). Each is replaced with the address of an HLE
  stub. Stubs live at guest PA `0x80000`: `MOV EAX, ordinal / INT 0x20 / RET`.
- **TLS directory**: reads TLS raw data range, writes TLS index = 0.
- **HLE kernel handler**: `INT 0x20` traps are intercepted by the executor
  (new `hle_handler` callback on `Executor`). A default handler implements:
  - Memory: `ExAllocatePool`, `ExAllocatePoolWithTag`, `ExFreePool`,
    `MmAllocateContiguousMemory[Ex]`, `MmFreeContiguousMemory`,
    `MmGetPhysicalAddress`, `MmMapIoSpace`, `MmUnmapIoSpace`,
    `NtAllocateVirtualMemory`, `NtFreeVirtualMemory` (bump allocator at 16 MB+)
  - Threading: `KeGetCurrentThread` (fake KTHREAD ptr), `PsCreateSystemThread`
    (stub), `PsTerminateSystemThread`
  - I/O: `NtClose` (stub)
  - Display: `AvSetDisplayMode`, `AvGetSavedDataAddress` (stubs)
  - System: `HalReturnToFirmware` (halts guest), `DbgPrint`, `XeLoadSection`
  - Synchronisation: `KeInitializeEvent`, `KeInitializeMutex`,
    `KeInitializeSemaphore`, `KeInitializeTimerEx`, `KeSetEvent`,
    `KeResetEvent`, `KeReleaseMutex`, `KeReleaseSemaphore`,
    `KeWaitForSingleObject`, `KeWaitForMultipleObjects`,
    `NtCreateEvent`, `NtCreateMutant`, `NtCreateSemaphore`,
    `NtSetEvent`, `NtClearEvent`, `NtWaitForSingleObject`,
    `NtWaitForMultipleObjects`,
    `RtlInitializeCriticalSection`, `RtlEnterCriticalSection`,
    `RtlLeaveCriticalSection` (single-threaded stubs)
  - Interlocked: `InterlockedIncrement`, `InterlockedDecrement`,
    `InterlockedExchange`, `InterlockedCompareExchange`
  - Timers: `KeSetTimer`, `KeSetTimerEx`, `KeCancelTimer`, `KeInitializeDpc` (stubs)
  - Timing: `KeQueryPerformanceCounter` (host RDTSC), `KeQueryPerformanceFrequency`
    (733 MHz), `KeQuerySystemTime` (RDTSC-derived 100 ns units), `KeTickCount`
  - Object manager: `ObReferenceObjectByHandle`, `ObDereferenceObject` (stubs)
  - String/memory: `RtlInitAnsiString`, `RtlInitUnicodeString`,
    `RtlCompareMemory`, `RtlCopyMemory`, `RtlMoveMemory`,
    `RtlFillMemory`, `RtlZeroMemory`, `RtlEqualString`
  - Unhandled ordinals: log + return `STATUS_NOT_IMPLEMENTED`
- **stdcall cleanup**: args are removed from guest stack by relocating the
  return address before the stub's RET instruction.

Test runner `--xbox` mode writes HLE stubs to guest RAM and installs the handler.
`tests/hle.asm` exercises 21 kernel calls: memory, interlocked ops, events,
synchronisation, timers, memory/string utilities, and MMIO mapping stubs.

#### 5.20 Kernel: Dual-Mode (HLE + LLE) ✅ DONE

The executor supports two kernel modes, selectable at launch:

**Mode 1 — HLE (High-Level Emulation)** *(current default)*

- XBE loader patches the kernel thunk table with `INT 0x20` stubs.
- Each kernel API call traps into `default_hle_handler`, which reimplements
  the ordinal in C++ (see §5.19 for the current stub list).
- **Pros**: fast to develop, no kernel binary needed, easy to debug.
- **Cons**: incomplete — every new ordinal must be hand-implemented,
  subtle behaviour differences from the real kernel.

**Mode 2 — LLE (Low-Level Emulation)** *(planned)*

- Load the real `xboxkrnl.exe` (PE format) into guest RAM.
- Kernel does its own init: GDT/IDT setup, PCI enumeration, memory
  manager, scheduler, device drivers — all running as guest code.
- The executor already emulates the hardware the kernel needs:
  PIC, PIT, PCI config space, SMBus (EEPROM/SMC), NV2A MMIO, APU, IDE.

**PE Loader** (`src/pe_loader.hpp`) ✅ DONE

Generic Win32 PE (x86-32) loader for loading `xboxkrnl.exe` and other Xbox
system binaries into guest RAM:

- **DOS/PE header parsing**: validates `MZ` magic, locates PE signature,
  parses COFF header (must be `IMAGE_FILE_MACHINE_I386`) and PE32 optional
  header.
- **Section mapping**: iterates the section table and copies each section's
  raw data to `image_base + section_rva` in guest RAM.  Sections larger in
  memory than on disk are zero-filled (BSS).
- **No relocations**: images are loaded at their preferred base — the Xbox
  kernel is always linked at a fixed address.
- **Export resolution**: `resolve_export_by_ordinal()` parses the PE export
  directory to look up kernel function addresses by ordinal number.  This
  is used to wire up the kernel thunk table when running in LLE mode.
- **12-assertion C++ unit test** (`src/test_pe_loader.cpp`): constructs a
  minimal PE in memory with 2 sections and an export directory, writes it
  to a temp file, loads it, and verifies image base, entry point, section
  content, ordinal resolution, and error handling.

**LLE Boot Entry Shim** ✅ DONE

`test_runner --bios <bios.bin> [--mcpx <mcpx.bin>]` boots from a BIOS dump:

- Loads the BIOS image into `FlashState` (256 KB mirrored or 1 MB direct).
- Optionally loads a 512-byte MCPX ROM into the hidden ROM region.
- Initialises Xbox hardware via `xbox_setup()` (PCI, PIC, PIT, SMBus,
  NV2A, APU, IDE, USB, Flash).
- Begins execution at the x86 reset vector (`0xFFFFFFF0`) — the flash
  MMIO handler serves the first instruction from the BIOS image.
- The JIT runs in 32-bit protected mode; the BIOS is expected to set up
  its own GDT/IDT and transition to a known state.

All LLE infrastructure gaps are now closed:

- **Remaining gaps for LLE boot:**

| Gap | Difficulty | Status |
|---|---|---|
| SYSENTER / SYSEXIT | Easy | ✅ DONE |
| SYSENTER MSRs (CS/EIP/ESP) | Easy | ✅ DONE |
| PE loader for xboxkrnl.exe | Medium | ✅ DONE |
| MCPX/2BL boot chain (or entry shim) | Medium | ✅ DONE |
| OHCI USB controller stub | Medium | ✅ DONE |
| More complete GDT/TSS handling | Easy | ✅ DONE |
| MTRR MSRs | Easy | ✅ DONE |

**Hybrid operation:** Both modes can coexist.  The LLE kernel runs natively,
but a hook can intercept specific kernel exports and redirect them to HLE
stubs for unimplemented hardware paths (e.g. USB, network).  This allows
incremental bring-up: start with HLE, test with LLE, gradually remove stubs.

---
