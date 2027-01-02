#pragma once
// ---------------------------------------------------------------------------
// nv2a_vk_renderer.hpp — GPU-driven NV2A renderer (Vulkan).
//
// Architecture:
//   1. Xbox RAM is a storage buffer.  Where the driver supports
//      VK_EXT_external_memory_host it IS the emulator's guest RAM (imported
//      host pointer, zero copy); otherwise it is a mirror that render()
//      refreshes from guest RAM, and the ranges the GPU wrote (recorded by
//      the GPU) are copied back afterwards.
//   2. The PFIFO DMA pusher is one GLSL source (pushbuf_parse.glsl) run
//      either on the CPU (Nv2aCpuPusher, the source compiled as C++) or as
//      a compute shader; PusherMode Auto (the default) measures both per
//      title and keeps the faster.  Either way it is the only consumer of
//      the push buffer.  It walks [DMA_GET, DMA_PUT) in RAM
//      (jumps, calls, method headers), keeps the PGRAPH state, and performs
//      the side effects the guest CPU waits on (SET_REFERENCE, NOTIFY,
//      semaphore release).  While a renderer drives the pusher,
//      Nv2aState::gpu_pusher keeps the CPU-side tick_fifo out of the way.
//      The CPU only hands over DMA_PUT/DMA_GET and kicks work; it takes the
//      pusher's registers (DMA_GET, REF) back afterwards.
//   3. The parser stops at the end of a batch (a colour surface change or a
//      clear after draws, or a full draw buffer) and writes indirect
//      arguments for the rest of the iteration:
//        • a compute pass performs a pending colour clear in RAM,
//        • a compute pass loads the colour surface from RAM into the render
//          target (the format conversion point; the render target is a
//          separate image, so it can later be kept at a higher resolution),
//        • vkCmdDrawIndirectCount executes the batch's draws: the vertex
//          shader fetches vertices from RAM using the per-draw state
//          snapshot, the fragment shader interprets the register combiners,
//        • a compute pass stores the surface back into RAM.
//      render() records a fixed number of such iterations per submission and
//      submits again while the parser reports more work.
//   4. Scanout reads the framebuffer at PCRTC_START from RAM, with the
//      display mode the CPU side reports.
//
// State buffer layout (host-visible, persistently mapped):
// (MAX_DRAWS draw slots; the areas from the draw commands on follow each
// other, in this order, nv2a_draw_record.glsl):
//   [0x00000 .. 0x08000)  PGRAPH state (method registers, by offset / 4)
//   [0x08000 .. 0x10000)  Control block + dirty list
//   [0x10000 ..        )  Indirect draw commands (16 B) and carry dwords
//                         (4 B), per draw
//                         Per-draw state snapshots (512 B per draw)
//                         Vertex program + constants (128 KB)
//                         Per-draw extension records (320 B per draw)
//                         Immediate-mode vertices (SET_VERTEX_DATA* inside
//                         BEGIN/END), 3840 × 16 attributes × vec4
//                         Vertex scratch (4 MB): the batch's indices (one per
//                         dword) and inline vertex data, copied out of the push
//                         buffer so that a primitive split over several
//                         method commands stays one draw
//                         Vertex state versions: copies of the vertex
//                         state (transform / lighting / fog registers and
//                         current attributes: 256 × 876 dwords; vertex
//                         program constants: 256 × 768 dwords) that the
//                         batch's draws reference, so that state changes
//                         between draws need not end the batch
//                         Per-draw texture records (4 stages × 80 B per draw):
//                         each sampled stage's texture layout, worked out by
//                         the parser for the draw fragment shader
// All offsets are mirrored in the shaders.
// ---------------------------------------------------------------------------

#include <volk.h>
#include "nv2a_vk_profile.hpp"
#include "nv2a_cpu_pusher.hpp"
#include "nv2a_state_slots.hpp"
#include "nv2a_vertex_arena.hpp"
#include "nv2a_vxf_table.hpp"
#include "nv2a_hazard_pages.hpp"
#include "nv2a_vk_texcache.hpp"
#include "nv2a_vk_blocks.hpp"
#include "nv2a_surface_pool.hpp"
#include "present_params.hpp"
#include "nv2a_fs_key.hpp"
#include "nv2a_xf_class.hpp"
#include "host_perf.hpp"
#include "core/s0_counter.hpp"
#include "nv2a_wait_stats.hpp"
#include "systems/microsoft/xbox/nv2a_pgrs.hpp"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <thread>
#include <vector>

namespace systems::inline microsoft::xbox {

// ============================= GPU Buffer Layout ===========================

struct GpuBufferLayout {
    static constexpr uint32_t PGRAPH_STATE_OFFSET  = 0;
    static constexpr uint32_t PGRAPH_STATE_SIZE    = 32 * 1024;

    static constexpr uint32_t CTL_OFFSET           = PGRAPH_STATE_OFFSET + PGRAPH_STATE_SIZE;
    static constexpr uint32_t CTL_SIZE             = 32 * 1024;

    static constexpr uint32_t MAX_DRAWS            = nv2a_rec::MAX_DRAWS;

    static constexpr uint32_t DRAW_CMD_OFFSET      = nv2a_rec::DRAW_CMD_DW * 4;
    static constexpr uint32_t DRAW_CMD_SIZE        = MAX_DRAWS * 20;   // 16 B commands, then the carry dwords

    static constexpr uint32_t DRAW_STATE_OFFSET    = nv2a_rec::DRAW_STATE_DW * 4;
    static constexpr uint32_t DRAW_STATE_SIZE      = MAX_DRAWS * nv2a_rec::DRAW_STATE_DWORDS * 4;

    static constexpr uint32_t VS_PROGRAM_OFFSET    = nv2a_rec::VS_PROGRAM_DW * 4;
    static constexpr uint32_t VS_PROGRAM_SIZE      = nv2a_rec::VS_PROGRAM_DWORDS * 4;   // 136 slots + 192 constants, program versions
    static constexpr uint32_t ROWS_DRAWN_OFFSET    = VS_PROGRAM_OFFSET + 0x10000;   // (ROWS_DRAWN_DW: a flag per surface row)
    static constexpr uint32_t ROWS_DRAWN_SIZE      = 4 * 4096;

    static constexpr uint32_t DRAW_EXT_OFFSET      = nv2a_rec::DRAW_EXT_DW * 4;
    static constexpr uint32_t DRAW_EXT_DWORDS      = nv2a_rec::DRAW_EXT_DWORDS;
    static constexpr uint32_t DRAW_EXT_SIZE        = MAX_DRAWS * DRAW_EXT_DWORDS * 4;

    static constexpr uint32_t IMMEDIATE_OFFSET     = nv2a_rec::IMMEDIATE_DW * 4;
    static constexpr uint32_t SCRATCH_OFFSET       = nv2a_rec::SCRATCH_DW * 4;
    static constexpr uint32_t VSTATE_OFFSET        = nv2a_rec::VSTATE_DW * 4;
    // 256 versions: registers (VSTATE_REG_DWORDS), constant pages (768),
    // constant page tables (16), see nv2a_common.glsl.
    static constexpr uint32_t VSTATE_REG_DWORDS    = Nv2aXfLayout::VSTATE_REG_DWORDS;
    static constexpr uint32_t VSTATE_SIZE          = (Nv2aXfLayout::TEXREC_DW - Nv2aXfLayout::VSTATE_DW) * 4;

    // Per-draw texture records: 4 stages × 20 dwords (nv2a_texlayout.glsl).
    static constexpr uint32_t TEXREC_OFFSET        = VSTATE_OFFSET + VSTATE_SIZE;
    static constexpr uint32_t TEXREC_DWORDS        = 20;
    static constexpr uint32_t TEXREC_SIZE          = MAX_DRAWS * 4 * TEXREC_DWORDS * 4;

    static constexpr uint32_t TOTAL_SIZE           = TEXREC_OFFSET + TEXREC_SIZE;
};
// Mirrored in nv2a_common.glsl.  The areas start on state slot blocks
// (Nv2aStateSlots: its batch-local areas and statistics regions).
static_assert(GpuBufferLayout::CTL_OFFSET == 0x08000 && GpuBufferLayout::DRAW_CMD_OFFSET == 0x10000 &&
              GpuBufferLayout::DRAW_STATE_OFFSET == GpuBufferLayout::DRAW_CMD_OFFSET + GpuBufferLayout::DRAW_CMD_SIZE &&
              GpuBufferLayout::DRAW_EXT_OFFSET == GpuBufferLayout::VS_PROGRAM_OFFSET + GpuBufferLayout::VS_PROGRAM_SIZE &&
              GpuBufferLayout::SCRATCH_OFFSET + nv2a_rec::MAX_SCRATCH * 4 == GpuBufferLayout::VSTATE_OFFSET &&
              GpuBufferLayout::DRAW_EXT_DWORDS == 80, "layout is mirrored in the shaders");
static_assert(GpuBufferLayout::MAX_DRAWS % Nv2aCpuPusher::BLOCK_DWORDS == 0, "the areas start on state slot blocks");
static_assert(GpuBufferLayout::MAX_DRAWS <= 1024, "a carry owner's draw: 10 bits (pushbuf_parse.glsl CTL_CARRY_OWNER)");
// The vertex arena's map follows each slot's state (nv2a_common.glsl VARENA_*).
// The state buffer's batch-local areas (dwords; Nv2aStateSlots::set_local):
// the draw commands with their carry dwords and the draw records, the
// extension records, the vertex state versions and the texture records.
inline constexpr Nv2aCpuPusher::Range STATE_LOCAL_AREAS[] = {
    { GpuBufferLayout::DRAW_CMD_OFFSET / 4, (GpuBufferLayout::DRAW_CMD_SIZE + GpuBufferLayout::DRAW_STATE_SIZE) / 4 },
    { GpuBufferLayout::DRAW_EXT_OFFSET / 4, GpuBufferLayout::DRAW_EXT_SIZE / 4 },
    { GpuBufferLayout::VSTATE_OFFSET / 4, (GpuBufferLayout::VSTATE_SIZE + GpuBufferLayout::TEXREC_SIZE) / 4 },
};
static_assert(GpuBufferLayout::TOTAL_SIZE == Nv2aXfLayout::STATE_END_DW * 4 && Nv2aVertexArena::MAX_DRAWS == GpuBufferLayout::MAX_DRAWS &&
              Nv2aVertexArena::MAP_BYTES == GpuBufferLayout::MAX_DRAWS * 17 * 4,
              "the vertex arena's layout is mirrored in the shaders");
static_assert(nv2a_vxf::VXF_TABLE_DRAWS == GpuBufferLayout::MAX_DRAWS, "a table entry per draw slot");

static_assert(Nv2aXfLayout::DRAW_EXT_DW == GpuBufferLayout::DRAW_EXT_OFFSET / 4 &&
              Nv2aXfLayout::DRAW_EXT_DWORDS == GpuBufferLayout::DRAW_EXT_DWORDS &&
              Nv2aXfLayout::VSTATE_DW == GpuBufferLayout::VSTATE_OFFSET / 4,
              "nv2a_xf_class() reads the state buffer by this layout");

// ============================= Control Block ===============================
// Shared by the CPU and the shaders (dword indices mirrored in the GLSL).
// "CPU → GPU" fields are written before each render; the others belong to
// the GPU pusher and persist across submissions.

struct PfifoControlBlock {
    // CPU → GPU
    uint32_t dma_put;            // 0  CACHE1_DMA_PUT
    uint32_t dma_get;            // 1  CACHE1_DMA_GET (the GPU advances it)
    uint32_t dma_base;           // 2  push buffer DMA object base (RAM offset)
    uint32_t ramht;              // 3  PFIFO_RAMHT
    uint32_t pramin_base;        // 4  instance memory base in RAM
    uint32_t pcrtc_start;        // 5  scanout address (RAM offset)
    uint32_t display_width;      // 6  (0 = 640)
    uint32_t display_height;     // 7  (0 = 480)
    uint32_t display_pitch;      // 8  bytes (0 = width * bpp)
    uint32_t display_bpp;        // 9  bytes per pixel (4 = X8R8G8B8, 2 = R5G6B5)
    uint32_t subroutine;         // 10 CACHE1_DMA_SUBROUTINE (the GPU updates it)
    // GPU pusher state
    uint32_t draw_count;         // 11 draws emitted in the current batch
    uint32_t ref;                // 12 CACHE1_REF (SET_REFERENCE)
    uint32_t semaphore_ctx;      // 13
    uint32_t semaphore_offset;   // 14
    uint32_t notifier_ctx[8];    // 15..22
    uint32_t subchan_class[8];   // 23..30 class bound to each subchannel
    uint32_t vs_program_pos;     // 31 vertex program upload position
    uint32_t vs_const_pos;       // 32 vertex constant upload position
    uint32_t status;             // 33 0 = idle (GET == PUT), 1 = more to do,
                                 //    2 = trapped (software method), 3 = flip stall,
                                 //    4 = DMA pusher error (dma_error), e.g. GET beyond the
                                 //    push buffer's limit
    uint32_t batch_has_draws;    // 34
    uint32_t batch_surface[7];   // 35..41 colour offset, pitch, format, clip x/y/w/h
    uint32_t dispatch[3];        // 42..44 surface load/store dispatch (x, y, z)
    uint32_t pgraph_ref;         // 45 last NV044 SET_MONOCHROME_COLOR0 (PGRAPH 0xB10)
    uint32_t stat_methods;       // 46 method dwords processed (cumulative)
    uint32_t stat_draws;         // 47 draws emitted (cumulative)
    uint32_t stat_clears;        // 48 CLEAR_SURFACE (cumulative)
    uint32_t stat_batches;       // 49 batches with draws (cumulative)
    uint32_t dirty_count;        // 50 entries in dirty[] (> MAX_DIRTY: overflow)
    uint32_t partial_method;     // 51 resume state inside a method command:
    uint32_t partial_count;      // 52   method header, data dwords left
    uint32_t pending_first;      // 53 DRAW_ARRAYS being merged (first vertex,
    uint32_t pending_count;      // 54   count; 0 = none)
    uint32_t error;              // 55 parse errors (cumulative)
    uint32_t ref_seen;           // 56 nonzero once SET_REFERENCE / a release ran
    uint32_t ram_size;           // 57 guest RAM bytes (64/128/256 MB; CPU → GPU)
    uint32_t pending_kind;       // 58 pending draw kind (~0 = none)
    uint32_t scratch_count;      // 59 vertex scratch dwords used by the batch
    uint32_t vstate_count;       // 60 vertex state versions in the batch: registers
                                 //    [15:0], constants [31:16]
    uint32_t display_format;     // 61 0 = X8R8G8B8, 1 = R5G6B5, 2 = X1R5G5B5 (CPU → GPU)
    uint32_t loop_budget;        // 62 loop iterations per parser dispatch (CPU -> GPU; 0 = no
                                 //    limit): bounds a dispatch's GPU time (see
                                 //    submit_target_ns), and drivers that cap a shader
                                 //    invocation's loop iterations (llvmpipe: 65535 in all)
                                 //    get a smaller one
    uint32_t clear_slots;        // 63 clears a batch may hold (CPU -> GPU; 0 = 1): CLEAR_SLOTS
                                 //    when its raster passes are recorded with CPU-known
                                 //    counts, else 1 (see clear_list)
    // RAM written by the GPU in this render: { offset, size } pairs, for the
    // copy-back when RAM is a mirror.
    static constexpr uint32_t MAX_DIRTY = 1024;
    uint32_t dirty[MAX_DIRTY * 2];  // 64..
    // Pending colour clear for the clear pass (written by the parser):
    // pending, dispatch x/y/z, surface offset, pitch, format, rectangle
    // x0/y0/x1/y1 (exclusive end), clear value, CLEAR_SURFACE flags, zeta
    // offset, zeta pitch | kind << 16 (0 = none, 1 = Z16, 2 = Z24S8), zeta
    // clear value.
    uint32_t clear[16];             // 2112..
    // PGRAPH synchronisation with the CPU side: NV_PGRAPH_SURFACE (flip
    // read/write/modulo counters; CPU → GPU before, GPU → CPU after) and
    // a trap (NO_OPERATION with a parameter, a method error): pending (its
    // NV_PGRAPH_NSOURCE bits), TRAPPED_ADDR (method | subchannel << 16),
    // TRAPPED_DATA.
    uint32_t pgraph_surface;        // 2128
    uint32_t trap_pending;          // 2129
    uint32_t trap_addr;             // 2130
    uint32_t trap_data;             // 2131
    uint32_t dma_limit;             // 2132 the last push buffer word fetched (CPU → GPU)
    uint32_t immediate_count;       // 2133 immediate vertices in this batch
    // The batch's zeta (depth/stencil) surface, loaded into / stored from
    // the zeta render target around the draws when one of them depth or
    // stencil tests: offset, pitch, kind (0 = none, 1 = Z16, 2 = Z24S8),
    // used (nonzero: load/store it).
    uint32_t batch_zeta[4];         // 2134..2137
    // PFIFO CACHE1: the methods the DMA pusher has fetched but PGRAPH has
    // not executed.  After a software method trap the pusher keeps
    // fetching (GET moves on) until CACHE1 is full, as the hardware's: D3D
    // refills push buffer up to its fences, which can lie just past the
    // trap.  A ring of { method | subchannel << 13, data, address }.
    static constexpr uint32_t CACHE1_DEPTH = 128;
    uint32_t cache1_head;           // 2138
    uint32_t cache1_count;          // 2139
    uint32_t cache1[CACHE1_DEPTH * 3];  // 2140..
    // The PVIDEO video overlay, composited by scanout (CPU -> GPU, see
    // Nv2aVkRenderer::Overlay).
    uint32_t overlay[12];               // 2524..2535
    // Immediate mode: the attributes written since SET_BEGIN_END (bit per
    // attribute; the vertex records hold only these, see the parser).
    uint32_t imm_attr_mask;             // 2536
    // Occlusion queries: samples that passed the depth / stencil tests in
    // draws with SET_ZPASS_PIXEL_COUNT_ENABLE, since CLEAR_REPORT_VALUE
    // (fragment shader atomics; GET_REPORT writes it to the report).
    uint32_t zpass_count;               // 2537
    // The DAC palette (gamma ramp) scanout applies: enable (nonzero once
    // the guest wrote it), then 256 entries 0x00RRGGBB (CPU -> GPU).
    uint32_t gamma_enable;              // 2538
    uint32_t gamma[256];                // 2539..2794
    // Vertex output carryover: an output a vertex program does not write
    // keeps the value of the vertex processed six vertices before it
    // (round robin over six output buffers, fog_carryover_tests
    // CarryoverVertexSlots; only oFog carries).  slot:
    // the next vertex's buffer; parity: which carry_values the batch's
    // draws read (the other one receives the batch's last vertices);
    // flags: 1 = a draw read carried values, 2 = flip parity, 4 =
    // initialised, 8 = the pusher ran idle (slot restarts at 0); prog:
    // cached program start and the outputs it writes;
    // owner: the batch's last vertex per buffer (draw | stream vertex << 10).
    // An immediate strip, fan, polygon or line loop drawn in parts: the
    // records the next part starts with, (first + 1) | (second + 1) << 16
    // (0: none); imm_loop: 1 while a line loop is drawn in parts.  See parser.
    uint32_t imm_carry;                 // 2795
    uint32_t imm_loop;                  // 2796
    // NV_PGRAPH_DEBUG_7 (CPU -> GPU): its WRITE_CHECK bit makes a draw that
    // writes nothing trap (nv2a_method_error.glsl).
    uint32_t pgraph_debug7;             // 2797
    // SET_EDGE_FLAG is 0 (the immediate records' IMM_EDGE_DW bits; power-on 1).
    uint32_t edge_off;                  // 2798
    uint32_t carry_pad;                 // 2799
    uint32_t carry_slot;                // 2800
    uint32_t carry_parity;              // 2801
    uint32_t carry_flags;               // 2802
    uint32_t carry_prog[2];             // 2803..2804
    uint32_t carry_owner[6];            // 2805..2810
    // Attribute carryover: after an array draw, the current value of each
    // attribute it fetched from an array is that of its last vertex
    // (attribute_carryover_tests).  mask: attributes whose current value is
    // still to be read from that vertex (draw | stream vertex << 10).
    uint32_t attr_carry_mask;           // 2811
    uint32_t pending_index[2];          // 2812..2813: the pending indexed draw's index min/max
    // The DMA pusher's shadows (envytools dma-pusher.rst): GET after the
    // last JUMP, the last data word fetched (PFIFO CACHE1_DMA_GET_JMP_SHADOW,
    // CACHE1_DMA_DATA_SHADOW).
    uint32_t jmp_shadow;                // 2814
    uint32_t data_shadow;               // 2815
    float    carry_values[2][6][16][4]; // 2816..3583
    uint32_t attr_carry[16];            // 3584..3599
    // The 2D objects' state (surfaces 2D, image blit, clip rectangle, beta,
    // solid line, memory to memory format): kept by the parser, see
    // pushbuf_parse.comp.glsl "2D objects"; then NV_PFB_TILE[8] { base |
    // valid, limit } (CPU -> GPU, PusherRegs::tiles).
    uint32_t two_d[32];                 // 3600..3631
    uint32_t pfb_tiles[16];             // 3632..3647
    // The evaluator (higher-order patches, kept by the parser, see
    // pushbuf_parse.glsl "The evaluator"): [0] the open curve's kind, [1]
    // its coefficient dwords, [2] the patch's rows so far, [3] a patch seen
    // (the GPU parser's flag), [4] a transition's kind 5 row is held, [5] the
    // patch's transitions so far, [6..7] spare.  (Its coefficients and rows
    // are in the CPU pusher's host memory: Nv2aCpuPusher::eval_scratch.)
    uint32_t evaluator[8];                    // 3648..3655
    // Statistics for the render-thread design's S0 counters (cumulative,
    // written by the parser's lane 0): JUMPs (old and new), CALLs,
    // RETURNs, GET_REPORTs, those with ZPASS counting on, the draws between
    // reports (sum), stat_draws at the last report; [7] spare.
    uint32_t stat_s0[8];                      // 3656..3663
    // Parser work the renderer turned off (CPU -> GPU): [0] the per-draw
    // texture records (XERMU_VK_TEXREC=0).
    uint32_t opt_off;                         // 3664
    // PTIMER TIME_0 / TIME_1 as the guest reads them, at the render (CPU ->
    // GPU): the M2MF notifier's timestamp.
    uint32_t ptimer_lo;                       // 3665
    uint32_t ptimer_hi;                       // 3666
    // Draws whose vertex program writes constant memory with
    // SET_TRANSFORM_PROGRAM_CXT_WRITE_EN on (the parser runs them per
    // vertex at the end of its dispatch): count, then { draw, stream
    // vertices } pairs.
    uint32_t cxt_count;                       // 3667
    uint32_t cxt_list[256];                   // 3668..3923
    // The DMA pusher error that stopped it (status 4, or 2 with a trap in
    // front of it; 0 = none): NV_PFIFO_CACHE1_DMA_STATE
    // [31:29] (1 CALL_SUBR_ACTIVE, 3 RET_SUBR_INACTIVE, 4 INVALID_CMD,
    // 6 MEM_FAULT); GET is left at the command (MEM_FAULT: at the fetch).
    uint32_t dma_error;                       // 3924
    // The GPU time model on (XERMU_GPU_MODEL=cost; CPU -> GPU): the parser
    // adds each draw's and clear's modelled time (nv2a_cost.glsl) to
    // ptimer_lo / hi, which then hold the modelled GPU clock.  0 = off,
    // GPU_COST_ESTIMATE, or GPU_COST_COUNTS: the draws' pixel parts are the
    // renderer's, from the pixels the fragment shader counts
    // (Nv2aVkRenderer::cost_price, once the batch's GPU work is done).
    uint32_t gpu_cost;                        // 3925
    static constexpr uint32_t GPU_COST_ESTIMATE = 1, GPU_COST_COUNTS = 2;   // (nv2a_common.glsl)
    // The GPU parser's report list (pushbuf_parse.glsl zpass_resolve): the
    // batch's reports and report clears after draws counting ZPASS pixels
    // ([7:0], ZQ_DUE: such draws), resolved from the draws' counts by the
    // next parse or, at the render's end, a parse with zq_resolve set (CPU
    // -> GPU: resolve only); zq_events { kind | draw << 8, address }.
    static constexpr uint32_t ZQ_EVENTS = 64;   // (nv2a_common.glsl)
    uint32_t zq_count;                        // 3926
    uint32_t zq_resolve;                      // 3927
    uint32_t zq_events[ZQ_EVENTS][2];         // 3928..4055
    // The raster mode of anti-aliased surfaces (nv2a_common.glsl
    // msaa_raster_mode()): bit m, the renderer draws mode m on the pixel grid
    // (CPU -> GPU); the batch's mode; its draw count in the slot of that
    // mode, 0 in the others (the per-mode indirect draws).
    uint32_t msaa_modes;                      // 4056
    uint32_t raster_mode;                     // 4057
    uint32_t draw_count_mode[3];              // 4058..4060
    uint32_t reserved_list[35];               // 4061..4095
    // The batch's further clears: a run of clears without draws in between
    // is one batch (clear_slots of them).  Clear n (from 0) is in clear[]
    // for n = 0, else in clear_list[n - 1], each in the layout of clear[];
    // clear[0] counts them.  The clear pass dispatches them in order.
    static constexpr uint32_t CLEAR_SLOTS = 256;
    uint32_t clear_list[CLEAR_SLOTS - 1][16];   // 4096..8175
};
static_assert(offsetof(PfifoControlBlock, clear) == 2112 * 4, "mirrored in the shaders");
static_assert(offsetof(PfifoControlBlock, status) == 33 * 4, "mirrored in the shaders");
static_assert(offsetof(PfifoControlBlock, dirty) == 64 * 4, "mirrored in the shaders");
static_assert(offsetof(PfifoControlBlock, batch_zeta) == 2134 * 4, "mirrored in the shaders");
static_assert(offsetof(PfifoControlBlock, cache1) == 2140 * 4, "mirrored in the shaders");
static_assert(offsetof(PfifoControlBlock, overlay) == 2524 * 4, "mirrored in the shaders");
static_assert(offsetof(PfifoControlBlock, imm_attr_mask) == 2536 * 4, "mirrored in the shaders");
static_assert(offsetof(PfifoControlBlock, pgraph_debug7) == 2797 * 4, "mirrored in the shaders");
static_assert(offsetof(PfifoControlBlock, zpass_count) == 2537 * 4, "mirrored in the shaders");
static_assert(offsetof(PfifoControlBlock, zq_count) == 3926 * 4, "mirrored in the shaders");
static_assert(offsetof(PfifoControlBlock, gamma) == 2539 * 4, "mirrored in the shaders");
static_assert(offsetof(PfifoControlBlock, carry_slot) == 2800 * 4, "mirrored in the shaders");
static_assert(offsetof(PfifoControlBlock, carry_values) == 2816 * 4, "mirrored in the shaders");
static_assert(offsetof(PfifoControlBlock, attr_carry_mask) == 2811 * 4 &&
              offsetof(PfifoControlBlock, attr_carry) == 3584 * 4, "mirrored in the shaders");
static_assert(offsetof(PfifoControlBlock, clear_slots) == 63 * 4 &&
              offsetof(PfifoControlBlock, clear_list) == 4096 * 4, "mirrored in the shaders");
static_assert(offsetof(PfifoControlBlock, two_d) == 3600 * 4 &&
              offsetof(PfifoControlBlock, pfb_tiles) == 3632 * 4, "mirrored in the shaders");
static_assert(offsetof(PfifoControlBlock, stat_s0) == 3656 * 4 &&
              offsetof(PfifoControlBlock, clear_list) == 4096 * 4, "mirrored in the shaders");
static_assert(offsetof(PfifoControlBlock, opt_off) == 3664 * 4, "mirrored in the shaders");
static_assert(offsetof(PfifoControlBlock, ptimer_lo) == 3665 * 4 && offsetof(PfifoControlBlock, cxt_count) == 3667 * 4,
              "mirrored in the shaders");
static_assert(offsetof(PfifoControlBlock, dma_error) == 3924 * 4 && offsetof(PfifoControlBlock, gpu_cost) == 3925 * 4,
              "mirrored in the shaders");
static_assert(offsetof(PfifoControlBlock, cxt_list) == 3668 * 4 && offsetof(PfifoControlBlock, clear_list) == 4096 * 4,
              "mirrored in the shaders");
static_assert(offsetof(PfifoControlBlock, msaa_modes) == 4056 * 4 && offsetof(PfifoControlBlock, draw_count_mode) == 4058 * 4,
              "mirrored in the shaders");
static_assert(sizeof(PfifoControlBlock) <= GpuBufferLayout::CTL_SIZE, "control block size");

// ============================= Indirect Draw Command =======================

struct GpuDrawCommand {
    // VkDrawIndirectCommand fields:
    uint32_t vertex_count;       // triangle-list vertices (see primitive_mode)
    uint32_t instance_count;
    uint32_t first_vertex;       // first vertex of the NV2A stream
    uint32_t first_instance;     // = draw index, for the per-draw snapshot
};

// ============================= Renderer ====================================

struct Nv2aVkRenderer {
    // --- Vulkan handles (externally owned device/queue) ---
    VkDevice         device         = VK_NULL_HANDLE;
    VkPhysicalDevice physical       = VK_NULL_HANDLE;
    VkQueue          queue          = VK_NULL_HANDLE;  // graphics + compute
    uint32_t         queue_family   = 0;

    // --- Buffers ---
    VkBuffer         state_buffer   = VK_NULL_HANDLE;
    VkDeviceMemory   state_memory   = VK_NULL_HANDLE;
    // The state slots 1.. (arm_state_slots()): a second buffer, slot s at
    // (s - 1) * state_stride.
    VkBuffer         state_buffer2  = VK_NULL_HANDLE;
    VkDeviceMemory   state_memory2  = VK_NULL_HANDLE;
    uint8_t*         state_base2    = nullptr;
    VkDescriptorPool desc_pool2     = VK_NULL_HANDLE;   // the sets of slots 1..
    PresentParams    present_params_ = present_params_for(PresentPreset::Faithful);
    bool             present_widescreen_ = false;
    void*            state_ptr      = nullptr;         // persistently mapped (the current state slot)
    // State slots (nv2a_state_slots.hpp): with the CPU pusher, the parse of
    // batch k + 1 goes into another copy of the state buffer while the GPU
    // still rasters batch k from its own; render() still returns once all
    // its work is done.  XERMU_VK_STATE_SLOTS=1..24 (default 24; 1: one state
    // buffer, each parse waits for the previous batch's raster passes).
    // Not in copy mode (no VK_EXT_external_memory_host), with the GPU
    // parser, at XERMU_VK_SUBMIT_DEPTH=1, or without raster passes: those
    // renders use slot 0 alone.  Between renders slot 0 holds the state
    // (ctl(), the scanout, the GPU parser).  Slot 0 is state_buffer, the
    // others lie state_stride apart in state_buffer2; desc_sets[s] binds
    // slot s (and the texture cache's table of slot s).
    //
    // Lazy: state_slots is the slots in use, 1 until the CPU pusher is
    // chosen for good (XERMU_PUSHER=cpu, or Auto's decision, or a title
    // that needs it); then arm_state_slots() creates the others
    // (state_slots_max, from XERMU_VK_STATE_SLOTS), their descriptor sets and
    // texture cache tables, and turns the parser's write marking on.  With
    // the GPU parser (and while Auto measures) none of that exists.  Once
    // armed they stay (Auto never leaves the CPU pusher after deciding on
    // it; a RAM change that restarts the measurement keeps them).
    static constexpr uint32_t MAX_STATE_SLOTS = Nv2aStateSlots::MAX;
    static_assert(Nv2aTexCache::MAX_SLOTS >= MAX_STATE_SLOTS, "a texture cache table per state slot");
    uint32_t         state_slots    = 1;               // (slots in use)
    uint32_t         state_slots_max = MAX_STATE_SLOTS;             // (init(): XERMU_VK_STATE_SLOTS)
    bool             state_slots_tried = false;        // arm_state_slots() ran
    uint8_t*         slot_base(uint32_t s) const { return s ? state_base2 + size_t(s - 1) * state_stride : state_base; }
    VkBuffer         slot_buffer(uint32_t s) const { return s ? state_buffer2 : state_buffer; }
    // (slot s's offset in its buffer)
    VkDeviceSize     slot_buf_offset(uint32_t s) const { return s ? VkDeviceSize(s - 1) * state_stride : 0; }
    bool             arm_state_slots();
    uint32_t         state_slot     = 0;               // state_ptr's / desc_set's
    VkDeviceSize     state_stride   = 0;
    uint8_t*         state_base     = nullptr;         // slot 0's mapping
    Nv2aStateSlots   slot_sync;
    static constexpr uint32_t SLOT_REGIONS = 10;   // (slot_sync's statistics: GpuBufferLayout's areas)
    VkDeviceSize     slot_offset() const { return slot_buf_offset(state_slot); }
    Nv2aHazardPages  hz;                               // what the batches still on the GPU write and read
    std::vector<uint32_t> hz_reads;                    // the batch's read ranges (pa, size), until queued
    // Slot statistics (logged with XERMU_VK_SLOT_STATS=1 at shutdown): waits
    // for in-flight batches by cause.
    struct SlotStats {
        uint64_t batches = 0, overlapped = 0;   // batches parsed in slots / while a batch was on the GPU
        uint64_t drain_ram_write = 0, drain_ram_read = 0, drain_zpass = 0, texcache_hash_skips = 0,
                 drain_texcache_images = 0, drain_slot_reuse = 0;
        uint64_t stores_postponed = 0, stores_chained = 0;   // PendingStore: postponed, then merged into the next
        uint64_t stores_owned = 0, owned_chained = 0, owned_asked = 0;   // kept across a render end; merged then; written back on request
    } slot_stats;
    VkBuffer         ram_buffer     = VK_NULL_HANDLE;  // Xbox RAM (imported or mirror)
    VkDeviceMemory   ram_memory     = VK_NULL_HANDLE;
    uint8_t*         ram_mirror     = nullptr;         // mapped mirror (copy mode)
    std::vector<uint32_t> mirror_gen;                  // (copy mode: the pages' write generations at their last copy)
    std::vector<uint8_t> mirror_ref;                   // (copy mode: the mirror as last copied from or to RAM)
    uint64_t         mirror_pages_copied = 0;
    uint8_t*         guest_ram      = nullptr;         // attached emulator RAM
    uint32_t         ram_bytes      = 0;               // guest RAM size (power of two)
    bool             ram_imported   = false;           // ram_buffer aliases guest_ram
    void*            import_view    = nullptr;         // our own mapping of the RAM's backing object
    bool             host_memory_ext = false;          // VK_EXT_external_memory_host enabled
    // The latched display (latch_display): DISPLAY_SLOTS slots, each a
    // header (display mode, overlay registers, DAC palette; DISPLAY_HDR_*
    // in scanout.frag.glsl) and copies of the framebuffer and the overlay
    // image.  Host visible; the scanout's binding 1 (display_set).
    // The latch may run on another thread than the scanout (the frontend's
    // emulation thread latches, its window thread scans out): a latch writes
    // a slot no scanout in flight reads (display_held) and publishes it
    // when its copies are done; display_pub_m guards what is published.
    static constexpr uint32_t DISPLAY_SLOTS        = 4;
    struct LatchCopy { uint32_t dst = 0, src = 0, bytes = 0; };   // display slot offset <- guest RAM
    LatchCopy        latch_copies[2];                  // the latch's framebuffer and overlay (copy_latched_ram)
    static constexpr uint32_t DISPLAY_HEADER_BYTES = 2048;
    VkBuffer         display_buffer = VK_NULL_HANDLE;
    VkDeviceMemory   display_memory = VK_NULL_HANDLE;
    uint8_t*         display_ptr    = nullptr;
    VkDeviceSize     display_slot_bytes = 0;
    VkDescriptorSet  display_set    = VK_NULL_HANDLE;
    std::mutex       display_pub_m;                    // display_slot, latched_*, display_latched, display_held
    uint32_t         display_slot   = 0;               // the latest latch, published
    bool             display_latched = false;
    uint32_t         latched_width = 640, latched_height = 480;
    uint32_t         display_held[DISPLAY_SLOTS] = {}; // scanouts in flight per slot (scanout(hold), display_release)
    uint32_t         latch_slot = 0;                   // the latch being copied (latch_display → copy_latched_ram)
    uint32_t         latch_width = 640, latch_height = 480;
    bool             latch_open = false;
    uint32_t         display_line_shift = 0;           // set_display
    bool             display_blank = false;            // set_display
    // Vertex pre-transform records (nv2a_vxf.glsl), device local: the
    // CPU-known raster parts transform each stream vertex once
    // (nv2a_vxf.comp.glsl) and draw with the NV2A_VXF vertex shader.
    // XERMU_VXF=0: off (every list vertex transformed in the draw).
    VkBuffer         vxf_buffer     = VK_NULL_HANDLE;
    VkDeviceMemory   vxf_memory     = VK_NULL_HANDLE;
    uint32_t         vxf_records    = 0;               // capacity (0: off)
    // Records in use by the batch's earlier raster parts (a draw split in
    // parts is transformed once, in its first), and whether the draw the
    // last part ended in has its records.
    uint32_t         vxf_used       = 0;
    uint32_t         vxf_wg_used    = 0;               // (its dispatch table's workgroup words, nv2a_vxf_table.hpp)
    // A group's pre-transform dispatches (cmd_pre), recorded at its end by
    // pipeline: binding another compute pipeline waits for the work before
    // it (measured on anv, Mesa 22.3, Tiger Lake), and a vertex program's
    // dispatch runs long.
    struct VxfDispatch { VkPipeline pipe; VkDescriptorSet set, surface_set; uint32_t pc[4], groups; };
    std::vector<VxfDispatch> vxf_pending;
    void record_vxf_pending(VkCommandBuffer cmd);
    // The records' buffer holds a header region per state slot (binding 5
    // starts at the slot's: a batch's headers stay while a later batch of
    // the same submission writes its own), then the records, which a slot
    // numbers from its own region's end.  vxf_next: the first free dword
    // after the records of the batches recorded in the open submission.
    static constexpr uint32_t VXF_HEADER_DWORDS = GpuBufferLayout::MAX_DRAWS, VXF_RECORD_DWORDS = 40;   // (nv2a_vxf.glsl)
    static constexpr uint32_t VXF_HEADERS = MAX_STATE_SLOTS + 1;
    uint64_t         vxf_next       = 0;
    bool             vxf_keep       = false;           // the next batch's records follow vxf_next
    bool             vxf_open_ok    = false;

    // --- Pipelines (one descriptor set: 0 = state, 1 = RAM, 2 = colour
    //     render target, 3 = zeta render target, 4 = pixel locks, portable
    //     raster path only, 5 = vertex pre-transform records) ---
    VkDescriptorSetLayout dsl       = VK_NULL_HANDLE;
    VkDescriptorPool desc_pool      = VK_NULL_HANDLE;
    VkDescriptorSet  desc_set       = VK_NULL_HANDLE;   // the current state slot's (desc_sets[state_slot])
    VkDescriptorSet  desc_sets[MAX_STATE_SLOTS + 1] = {};   // (+ save_slot's)
    VkPipelineLayout layout         = VK_NULL_HANDLE;  // push constants: 16 B, all stages
    // Set 1 (the draw fragment shader's): the texture stages' host images,
    // a combined image sampler per stage (nv2a_texel.glsl tc_stage0-3).  One
    // set per tuple of the stages' image slots and samplers, kept and found
    // again by the tuple (stage_set_for()); a set whose slot got another
    // image is replaced.  The pool is reset when it fills, with no batch
    // on the GPU (stage_sets_trim()).
    static constexpr uint32_t STAGE_SETS_MAX = 8192;
    struct StageSet { VkDescriptorSet set = VK_NULL_HANDLE; uint32_t gen[4] = {}; };
    VkDescriptorSetLayout stage_dsl = VK_NULL_HANDLE;
    VkDescriptorPool stage_pool     = VK_NULL_HANDLE;
    VkDescriptorSet  stage_default  = VK_NULL_HANDLE;   // the placeholder in every stage
    std::unordered_map<uint64_t, StageSet> stage_sets;
    uint32_t stage_sets_used = 0;
    uint64_t stage_last_key = ~0ull;                     // (the last draw's tuple and set)
    VkDescriptorSet stage_last_set = VK_NULL_HANDLE;
    bool create_stage_sets();
    VkDescriptorSet write_stage_set(const uint32_t slot[4], const uint32_t smp[4]);
    VkDescriptorSet stage_set_for(uint32_t draw);   // null: the draw samples no host image
    void stage_sets_trim();
    VkPipeline       pushbuf_pipeline = VK_NULL_HANDLE;
    VkPipeline       surface_pipeline = VK_NULL_HANDLE; // surface load (compute)
    VkPipeline       surface_store_pipeline = VK_NULL_HANDLE; // same shader, store
    VkPipeline       surface_clear_pipeline = VK_NULL_HANDLE; // same shader, clear
    VkPipeline       draw_cull_pipeline = VK_NULL_HANDLE;     // same shader, draw slot cull
    VkPipeline       draw_pipeline    = VK_NULL_HANDLE;
    VkPipeline       draw_vxf_pipeline = VK_NULL_HANDLE; // NV2A_VXF vertex shader
    // The lean draw pipelines (XERMU_VK_LEAN, default on): the uber
    // pipeline's shaders with fragment shader constant OPT_LEAN, which
    // leaves out the seldom used parts of the texture stages (nv2a_texel.glsl
    // tk_setup(), nv_tex_lean_ok()).  Flavours as FsVariant's: [0] the full
    // vertex shader, [1] NV2A_VXF.  The lean pipeline of the flavour the
    // draws use first ([1] with the vertex pre-transform, else [0]) is a
    // required build; the full pipelines (draw_pipeline, draw_vxf_pipeline)
    // then build in the background.  A draw whose stages all pass
    // nv_tex_lean_ok() uses the lean one, also once the full one is ready
    // (fewer instructions and spills); any other draw waits for the full
    // one (uber_pipeline()).  Both draw the same for such a draw.
    // With the transform split (opt_xf_split) the full vertex shader's lean
    // pipeline is two, [2] and [3]: the vertex shader with the vertex
    // program interpreter only / the fixed function only (nv2a_xform.glsl,
    // transform classes 1 and 2), and [0] is not built.
    VkPipeline       draw_lean_pipeline[4] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
    // The transform split (XERMU_VK_XF_SPLIT, default on): the vertex
    // pre-transform pass has a pipeline per transform class 1 and 2
    // (vxf_class_pipeline[class - 1]: the interpreter only, the fixed
    // function only; required builds), and vxf_pipeline, with both parts,
    // builds in the background (vxf_full_state, as draw_full_state): a draw
    // of class 3 (a lit vertex program) waits for it.  Each class pipeline
    // transforms its class's draws as vxf_pipeline does.
    bool             opt_xf_split = true;
    VkPipeline       vxf_class_pipeline[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
    std::atomic<int> vxf_full_state{0};
    struct XfStats {
        uint64_t class_draws[3] = {}, class_vertices[3] = {}, waits = 0, stream_vertices = 0, vertices = 0, binds = 0, binds_in_order = 0, dispatches = 0;
        uint64_t variant_draws = 0, interp_draws = 0, built = 0, failed = 0;   // (vxf_variant_for)
        uint64_t building_draws = 0, cap_draws = 0;   // (of interp_draws; the rest: a failed build)
        double wait_seconds = 0, build_seconds = 0, max_build_seconds = 0;
    } xf_stats;
    // Per vertex program (its words' hash), the pre-transform pass
    // specialised to it (nv2a_vxf_spec.glsl), built by the variant workers;
    // a draw whose program has none ready runs the interpreter.  A build's
    // compiler memory grows with its pass's slot count, not with the
    // program's length (Mesa 22.3.6 Intel: about 0.65 GB at 64 slots, 1.2 GB
    // at 136), so programs take the smallest of the 8 / 16 / 32 / 64 / 136
    // slot passes, and builds run one at a time (vxf_building).
    struct VxfVariant {
        std::atomic<VkPipeline> pipe{VK_NULL_HANDLE};
        std::atomic<int> state{-1};   // as FsVariant::state
        std::atomic<uint64_t> waiting{0};
    };
    static constexpr uint32_t VXF_VARIANT_MAX = 256;
    std::unordered_map<uint64_t, std::unique_ptr<VxfVariant>> vxf_variants;
    uint64_t vxf_memo_key = ~uint64_t(0);   // (record_vxf: the latest draw's version and start, and its variant)
    VxfVariant* vxf_memo = nullptr;
    VkPipeline vxf_variant_for(const uint8_t* base, uint32_t draw, uint32_t vertices);
    // The full pipelines' builds: 0 building, 1 ready, 2 failed (release;
    // the handle may be read once it is not 0).
    std::atomic<int> draw_full_state[2] = { 0, 0 };
    bool             opt_lean = true;   // XERMU_VK_LEAN: 0 off
    struct LeanStats { uint64_t lean_draws = 0, full_draws = 0, waits = 0; double wait_seconds = 0; } lean_stats;
    // The uber pipeline of flavour `vxf` for a draw: `lean_ok`, all its
    // stages pass nv_tex_lean_ok().  Null when the full pipeline's build
    // failed (the draw is not drawn).  Render thread.
    // xf_class: the draw's transform class (nv2a_xf_class(); the full
    // vertex shader's lean pipelines are per class).
    VkPipeline uber_pipeline(bool vxf, bool lean_ok, uint32_t xf_class = 3);
    // The same for draw slot `draw` (its snapshot's stage words).
    VkPipeline uber_pipeline_for(uint32_t draw, bool vxf, uint32_t msaa = 0);
    // The uber pipelines of the pixel grid's raster modes ([shader mode - 1]
    // [flavour], nv2a_common.glsl MSAA_CC2 .. MSAA_CC2_STD), built on first
    // use (the render thread waits: a draw never changes its raster mode).
    VkPipeline msaa_uber[3][2] = {};
    VkPipeline msaa_uber_pipeline(uint32_t msaa, bool vxf);
    // A batch's raster mode (CTL_RASTER_MODE) as the draw shaders' SC_MSAA.
    uint32_t msaa_shader_mode(uint32_t raster_mode) const;
    VkPipeline       vxf_pipeline     = VK_NULL_HANDLE;   // vertex pre-transform pass
    VkPipeline       scanout_pipeline = VK_NULL_HANDLE;

    // --- Draw fragment shader variants (nv2a_fs_key.hpp): per key, the draw
    //     pipelines specialised to it, built in the background by worker
    //     threads (fs_workers_wanted()), the latest key first; a draw whose
    //     variant is not ready draws with the uber pipeline (never waits).
    //     At most FS_VARIANT_MAX variants live; the least recently used one
    //     is retired (destroyed after the next fence wait, when no command
    //     buffer uses it).  Render thread only, but the workers' queue
    //     (fs_mu, with fs_building and the build stats) and FsVariant's
    //     atomics.
    static constexpr size_t FS_VARIANT_MAX = 256;
    // Per key, its two flavours (full vertex shader, NV2A_VXF), each built
    // on first use only.
    struct FsVariant {
        std::atomic<VkPipeline> pipe[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
        std::atomic<int> state[2] = {-1, -1};   // -1 not requested, 0 queued / building, 1 ready, 2 failed
        std::atomic<uint64_t> waiting[2] = {0, 0};   // the uber draws' weight while queued (fs_pipeline_for)
        uint64_t last_use = 0;
        bool busy() const { return state[0].load() == 0 || state[1].load() == 0; }
    };
    bool fs_on = false, fs_sync = false;
    Nv2aFsAxes fs_axes;
    std::unordered_map<Nv2aFsKey, std::unique_ptr<FsVariant>, Nv2aFsKeyHash> fs_variants;
    // The variant of the latest key looked up (null: none, or evicted since):
    // a draw with the same key as the one before skips the lookup.
    Nv2aFsKey fs_last_key;
    FsVariant* fs_last = nullptr;
    std::vector<VkPipeline> fs_retired;
    std::mutex fs_mu;
    std::condition_variable fs_cv;
    // A build for the workers: a draw variant's flavour or a vertex program's
    // pre-transform pass (vxf_variant_for), the one most draw work waits on first.
    struct FsJob {
        std::function<VkPipeline()> build;
        std::atomic<VkPipeline>* pipe;
        std::atomic<int>* state;
        std::atomic<uint64_t>* waiting;
        bool vxf;
    };
    std::deque<FsJob> fs_queue;
    std::vector<std::thread> fs_workers;
    bool fs_quit = false;
    uint32_t fs_building = 0;                          // builds running (fs_mu)
    bool vxf_building = false;   // (fs_mu) one vertex program build at a time: each holds GBs of compiler memory
    std::chrono::steady_clock::time_point fs_busy_since;   // (fs_mu) since builds were pending
    uint64_t fs_tick = 0;
    // The scissor of the draws being recorded (the batch's surface clip:
    // x, y, width, height in surface samples), or null: nv2a_raster_key().
    const uint32_t* fs_scissor = nullptr;
    VkPipeline fs_variant_pipeline(FsVariant& v, const Nv2aFsKey& key, bool vxf, uint64_t weight);
    struct FsStats {
        uint64_t keys = 0, built = 0, failed = 0, evicted = 0, max_live = 0;
        uint64_t variant_draws = 0, fallback_draws = 0, generic_draws = 0;
        uint64_t host_image_draws = 0;   // keys with a host image stage (class bit 9)
        uint64_t stage_set_binds = 0, stage_sets_made = 0, stage_set_resets = 0;   // set 1 (stage_set_for())
        double build_seconds = 0;   // summed over the workers
        double busy_seconds = 0;    // wall time with a build queued or running
        uint32_t workers = 0;
    } fs_stats;
    void fs_start();
    void fs_stop();
    void fs_collect();     // after a fence wait: destroys the retired pipelines
    // The pipeline for CPU-known draw slot `draw` (its snapshot's key): the
    // variant if ready, else the uber pipeline.  zmono: no draw before it in
    // the render pass raised a depth (its key may take RK_EARLY_DEPTH).
    VkPipeline fs_pipeline_for(uint32_t draw, bool vxf, uint32_t vertices, bool zmono, uint32_t msaa = 0);
    std::vector<VkPipeline> fs_draw_pipes;   // (record_iteration scratch)
    std::vector<VkDescriptorSet> fs_draw_sets;
    std::vector<VkPipeline> vxf_draw_pipes;  // (record_vxf scratch)
    struct VxfDraw { uint32_t count, index_base; bool by_index; uint32_t header; };
    std::vector<VxfDraw> vxf_draws;          // (record_vxf scratch: each draw's records)
    std::vector<uint32_t> vxf_order;         // (record_vxf scratch: its dispatches by pipeline)

    // Pipeline builds (see pipelines_ready()): one thread per pipeline,
    // started by init() (the GLSL parser's only when it is used, see
    // need_parser_pipeline()).  A build writes its VkPipeline, then counts
    // itself done (release): once pipeline_builds_pending is 0 the handles
    // may be read.  The threads are joined by destroy().
    std::vector<std::thread> pipeline_threads;
    std::atomic<uint32_t> pipeline_builds_pending{0};
    std::atomic<uint64_t> pipeline_weight_done{0};   // SPIR-V words of the finished builds
    uint64_t              pipeline_weight_total = 0;
    std::atomic<bool>     pipeline_build_failed{false};
    bool                  parser_pipeline_started = false;
    // The GLSL parser's build is not counted in pipeline_builds_pending: it
    // sets parser_pipeline_done when it ends (release; pipeline_build_failed
    // when it failed), and is waited for only when required (PusherMode::Gpu).
    bool                  parser_pipeline_required = false;
    std::atomic<bool>     parser_pipeline_done{false};
    bool parser_pipeline_ready() const { return parser_pipeline_done.load(std::memory_order_acquire) && pushbuf_pipeline; }
    std::chrono::steady_clock::time_point pipeline_builds_start;
    // state: set to 1 (built) / 2 (failed) and notified when the build ends.
    void start_pipeline_build(const char* what, uint64_t weight, VkPipeline* out, std::function<VkPipeline()> build,
                              bool required = true, std::atomic<int>* state = nullptr);
    VkPipeline create_compute_pipeline(const uint32_t* code, size_t words, const VkSpecializationInfo* spec = nullptr);

    // --- Render target (2048², covers any NV2A surface) ---
    VkImage          rt_color         = VK_NULL_HANDLE;
    Nv2aVkBlocks::Allocation rt_color_mem;
    VkImageView      rt_color_view    = VK_NULL_HANDLE;
    // Zeta render target (R32UI, the raw Z16 / Z24S8 word): the raster
    // operations in the fragment shader test and update it.
    VkImage          rt_zeta          = VK_NULL_HANDLE;
    Nv2aVkBlocks::Allocation rt_zeta_mem;
    VkImageView      rt_zeta_view     = VK_NULL_HANDLE;
    // Portable raster path: one lock bit per render-target pixel (R32UI,
    // rt_width / 32 × rt_height).
    VkImage          rt_lock          = VK_NULL_HANDLE;
    Nv2aVkBlocks::Allocation rt_lock_mem;
    VkImageView      rt_lock_view     = VK_NULL_HANDLE;
    // Set 2: an entry's colour and zeta target (bindings 0, 1); per
    // surface pool entry (surf_pool, entry 0 the targets above).
    VkDescriptorSetLayout rt_dsl      = VK_NULL_HANDLE;
    VkDescriptorPool rt_set_pool      = VK_NULL_HANDLE;
    struct PoolTargets {
        VkImage img[2] = {};
        Nv2aVkBlocks::Allocation mem[2];
        VkImageView view[2] = {};
        VkImageView sampled = VK_NULL_HANDLE;   // the colour target as a texture (an array view, entries 1..)
        VkDescriptorSet set = VK_NULL_HANDLE;
    } pool_rt[Nv2aSurfacePool::MAX_ENTRIES];
    int              surf_target      = -1;  // the entry of the batch's own key at prepare_batch (-1: none)
    uint64_t         surf_sampled     = 0;   // entries its draws sample (bits; surface_image)
    uint32_t         surf_cur         = 0;   // the entry the batch draws into
    uint64_t         surf_fresh       = 0;   // entries whose targets want the GENERAL layout (bits)
    void write_rt_set(uint32_t entry, VkImageView color, VkImageView zeta);
    // The render targets' and pool entries' memory (nv2a_vk_blocks.hpp).
    Nv2aVkBlocks     rt_blocks;
    bool make_storage_image(VkFormat fmt, uint32_t width, uint32_t height, VkImageUsageFlags extra_usage,
                            VkImage& img, Nv2aVkBlocks::Allocation& mem, VkImageView& view);
    VkRenderPass     rt_render_pass   = VK_NULL_HANDLE;
    VkFramebuffer    rt_framebuffer   = VK_NULL_HANDLE;
    // Render target size: RT_SURFACE_SAMPLES × render_scale (see
    // create_render_target()).
    static constexpr uint32_t RT_SURFACE_SAMPLES = 2048;
    uint32_t         rt_width         = RT_SURFACE_SAMPLES;
    uint32_t         rt_height        = RT_SURFACE_SAMPLES;
    bool             rt_initialized   = false;
    // Internal render scale: render-target pixels per surface pixel.  1 =
    // native (exact); larger values upscale (the render target grows with
    // it, see create_render_target()).  Set before init().
    uint32_t         render_scale     = 1;

    // --- Submission ---
    VkCommandPool    cmd_pool         = VK_NULL_HANDLE;
    // Submission slots: the later raster parts of a batch (see render())
    // are submitted while the earlier ones still run, up to SUBMIT_SLOTS
    // submissions in flight (XERMU_VK_SUBMIT_DEPTH=1: each submission
    // waited for at once).  cmd_render is the slot being recorded.
    static constexpr uint32_t SUBMIT_SLOTS = Nv2aVkProfiler::SLOTS;
    VkCommandBuffer  cmd_slots[SUBMIT_SLOTS]  = {};
    // Job groups (CPU parser, state slots, deferred render ends, a
    // timeline semaphore): while the running job parses on, or another job
    // waits behind it (more_hook), a batch's raster passes are recorded and
    // its submission left open; the next batches' passes follow in the same
    // command buffer, and their vertex pre-transform passes go into cmd_pre, which
    // the submission runs first, with no barrier between them (none reads
    // another's records): the GPU runs them side by side.  A serial taken
    // while a group is open is the one its submission will get; waits on it
    // through the timeline semaphore return once that is done.  The
    // submission goes (close_group) at the end of the last waiting job's
    // render (at a trap, while the GPU still runs earlier submissions: at
    // the next job's, see close_hook), before a batch that cannot join,
    // before this thread waits for an earlier submission, when another
    // thread starts a GPU wait (mt_waits), and before anything but a
    // deferring parse.
    VkCommandBuffer  cmd_pre[SUBMIT_SLOTS]    = {};
    VkCommandBuffer  cmd_vxf        = VK_NULL_HANDLE;   // where record_iteration puts the pre-transform (none: its own)
    uint32_t         group_n        = 0;                // batches in the open submission (0: none open)
    uint32_t         group_iters    = 0;                // record_iteration() calls in it
    // Batches per submission at most: GROUP_BATCHES, or GROUP_BATCHES_WIDE
    // while the GPU is the limit (group_wide: host_perf's smoothed GPU share
    // reached GROUP_WIDE_ON, until it falls below GROUP_WIDE_OFF; a single
    // window's share spikes past them on titles the GPU does not limit).  Each
    // submission costs ~0.1 ms of GPU time (Intel Xe, measured); wider groups
    // add latency, which costs titles the GPU does not limit (Zapper: 8 was
    // 2 % slower; Road Rage, GPU-bound: 8 % faster; 16 slower).
    static constexpr uint32_t GROUP_BATCHES = 4, GROUP_BATCHES_WIDE = 8;
    static constexpr double   GROUP_WIDE_ON = 0.90, GROUP_WIDE_OFF = 0.85;
    bool             group_wide     = false;
    uint32_t         group_max      = 0;                // (0: off)
    bool             group_pre      = false;            // its cmd_pre is in use
    uint32_t         rec_iter       = 0;                // the profiler iteration of the batch being recorded
    bool           (*more_hook)(void* user) = nullptr;  // (parsed_user) another job waits behind the running one
    uint64_t         group_stats[3] = {};               // submissions with a group, their batches, close_group() calls
    uint64_t         group_waits    = 0;                // mt_waits when the group opened: a wait from another thread closes it
    bool             raster_marked_ = false;            // (the recording submission's)
    uint32_t         ts_base_       = 0;
    VkFence          slot_fences[SUBMIT_SLOTS] = {};
    VkCommandBuffer  cmd_render       = VK_NULL_HANDLE;
    VkFence          frame_fence      = VK_NULL_HANDLE;   // (the recording slot's)
    // The submissions' completion (render-thread design 3.4): every
    // submission gets a serial; with a timeline semaphore (Vulkan 1.2
    // timelineSemaphore, Capabilities::timeline) each signals its serial and
    // waits are on the semaphore, else on the submission slot's fence (both
    // signal; the fence is reset only once its submission is known done).
    struct GpuTimeline {
        VkSemaphore sem = VK_NULL_HANDLE;   // (none: fences)
        uint64_t submitted = 0;             // the last submission's serial
        uint64_t completed = 0;             // every serial up to this one is done
    } timeline;
    uint32_t         submit_depth     = 2;
    uint32_t         frame_id         = 0;
    // Measured host cost of the emulated GPU (host_perf.hpp), logged at
    // debug level per window ("[host-perf]").
    HostPerfMeter    host_perf;
    bool             host_perf_on     = false;   // (init(): with debug logging; off: no extra clock reads)
    bool             host_perf_info   = false;   // XERMU_HOST_PERF=1: on, logged at info level
    void             host_perf_window();
    void             host_perf_tick();
    // S0 counters of the render-thread design (nv2a_s0_stats.hpp): render()
    // calls (and those with work), queue submissions, fence waits, frames
    // latched for display; and a hook the host-perf window calls (the
    // frontend's S0 log line, PusherSync::install).
    S0Counter        s0_renders, s0_renders_work, s0_submits, s0_fence_waits, s0_frames;
    // The same, split (nv2a_wait_stats.hpp): waits by cause (count, host ns
    // waited), submissions by kind (count, GPU ns when timed), parser
    // dispatches by why they ended (all, and those with raster work).
    S0Counter        s0_waits[NW_N], s0_wait_ns[NW_N];
    S0Counter        s0_submit_kind[NS_N], s0_submit_gpu_ns[NS_N];
    S0Counter        s0_batch_end[NB_N], s0_batch_end_raster[NB_N];
    void           (*s0_window)(void* user) = nullptr;
    void*            s0_window_user = nullptr;
    Nv2aVkProfiler   profiler;                         // XERMU_GPU_PROFILE (off: no queries)

    // Pusher iterations (parse → load → draw → store) per submission, and
    // submissions per render() before giving up for this call.
    // (the first submissions of a render are shorter, see render())
    static constexpr uint32_t ITERATIONS_PER_SUBMIT = 8;
    static constexpr uint32_t MAX_SUBMITS           = 35;
    // Parses per render() of the batched submissions (1 + 2 + 4 + 8 × 32),
    // also the limit of the pipelined ones (see pipelined_raster).
    static constexpr uint32_t MAX_ITERATIONS = 1 + 2 + 4 + ITERATIONS_PER_SUBMIT * (MAX_SUBMITS - 3);

    static constexpr const char* DEVICE_EXTENSION_HOST_MEMORY = "VK_EXT_external_memory_host";
    static constexpr const char* DEVICE_EXTENSION_INTERLOCK   = "VK_EXT_fragment_shader_interlock";
    static constexpr const char* DEVICE_EXTENSION_SAMPLE_LOCATIONS = "VK_EXT_sample_locations";

    // The optional device features the renderer adapts to, chosen at device
    // creation by prepare_device() and handed to init().  Each has a
    // fallback; XERMU_VK_DISABLE=interlock,dic,mdi,import (or "all") turns
    // them off for testing.
    struct Capabilities {
        // The device has what the renderer requires (prepare_device's result).
        bool supported = false;
        // VK_EXT_external_memory_host: guest RAM imported zero copy (else a
        // mirror, synced around each render).
        bool host_memory = false;
        // Ordered pixel interlock (VK_EXT_fragment_shader_interlock): the
        // full draw fragment shader.  Else the portable one (per-pixel
        // spinlock) and a barrier after each draw slot.
        bool interlock = false;
        // drawIndirectCount (Vulkan 1.2) with maxDrawIndirectCount >=
        // MAX_DRAWS: the parser's draw count drives one indirect draw.
        // Else a cull pass zeroes the unused slots and MAX_DRAWS are drawn.
        bool draw_indirect_count = false;
        // multiDrawIndirect with maxDrawIndirectCount >= MAX_DRAWS: the
        // fixed-count fallback is one call (else one call per slot).
        bool multi_draw_indirect = false;
        // depthClamp: the draws are not clipped at the depth range; the
        // fragment shader culls or clamps at ZMIN_MAX_CONTROL's clip range
        // in zeta units (also in w-buffer mode).  Else Vulkan clips at the
        // range (the z one, also in w-buffer mode).
        bool depth_clamp = false;
        // XERMU_VK_PIPELINE_STATS=1 (development): log the driver's
        // statistics of each compiled graphics pipeline (registers, spills,
        // SIMD width), VK_KHR_pipeline_executable_properties.
        bool pipeline_stats = false;
        // textureCompressionBC: the texture cache may keep DXT textures as BC
        // images where its self-test finds them exact (nv2a_vk_texcache.hpp).
        bool bc_textures = false;
        // Non-uniform indexing of sampled image arrays and runtime descriptor
        // arrays (Vulkan 1.2 descriptor indexing), with the interlock: the
        // texture cache's host images (the draw fragment shader's
        // NV2A_HOST_IMAGES build).  XERMU_VK_DISABLE=hostimg turns it off.
        bool host_images = false;
        // The host images' array (set 0 binding 10) update-after-bind, where
        // the plain limits leave fewer than 1024 slots and the update-after-
        // bind ones do not (Intel's Windows driver: 200 sampled images per
        // stage, 1048576 update-after-bind).  XERMU_VK_DISABLE=uab turns it off.
        bool host_images_uab = false;
        // Timeline semaphores (Vulkan 1.2 timelineSemaphore): the
        // submissions' completion (GpuTimeline).  Else fences.
        // XERMU_VK_DISABLE=timeline turns it off.
        bool timeline = false;
        // Anti-aliased surfaces drawn on the pixel grid (nv2a_common.glsl
        // MSAA_*; the fragment shader runs once per pixel, Vulkan's sample
        // mask gives the NV2A samples' coverage): bit m set, raster mode m
        // is drawn so (the parsers' CTL_MSAA_MODES).  CENTER_CORNER_2 needs
        // 2 samples in attachment-less framebuffers and either
        // VK_EXT_sample_locations (at the NV2A positions) or the standard
        // positions (the geometry shifted onto them, MSAA_CC2_STD);
        // SQUARE_OFFSET_4 needs 4 samples and the extension.  Both the
        // interlock and drawIndirectCount (the GPU parser's per-mode
        // counts).  XERMU_VK_DISABLE=msaa turns it off (every anti-aliased
        // surface at sample resolution, as before), =samplelocations
        // forces the standard positions (the fallback's test).
        uint32_t msaa_modes = 0;
        bool sample_locations = false;   // VK_EXT_sample_locations used
        bool variable_ms_rate = false;   // variableMultisampleRate: every mode in one render pass
        // The fast path: interlock and drawIndirectCount.
        bool full() const { return interlock && draw_indirect_count; }
    };

    // What the renderer needs from the logical device: extensions and a
    // feature chain (fragment stores and atomics required; drawIndirectCount,
    // multiDrawIndirect and the ordered pixel interlock when present).  Fill
    // it with prepare_device(), add the caller's own extensions, and chain
    // `features` into VkDeviceCreateInfo::pNext.  Not copyable (the chain
    // points into it).
    struct DeviceSetup {
        static constexpr uint32_t MAX_EXTENSIONS = 10;
        const char* extensions[MAX_EXTENSIONS] = {};
        uint32_t extension_count = 0;
        Capabilities caps;                   // what the renderer will use
        VkPhysicalDeviceFeatures2 features = {};
        VkPhysicalDeviceVulkan12Features vk12 = {};
        VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT interlock = {};
        VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR exec_props = {};
        DeviceSetup() = default;
        DeviceSetup(const DeviceSetup&) = delete;
        DeviceSetup& operator=(const DeviceSetup&) = delete;
        void add_extension(const char* e) {
            if (extension_count < MAX_EXTENSIONS) extensions[extension_count++] = e;
        }
    };
    // False when the device lacks something the renderer requires (Vulkan
    // 1.2, fragmentStoresAndAtomics).  Logs the chosen paths.
    static bool prepare_device(VkPhysicalDevice phys, DeviceSetup& setup);

    // ----- Lifecycle -----

    // `present_pass` is the render pass scanout() is recorded in (swapchain
    // pass, or an off-screen one for headless capture).  `caps`: those of
    // the DeviceSetup the device was created with.
    // The pipelines are compiled on background threads, started here (a cold
    // driver shader cache takes seconds per ubershader; warm, the driver's
    // cache makes them quick): init() returns before they are done.
    bool init(VkDevice dev, VkPhysicalDevice phys, VkQueue q, uint32_t family,
              VkRenderPass present_pass, const Capabilities& caps);
    // All pipeline builds started so far are done (render() and scanout()
    // may run; they wait or draw nothing until then).
    bool pipelines_ready() const {
        return pipeline_builds_pending.load(std::memory_order_acquire) == 0 &&
               (!parser_pipeline_required || parser_pipeline_done.load(std::memory_order_acquire));
    }
    // 0..1: the finished builds' share of all started ones (by SPIR-V size,
    // a rough measure of their compile time).
    float pipeline_progress() const {
        return pipeline_weight_total ? float(double(pipeline_weight_done.load(std::memory_order_acquire)) /
                                             double(pipeline_weight_total)) : 1.0f;
    }
    // Seconds since the first build started.
    double pipeline_build_seconds() const {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - pipeline_builds_start).count();
    }
    // Blocks until pipelines_ready(); false when a build failed.  Any thread.
    bool wait_pipelines();
    Capabilities caps;                       // as given to init()
    uint32_t parser_loop_budget = 0;         // PfifoControlBlock::loop_budget (init() picks it)
    uint32_t parser_lanes = 1;               // parser workgroup size (init() picks it)
    bool fs_pre_specialize = false;          // draw fragment variants through specialize_spirv() (init() picks it)
    // The pipeline cache, kept on disk (pipe_cache_open(), nv2a_vk_renderer.cpp):
    // every pipeline the renderer builds goes through it.
    VkPipelineCache pipe_cache = VK_NULL_HANDLE;
    std::string pipe_cache_dir, pipe_cache_path;   // ("": not kept on disk)
    uint32_t pipe_cache_ids[3] = {};               // vendorID, deviceID, driverVersion
    uint8_t pipe_cache_uuid[VK_UUID_SIZE] = {};
    // Pipeline builds hold it shared, a save exclusively: Intel's Windows driver
    // crashed in vkGetPipelineCacheData while another thread built a pipeline
    // through the same (loaded) cache.
    std::shared_mutex pipe_cache_rw;
    std::atomic<uint32_t> pipe_cache_new{0};       // pipelines built through it this run
    std::atomic<bool> pipe_cache_save_due{false};  // (a save put off: a build was running)
    // A save put off too long (pipe_cache_save_overdue): the variant workers'
    // builds pass this gate first, so that one holding it while it waits for
    // the exclusive lock holds off their new builds (they ran back to back
    // while variants were queued, and every periodic save was put off).
    std::mutex pipe_cache_turnstile;
    std::atomic<int64_t> pipe_cache_saved_at{0};   // steady_clock ticks: the open or the last save
    void pipe_cache_save_overdue();          // variant workers, after a build: a save put off too long
    size_t pipe_cache_loaded = 0, pipe_cache_saved = 0;   // (bytes: at open, at the last save)
    uint32_t pipe_cache_saves = 0;                 // (pipe_cache_saved / _saves: under pipe_cache_file_m)
    // A save takes the data under pipe_cache_rw (exclusive) and writes the
    // file under this one, so that builds wait only for the copy; a copy
    // older than the file's (pipe_cache_snap / _written: their order under
    // pipe_cache_rw) is not written.
    std::mutex pipe_cache_file_m;
    uint64_t pipe_cache_snap = 0, pipe_cache_written = 0;
    void pipe_cache_open(const VkPhysicalDeviceProperties& props, bool driver_disk_cache);
    void pipe_cache_built();                 // after each pipeline: a save every few
    // (!wait: put off while a build runs; `gate`: released once the lock is held)
    void pipe_cache_save(bool wait, std::unique_lock<std::mutex>* gate = nullptr);
    // The push buffer parser runs on the CPU (Nv2aCpuPusher: the GLSL
    // parser's source compiled as C++) between the submissions, writing the same
    // state buffer; the GPU runs only the raster passes.  XERMU_PUSHER=gpu
    // selects the GLSL parser.  In copy mode it reads the mirror and writes
    // both the mirror and guest RAM.
    //
    // Which parser runs (pusher_mode, XERMU_PUSHER=auto|cpu|gpu overrides
    // it): Cpu or Gpu that one from the start; Auto measures both on the
    // running title and keeps the cheaper.  Auto starts on the CPU (its
    // GLSL pipeline builds meanwhile, not waited for), then measures the
    // parse cost per method over windows of about a second: CPU, GPU, CPU.
    // The CPU's cost is its dispatches' time; the GPU's the parse part of
    // its submissions (timestamps), or a whole submission's time when it
    // only parsed (a poll, a fence: the CPU parser needs no submission for
    // those).  Both parsers keep the same state, so the renderer can switch
    // between two render() calls.  One decision per title (attach_guest_ram).
    enum class PusherMode { Auto, Cpu, Gpu };
    PusherMode pusher_mode = PusherMode::Auto;   // set before init() / attach_guest_ram()
    bool pusher_mode_env = false;                // XERMU_PUSHER set (init())
    // The CPU parser for good, before the title's first render (the lag
    // model's puller, PusherSync::install_lag).
    void use_cpu_pusher() { pusher_mode = PusherMode::Cpu; cpu_pusher = true; choice.phase = PusherChoice::Decided; }
    // The lag model will be installed: the CPU parser whatever the mode, so
    // the GPU parser's pipeline is not built (set before init()).
    bool cpu_puller = false;
    // The GPU time model (XERMU_GPU_MODEL=cost, the lag model's CPU parser):
    // the control block's PTIMER is the modelled GPU clock, which each
    // render() starts at the later of its own value and the input's PTIMER.
    // Set before init(): the draw pipelines then count the pixels the model
    // prices (nv2a_draw.frag.glsl OPT_COST).
    bool gpu_cost = false;
    static const char* pusher_mode_name(PusherMode m) {
        return m == PusherMode::Cpu ? "cpu" : m == PusherMode::Gpu ? "gpu" : "auto";
    }
    static bool pusher_mode_from_name(const char* s, PusherMode& m) {
        if (!s) return false;
        if (!strcmp(s, "auto")) m = PusherMode::Auto;
        else if (!strcmp(s, "cpu")) m = PusherMode::Cpu;
        else if (!strcmp(s, "gpu")) m = PusherMode::Gpu;
        else return false;
        return true;
    }
    bool cpu_pusher = true;                      // the parser of the next render()
    // Starts the GLSL parser's pipeline build if not yet: waited for when
    // the mode is Gpu, in the background for Auto.
    void need_parser_pipeline();
    // Auto's measurement (see pusher_mode).
    struct PusherChoice {
        enum Phase { Warmup, Cpu1, WaitGpu, Gpu, Cpu2, Decided } phase = Warmup;
        std::chrono::steady_clock::time_point window_start{};
        double cost_ns[2] = {};          // CPU, GPU parse cost
        uint64_t methods[2] = {};        // methods parsed meanwhile
        uint32_t methods_at_window = 0;  // CTL_STAT_METHODS at the window's start
    } choice;
    double gpu_parse_cost_ns = 0;        // accumulated by render() while the GPU parses (Auto)
    void choose_pusher();                // before a render: the window's bookkeeping, the decision
    Nv2aCpuPusher cpu_parser;
    // The decoded-texture cache (nv2a_vk_texcache.hpp): descriptor bindings
    // 5 and 6; used for batches whose draws the CPU knows (raster_parts).
    Nv2aTexCache texcache;
    bool pipelined_raster = false;           // one iteration per submission, CPU-known draw counts (init())
    bool opt_texrec = true;                  // XERMU_VK_TEXREC: the draws' texture records (parser) and
                                             // fragment shader constant 22 (init())
    bool opt_isum_bytes = true;              // XERMU_VK_ISUM_BYTES: fragment shader constant 21 (init())
    // Submission time budget.  A driver resets the GPU when one submission
    // runs too long (Windows' TDR: ~2 s by default), and a batch's raster
    // passes or a long parser dispatch can take far more than a frame
    // (Gauntlet Dark Legacy in-game: 0.3-0.4 s submissions on an Intel Xe).
    // Each submission's GPU time is measured (timestamps around its raster
    // part and its parse), and the work per submission adapted to stay
    // near submit_target_ns on this GPU: the draws of one batch's raster
    // passes go into several submissions (raster_chunk list vertices each,
    // from the highest time per vertex seen, decaying; a draw with more is
    // drawn in parts, at primitive boundaries, when much longer), the
    // parser's dispatches get a loop budget (parse_budget, see
    // PfifoControlBlock::loop_budget), and the batched submissions go back
    // to one iteration.  Neither changes what is rendered.
    double submit_target_ns = 50e6;   // (init(); XERMU_VK_SUBMIT_MS overrides it)
    static constexpr uint32_t RASTER_CHUNK_START = 96;        // list vertices (before any measurement)
    static constexpr uint32_t RASTER_CHUNK_MAX   = 1u << 16;
    static constexpr uint32_t PARSE_BUDGET_MAX   = 1u << 17;
    static constexpr uint32_t PARSE_BUDGET_MIN   = 1u << 12;
    VkQueryPool submit_ts_pool     = VK_NULL_HANDLE;   // 3 timestamps per slot (none: no timing, fixed limits)
    double      submit_ns_per_tick = 0;
    uint64_t    submit_ts_mask     = 0;
    uint32_t    raster_chunk       = RASTER_CHUNK_START;
    static constexpr double RASTER_COST_DECAY = 0.9;           // per measured part
    static constexpr double RASTER_COST_DECAY_FAST = 0.5;      // per part under an eighth of the target
    bool        chunk_fast = true;                                // (XERMU_VK_CHUNK_FAST=0: off)
    // Timestamps per submission slot: 0 start, 1 raster part done, 2 end,
    // 3 (chunk_fast, a batch's first part) its draws' start, after the
    // surface and texture decode passes.  record_iteration() writes query
    // draw_stamp_query there (~0u: none) and sets draw_stamped.  4 (TS_PRE,
    // a group's cmd_pre): its start, which runs before 0; the GPU time the
    // statistics count (host_perf, S0) then runs from it to 2.
    static constexpr uint32_t TS_PRE = 4, TS_PER_SLOT = 5;
    uint32_t    draw_stamp_query = ~0u;
    bool        draw_stamped = false;
    static constexpr uint32_t RASTER_SPLIT = 4;
    double      raster_ns_per_vertex = 50e6 / RASTER_CHUNK_START;
    // The time per list vertex after a raster part of `taken` list vertices
    // took `part_ns`: raised at once by a part of an eighth of the target or
    // more, else decaying (fast: by half), never below the largest chunk's.
    // A shorter part's time is mostly its fixed cost (the passes before its
    // draws, the pre-transform), so per vertex it would keep the chunk small:
    // Midtown Madness 3 in-game split batches of a few ms into ~15 parts of
    // ~0.7 ms (4-7 vertex parts of 0.1-1 ms set the estimate).
    static double raster_cost_after(double est, double part_ns, uint32_t taken, double target_ns, bool fast) {
        const bool long_part = part_ns >= target_ns / 8;
        const double decayed = est * (fast && !long_part ? RASTER_COST_DECAY_FAST : RASTER_COST_DECAY);
        const double seen = long_part && taken ? part_ns / taken : 0.0;
        return std::max({seen, decayed, target_ns / RASTER_CHUNK_MAX});
    }
    uint32_t    parse_budget       = PARSE_BUDGET_MAX;
    // Diagnostic fast-forward (xermu_capture --raster-from): false runs the
    // push buffer parser only, without the surface clear, load, draw and
    // store passes.  The pusher state stays exact, but guest surfaces are
    // not rendered and occlusion reports count no pixels.  Default true.
    bool raster = true;
    void destroy();
    // A renderer dropped without destroy() (a failed boot) must still stop its threads.
    ~Nv2aVkRenderer() { stop_threads(); }
    void stop_threads();
    // The GPU-side machine state (pusher control block, PGRAPH method
    // registers, vertex program and constants, draw records) as at power-on.
    // The device must be idle.
    void reset_state();
    // Save states (nv2a_pgrs.hpp), the GPU idle (the drain, or a load's
    // barrier): the state buffer as the last run left it (the current slot;
    // either parser's), its batch-local areas zero, and the CPU parser's
    // evaluator scratch and report list position.  A load puts it into every
    // slot, whichever parser runs next, and drops what the host kept of the
    // previous state (texture cache, resident surfaces: rebuilt from RAM).
    void save_guest_state(Nv2aPgrs& p);
    void load_guest_state(const Nv2aPgrs& p);
    // The power-on contents of a state buffer (GpuBufferLayout::TOTAL_SIZE
    // bytes at `state`): what reset_state() writes.
    static void power_on_state(void* state) {
        memset(state, 0, GpuBufferLayout::TOTAL_SIZE);
        reinterpret_cast<PfifoControlBlock*>(static_cast<uint8_t*>(state) + GpuBufferLayout::CTL_OFFSET)
            ->pending_kind = ~0u;
    }

    // Bind the emulator's guest RAM (`size` bytes, a power of two: 64, 128
    // or 256 MB): imported when the driver allows, else mirrored.  Call again
    // after re-creating the emulator (null detaches): each call starts from
    // the power-on GPU state (reset_state()).
    // `backing_fd` (POSIX, optional) is the shared-memory object behind
    // `ram` (the fastmem memfd, RAM at offset 0): the renderer then imports
    // its own read-write view of it, zero copy.  The emulator's view of
    // guest RAM has read-only (SMC-tracked) code pages, which the import
    // cannot pin.  `backing_section` (Windows, optional) is the same for the
    // fastmem window's section HANDLE.  XERMU_VK_IMPORT=0 forces copy mode.
    bool attach_guest_ram(uint8_t* ram, uint32_t size, int backing_fd = -1, void* backing_section = nullptr);
    // The attached RAM's write watch for the texture cache (after
    // attach_guest_ram(), which drops the previous one).
    void set_ram_watch(const Nv2aTexCache::RamWatch& w) { texcache.ram_watch = w; }
    // Watch the RAM pages of the textures each batch's draws sample
    // (Nv2aTexCache::watch_sources; PusherSync::install_write_flush).
    bool watch_draw_reads = false;
    // The vertex arena (nv2a_vertex_arena.hpp; XERMU_VK_VERTEX_ARENA=0: off):
    // with the CPU parser on imported RAM, each batch's vertex arrays are
    // copied when it has been parsed and its draws fetch from the copy.  The
    // arena's map follows each state slot's state (slot_size), its data is
    // the slot's arena_data (binding 9); with it off the masks are all 0.
    bool vertex_arena_on = Nv2aVertexArena::on_from_env();
    // Texture source snapshots in the arena (Nv2aTexCache::Snapshots;
    // XERMU_TEXCACHE_SNAPSHOT=0: off).
    // Whether every batch from now on can read copied pages through
    // snapshots (Nv2aTexCache::cow): see render().
    bool cow_ready() const {
        if (pusher_mode != PusherMode::Cpu || !cpu_pusher || !vertex_arena_on || !snapshots_on || ram_mirror || !guest_ram ||
            !watch_draw_reads || !texcache.reserve_ok() || (!state_slots_tried && state_slots_max > 1))
            return false;
        for (uint32_t s = 0; s < state_slots; ++s)
            if (!arena_data[s].ptr || arena_data[s].dwords < 4 * Nv2aTexCache::RESERVE_SNAP_DW) return false;
        return true;
    }
    bool snapshots_on = [] { const char* e = std::getenv("XERMU_TEXCACHE_SNAPSHOT"); return !e || *e != '0'; }();
    uint32_t slot_size() const { return GpuBufferLayout::TOTAL_SIZE + Nv2aVertexArena::MAP_BYTES + nv2a_vxf::VXF_TABLE_DWORDS * 4u; }
    // Each slot's arena data: MIN_DATA_DWORDS at first, doubled (up to the
    // guest RAM size: a batch cannot read more distinct bytes) for the next
    // batches when one's copies did not fit (that one reads guest RAM for
    // what did not fit).  Host-visible: device-local where the heap is large
    // (resizable BAR, unified memory), else system memory.  Replaced buffers
    // are freed when the device is idle.  arena_dummy: the binding of sets
    // without an arena (the scanout's; all with the arena off).
    struct ArenaData {
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        uint32_t* ptr = nullptr;
        uint32_t dwords = 0;
    };
    ArenaData arena_data[MAX_STATE_SLOTS];
    ArenaData arena_dummy;
    ArenaData const_tables;   // binding 12: the shaders' constant tables (nv2a_tables.glsl)
    std::vector<ArenaData> arena_retired;
    uint32_t arena_want = Nv2aVertexArena::MIN_DATA_DWORDS;   // the size slots grow to at their next batch
    bool arena_grow_failed = false;
    bool arena_device_local = false;                         // the last allocation's placement
    uint64_t arena_grows = 0, arena_full_batches = 0;
    bool arena_alloc(ArenaData& a, uint32_t dwords);
    void arena_free(ArenaData& a);
    bool arena_ensure(uint32_t s);
    void arena_write_set(uint32_t s);
    uint32_t* arena_of(uint32_t s) const {
        return reinterpret_cast<uint32_t*>(slot_base(s) + GpuBufferLayout::TOTAL_SIZE);
    }
    // Slot s's vertex pre-transform dispatch table (nv2a_vxf_table.hpp), after its arena map.
    uint32_t* vxf_table_of(uint32_t s) const { return arena_of(s) + Nv2aVertexArena::MAP_BYTES / 4u; }
    Nv2aVertexArena::Stats arena_stats;
    const Nv2aVertexArena::Snapshot* arena_snap = nullptr;   // the render thread's job's (Nv2aLagModelT::snapshot_vertex)
    uint32_t arena_masks[GpuBufferLayout::MAX_DRAWS] = {};   // the last fill's (host copy)
    bool arena_masks_set = false;                           // some slot's masks may be non-zero
    std::vector<uint8_t> arena_wr_pages;                    // the batch's own GPU writes (4 KB pages)
    // The render thread (Nv2aLagModel): called on it once the run's batches
    // are parsed and their arrays copied, before render() waits for the GPU.
    // `no_draw_open`: no draw left open (draw_open), so what every draw
    // parsed so far reads (textures, vertex arrays) is read; the methods a
    // trap or flip stall left to a later run are not parsed yet (the hook
    // tells by the control block's status and method count).
    void (*parsed_hook)(void* user, bool no_draw_open) = nullptr;
    // Whether the parser's state (its method registers first) has a draw
    // open: SET_BEGIN_END begun, its sources read at a later END.
    static bool draw_open(const uint32_t* state) {
        return state[GpuBufferLayout::PGRAPH_STATE_OFFSET / 4 + NV097_SET_BEGIN_END_SLOT] != NV097_SET_BEGIN_END_OP_END;
    }
    void* parsed_user = nullptr;

    // ----- Per-frame -----

    // The PFIFO pusher registers handed to / taken back from the GPU.
    struct PusherRegs {
        uint32_t dma_put = 0, dma_get = 0, dma_base = 0, subroutine = 0;
        uint32_t ramht = 0, pramin_base = 0;
        uint32_t dma_limit = 0xFFFFFFFF;    // the last push buffer word the pusher fetches (see pusher_regs)
        uint32_t pgraph_surface = 0;        // NV_PGRAPH_SURFACE (in/out)
        uint32_t pgraph_debug7 = 0;         // NV_PGRAPH_DEBUG_7
        // NV_PFB_TILE[8]: { base | valid (bit 0), limit } (2D operations stop
        // at a tile's end).
        uint32_t tiles[16] = {};
        uint32_t ptimer_lo = 0, ptimer_hi = 0;   // PTIMER TIME_0 / TIME_1 now (notifier timestamps)
        // Out:
        uint32_t ref = 0, pgraph_ref = 0;
        bool     ref_valid = false;         // the parser has seen SET_REFERENCE
        bool     pgraph_ref_valid = false;  //   / NV044 SET_MONOCHROME_COLOR0
        bool     dma_fault = false;         // stopped at a DMA pusher error (status 4)
        uint32_t dma_error = 0;             // the error: NV_PFIFO_CACHE1_DMA_STATE [31:29]
                                            //   (also behind a trap, status 2)
        bool     trapped = false;           // stopped at a trap:
        uint32_t trap_addr = 0, trap_data = 0;  //   method | subchannel << 16, data,
        uint32_t trap_nsource = 0;          //   NV_PGRAPH_NSOURCE
    };

    // Run the GPU pusher over [dma_get, dma_put) and everything it draws.
    // Blocking.  Updates regs.dma_get / subroutine / ref.
    void render(PusherRegs& regs);
    // The GPU time model's pixel parts (GPU_COST_COUNTS, the lag model's
    // runs): each batch with draws leaves a record (Nv2aCostBatch, numbered
    // from cost_id0 on) that is priced once its GPU work is done, without
    // waiting for it: before its state slot is reused, or by the commit
    // that needs it (cost_apply, which waits then).  The render thread adds
    // records, any thread prices them (cost_m).
    std::deque<Nv2aCostBatch> cost_batches;
    uint64_t cost_id0 = 0;
    std::mutex cost_m;
    uint64_t cost_end() { std::lock_guard<std::mutex> g(cost_m); return cost_id0 + cost_batches.size(); }
    void cost_harvest() { std::lock_guard<std::mutex> g(cost_m); cost_harvest_locked(); }
    void cost_harvest_locked();
    void cost_price(Nv2aCostBatch& b);
    // Whether records before `end` are priced (no wait).
    bool cost_done(uint64_t end);
    // Records [b0, b1) added to run `log`'s fence times (nv2a_cost_apply),
    // their GPU work waited for first; they and those before are dropped.
    // Returns their pixel time.
    uint64_t cost_apply(uint64_t b0, uint64_t b1, std::vector<Nv2aFenceWrite>& log);
    // The startup check of the counts (cost_selftest): known triangles
    // counted exactly by this driver.  Else the model prices draws by the
    // surface clip (GPU_COST_ESTIMATE).
    bool cost_counts_ok = false;
    void cost_selftest();
    static void regs_from_ctl(PusherRegs& regs, const PfifoControlBlock* c) {   // (render()'s results)
        regs.pgraph_surface = c->pgraph_surface;
        regs.trapped    = c->trap_pending != 0;
        regs.dma_fault  = c->status == 4;
        regs.dma_error  = c->dma_error;   // (also behind a trap: status 2)
        regs.trap_addr  = c->trap_addr;
        regs.trap_data  = c->trap_data;
        regs.trap_nsource = c->trap_pending;
        regs.dma_get    = c->dma_get;
        regs.subroutine = c->subroutine;
        regs.ref        = c->ref;
        regs.pgraph_ref = c->pgraph_ref;
        regs.ref_valid        = (c->ref_seen & 1) != 0;
        regs.pgraph_ref_valid = (c->ref_seen & 2) != 0;
    }
    // The render thread (Nv2aLagModel, parsed_user): called on it once the
    // run's results are final for the guest (`regs` as render() returns
    // them): parsed, and the GPU work it leaves in flight either done or
    // the RAM that work writes and reads guarded (the deferred render end).
    // What render() does after it (the next state slot's wait) changes
    // nothing the guest sees.
    void (*ready_hook)(void* user, const PusherRegs& regs) = nullptr;

    // Display mode for scanout: framebuffer address (RAM offset), size,
    // pitch in bytes and pixel format.
    enum class DisplayFormat : uint32_t { X8R8G8B8 = 0, R5G6B5 = 1, X1R5G5B5 = 2 };
    // line_shift 1: a field buffer, display line y shows buffer line y / 2.
    // blank: no mode programmed, the framebuffer scans out black.
    void set_display(uint32_t start, uint32_t width, uint32_t height,
                     uint32_t pitch, DisplayFormat format, uint32_t line_shift = 0, bool blank = false);

    // The PVIDEO video overlay, composited over the framebuffer by scanout
    // (PVIDEO registers of the buffer in use; see update_display).
    struct Overlay {
        bool     enabled = false;
        bool     color_key = false;     // FORMAT DISPLAY: only where the framebuffer has the key
        bool     yuy2 = false;          // FORMAT COLOR: 1 = CR8YB8CB8YA8 (YUY2), 0 = YB8CR8YA8CB8 (UYVY)
        uint32_t address = 0;           // BASE + OFFSET (guest RAM)
        uint32_t limit = 0;             // BASE + LIMIT
        uint32_t pitch = 0;             // bytes per line
        uint32_t in_width = 0, in_height = 0;
        uint32_t point_in = 0;          // POINT_IN: S [14:0] (1/16), T [31:17] (1/8)
        uint32_t out_x = 0, out_y = 0, out_width = 0, out_height = 0;
        uint32_t ds_dx = 0, dt_dy = 0;  // input step per output pixel (1 << 20 = 1)
        uint32_t key = 0;               // COLOR_KEY (R8G8B8)
    };
    void set_overlay(const Overlay& o);

    // The DAC palette (PRMDIO, 256 × R, G, B) scanout passes the
    // framebuffer through, or none (identity) until the guest writes it.
    void set_gamma(const uint8_t* palette, bool enabled);

    // Host-side presentation (present_params.hpp): takes effect at the next
    // scanout.  The scanout pass applies its geometry and scaling filter
    // (present_rect()); `widescreen`: the console is set to widescreen (the
    // Auto aspect of SD modes).
    void set_present_params(const PresentParams& p, bool widescreen = false) {
        present_params_ = p;
        present_widescreen_ = widescreen;
    }
    const PresentParams& present_params() const { return present_params_; }

    // Copy mode only: refresh the RAM mirror from guest RAM (no-op when
    // imported).  Call before scanout() when the guest may have drawn with
    // the CPU.
    void sync_ram_to_gpu();

    // Latch the picture the scanout shows: copy the framebuffer at
    // PCRTC_START and the overlay image out of guest RAM, with the display
    // mode, overlay and palette set above, into a display slot.  scanout()
    // shows the latest latch.  The scanout reads RAM only when the GPU runs
    // it, later: by then the guest may have flipped and the pusher begun the
    // next frame in the buffer it read (a frame with geometry missing, or an
    // older one).  Call with the pusher idle (the renderer lock held).  The
    // latch is written into a slot no scanout in flight holds (scanout(hold)).
    // `copy_ram` false: the RAM is copied by copy_latched_ram(), called
    // after the renderer lock is let go (a guarded page there waits for the
    // render thread, which takes that lock).  The latch is published (the
    // scanout shows it) once its RAM is copied.  Guest RAM is read here, so
    // call it on the thread that runs the guest CPU (or with none running):
    // a guarded page's fault runs that thread's flush of the GPU's work
    // (Executor::gpu_guard_fault).  Returns false when no slot was free
    // (the scanout keeps the last latch).
    bool latch_display(bool copy_ram = true);
    void copy_latched_ram();

    // Record the scanout into `cmd`, inside the present pass given to
    // init(): the latest published latch (latch_display) → the rectangle of
    // `extent` that present_rect() gives (black around it), with the
    // presentation's scaling filter.  PresentPreset::Raw fills `extent`,
    // nearest (1:1 when `extent` is the display size: captures).  `hold`:
    // the slot it reads stays unwritten until display_release(slot) (the
    // caller's frame is done); returns the slot, or -1 when nothing was
    // drawn.
    int scanout(VkCommandBuffer cmd, VkExtent2D extent, bool hold = false);
    void display_release(int slot);
    // Held by a scanout's caller from scanout() until its command buffer is
    // submitted, when the latch runs on another thread: a latch that grows
    // the display buffer (a larger display mode) replaces it and rewrites
    // display_set, which a command buffer being recorded must not see.
    std::mutex display_use_m;

    // The device queue, shared by the renderer's submissions and the
    // frontend's presenter: held around each vkQueueSubmit / vkQueuePresentKHR
    // / wait for the queue (Vulkan's external synchronisation of a VkQueue),
    // never longer, so the presenter does not wait for a render.
    std::mutex queue_m;

    // The state slot s becomes the current one: state_ptr, desc_set, the
    // texture cache's table.
    void use_state_slot(uint32_t s);
    // A write to slot 0's control block outside the parser (between renders:
    // display, gamma, overlay): also into the CPU parser's host copy and the
    // other slots, so that a slot sync never takes an old value back.
    void ctl_written(const void* field, size_t bytes);
    // The live vertex program constants (192 vec4s, the state buffer's x, y,
    // z, w dwords): a dword as the parser last left it, and a write between
    // renders (PGRAPH RDI), into every slot and the CPU parser's host copy.
    static constexpr uint32_t VSH_CONST_DWORD = (GpuBufferLayout::VS_PROGRAM_OFFSET + 136 * 16) / 4;
    static constexpr uint32_t VSH_CONST_DWORDS = 192 * 4;
    uint32_t vsh_const_read(uint32_t dword) const {
        if (!state_ptr || dword >= VSH_CONST_DWORDS) return 0;
        return reinterpret_cast<const uint32_t*>(read_state())[VSH_CONST_DWORD + dword];
    }
    void vsh_const_write(uint32_t dword, uint32_t value);
    void ctl_update(uint32_t& field, uint32_t v);
    PfifoControlBlock* ctl() {
        return reinterpret_cast<PfifoControlBlock*>(static_cast<uint8_t*>(state_ptr) +
                                                   GpuBufferLayout::CTL_OFFSET);
    }
    // The state buffer for the CPU's per-draw reads (draw commands, draw
    // state, draw ext): the CPU parser's host copy when it parses (the same
    // content: it writes every change to both, the passes do not write
    // these areas on the CPU-known range paths; mapped GPU memory costs
    // 120-330 ns per 64-byte line to read), else the mapped buffer (the GPU
    // parser writes it).  ctl() and indirect-draw offsets stay on state_ptr.
    const uint8_t* read_state() const {
        const uint32_t* h = cpu_pusher ? cpu_parser.host_state() : nullptr;
        return reinterpret_cast<const uint8_t*>(h ? h : static_cast<const uint32_t*>(state_ptr));
    }

private:
    bool create_state_buffer();
    void write_slot_set(uint32_t s);
    bool create_vxf_buffer();
    bool create_descriptors();
    bool ensure_display_buffer(VkDeviceSize slot_bytes);
    bool create_render_target();
    bool create_pipelines(VkRenderPass present_pass);
    void log_pipeline_stats(VkPipeline p);
    // key: the fragment shader's specialisation (nullptr: the uber shader).
    // xf_parts: the vertex shader's transform parts (bit 0 the vertex
    // program interpreter, bit 1 the fixed function; nv2a_xform.glsl).
    VkPipeline create_graphics_pipeline(const uint32_t* vs, size_t vs_words,
                                        const uint32_t* fs, size_t fs_words,
                                        VkRenderPass pass, uint32_t color_attachments,
                                        const Nv2aFsKey* key = nullptr, bool lean = false, uint32_t xf_parts = 3,
                                        uint32_t msaa = 0);
    // A draw pipeline (full or NV2A_VXF vertex shader) for a key; lean: the
    // uber key with OPT_LEAN (draw_lean_pipeline); msaa: the uber shader's
    // raster mode (a key's is its Nv2aFsKey::MSAA).
    VkPipeline create_draw_pipeline(bool vxf, const Nv2aFsKey* key, bool lean = false, uint32_t xf_parts = 3,
                                    uint32_t msaa = 0);
    // One pusher iteration: the parse pass and/or the raster passes (clear,
    // load, draw, store).
    // A part of a batch's draws (CPU-known): `count` draws from `first`,
    // the first from its list vertex `head`, the last up to list vertex
    // `tail_end` (~0u: all of it).
    struct DrawRange { uint32_t first = 0, count = 0, head = 0, tail_end = ~0u; };
    // The submissions in flight (render()); members so that, with the
    // deferred render end (defer_drain), they stay in flight from one
    // render() to the next.
    struct RenderFlight {
        bool busy = false, split = false;
        bool draw_stamped = false;    // timestamp 3: its draws' start (see draw_stamp_query)
        bool pre = false;             // a group's cmd_pre ran first (timestamp TS_PRE)
        uint32_t kind = 0;            // (S0: what it carries)
        uint32_t taken = 0;           // a raster part's list vertices (0: not a raster part)
        DrawRange range;
    };
    RenderFlight flights_[SUBMIT_SLOTS];
    bool submit_slot_(uint32_t s, uint32_t kind);
    void end_submission(uint32_t s, uint32_t kind, uint32_t taken, const DrawRange* range);
    void close_group();
    uint64_t sub_serial_[SUBMIT_SLOTS] = {};          // the submission slots' serials
    uint32_t next_slot_ = 0;
    uint64_t slot_serial_[MAX_STATE_SLOTS] = {};      // each state slot's last submission
    bool zpass_pending_ = false;                      // a queued batch counts ZPASS pixels
public:
    // Deferred render end (the render thread's lag model sets this, see
    // PusherSync::install_lag): a CPU-parser render() ends without waiting
    // for its GPU work.  Its batches parse into state slots 1.. only, so
    // slot 0, the current one between renders, is never in flight; the RAM
    // pages the queued work writes (clears, surface stores) are handed to
    // guard_writes (Executor::guard_gpu_writes: no access until the work is
    // done) with the last serial.  Without a timeline semaphore, three state
    // slots, or when guard_writes refuses: render() drains as before.
    bool defer_drain = false;
    // (Pages [first, pages) of page_bits; the bits outside are not read.)
    bool (*guard_writes)(void* user, const uint8_t* page_bits, uint32_t pages, uint64_t serial, uint32_t first) = nullptr;
    static constexpr uint64_t GUARD_OWNED = ~uint64_t(0);   // its serial for owned pages (Executor::GPU_OWNED)
    // And the pages that work reads (hz.read_pages), with the same serial:
    // a CPU store there waits for it (Executor::note_gpu_reads).
    void (*note_reads)(void* user, const uint8_t* page_bits, uint32_t pages, uint64_t serial, uint32_t first) = nullptr;
    void* guard_user = nullptr;
    // The last serial a render() left in flight (0: none), and the latest
    // known done; any thread (the CPU thread's waits, the fault handler).
    std::atomic<uint64_t> gpu_deferred_serial{0};
    std::atomic<uint64_t> gpu_done_mt{0};
    bool gpu_pending_mt();
    void wait_gpu_mt(uint64_t serial);
    bool gpu_done_now_mt(uint64_t serial);   // whether it is done, without waiting
    void wait_gpu_idle_mt() { if (const uint64_t s = gpu_deferred_serial.load(std::memory_order_acquire)) wait_gpu_mt(s); }
    struct DeferStats { uint64_t renders = 0, deferred = 0, drained = 0, refused = 0; } defer_stats;
    // Surface residency (CPU-known batches, render scale 1; see
    // nv2a_surface_pool.hpp): a pool of render targets, each holding what
    // its last batch's store left, which the store made equal to what a
    // load would read back.  A batch on the surfaces of a valid entry draws
    // into it and skips its load: no RAM write there since, neither a CPU or
    // host write (the pages' write generations, watched from before the
    // entry's load) nor one the parser listed (its dirty list, but for a
    // batch's own surface stores into its own entry), nor an iteration
    // drawn with the GPU's counts (all entries dropped).
    // XERMU_SURFACE_POOL_MB: the extra targets' budget (default: 1/32 of the
    // largest device-local heap, 16 to 256 MB; 0: the full-size target only).
    Nv2aSurfacePool surf_pool;
    uint32_t surf_dirty_seen = 0;   // GPU parser: the dirty[] entries surface_resident_writes() took
    std::atomic<uint64_t> mt_waits{0};   // wait_gpu_mt calls that waited
    // A group left open between jobs (a deferred end at a trap, see
    // render()): other threads wait on serials up to submitted_mt's once
    // submitted; for a later one, wait_gpu_mt asks close_hook(parsed_user)
    // for the open group's submission (the render thread's, or under the
    // renderer lock between its jobs: close_group()).
    std::atomic<uint64_t> submitted_mt{0};
    void (*close_hook)(void* user) = nullptr;
    std::atomic<bool> close_wanted{false};   // (close_hook's request to the render thread)
    void submit_open_group() { close_group(); }
    // The report list (Nv2aCpuPusher::ZpassList): each counting draw's count,
    // copied after its batch's passes into the report ring (after the state
    // slots in state_buffer2, ZpassList::RING dwords) at its EXT_ZPASS_SEQ.
    // zpass_sum (any thread; the commit, nv2a_zpass_resolve): the counts of
    // draws [q0, q1), once the submission that copied them is done.
    uint64_t zpass_sum(uint32_t q0, uint32_t q1);
    // The two halves: that submission's serial (once it is submitted; 0: the
    // device is lost), and the counts once it is done.
    uint64_t zpass_serial(uint32_t q0, uint32_t q1);
    uint64_t zpass_counts(uint32_t q0, uint32_t q1) const;
private:
    void record_zpass_copies(VkCommandBuffer cmd, uint32_t draws);
    VkDeviceSize zq_ring_off = 0;
    const uint32_t* zq_ring = nullptr;
    uint32_t zq_rec_end = 0, zq_pub_end = 0;   // (render thread) copies recorded / submitted up to
    std::vector<VkBufferCopy> zq_copies;
    std::mutex zq_m;
    std::condition_variable zq_cv;
    std::deque<std::pair<uint32_t, uint64_t>> zq_pub;   // (zq_m) the draws up to `first` copied by serial `second`
    // range: the draws to record (nullptr: the GPU's count, up to MAX_DRAWS
    // slots); surface_load / surface_store: whether the raster passes begin
    // with the clear and load passes and end with the store (a later part
    // of a batch's draws continues on the render targets).
    void record_iteration(VkCommandBuffer cmd, uint32_t iteration, bool parse = true, bool raster_passes = true,
                          const DrawRange* range = nullptr, bool surface_load = true, bool surface_store = true);
    // The CPU-known batch about to be recorded: the pool entry it draws
    // into (surf_cur), whether its surfaces are resident there (its load is
    // then skipped), and from it on the entry's watch and key.
    bool surface_resident(const PfifoControlBlock* c);
    static bool batch_may_write_color(const PfifoControlBlock* c, const uint32_t* state, uint32_t draws, uint32_t cf);
    bool batch_color_untouched(const PfifoControlBlock* c, const uint32_t* state, uint32_t draws) const;
    // After a parse: a RAM write it listed (dirty[from..]) drops the entries
    // it overlaps; `own`: the list ends with the batch's own stores.
    void surface_resident_writes(const PfifoControlBlock* c, uint32_t from, bool own = true);
    // The batch's key and surface extent (colour, zeta RAM [lo, hi)).  A
    // batch that uses no zeta takes the key with zeta of the same surfaces
    // while that entry is valid: it leaves the zeta target untouched.
    void surface_key(const PfifoControlBlock* c, uint32_t key[Nv2aSurfacePool::KEY_DW], uint32_t lo[2], uint32_t hi[2]) const;
    // Whether no RAM write reached part `part` (-1: both) of entry x since
    // its page generations were taken.
    bool pool_pages_unchanged(const Nv2aSurfacePool::Entry& x, int part) const;
    // Nv2aTexCache::SurfaceSources::source: the valid part holding a
    // texture's RAM [lo, hi), on a format that rebuilds its RAM exactly.
    static VkDescriptorSet surface_source(void* user, uint32_t lo, uint32_t hi, uint32_t* j);
    // Nv2aTexCache::SurfaceSources::image: the entry (as a host slot) whose
    // colour target is exactly the texture: A8R8G8B8 on an A8R8G8B8 surface
    // of the texture's size, offset and pitch (swizzled: on a swizzled
    // surface of its log2 sizes, unbordered), no anti-aliasing, not the
    // batch's own target.
    static uint32_t surface_image(void* user, uint32_t fmt, uint32_t offset, uint32_t pitch, uint32_t rect);
    // A pool entry's targets (w x h), its set 2, made now; false: none.
    bool make_pool_entry(uint32_t w, uint32_t h);
    void bind_surface_set(VkCommandBuffer cmd);
    bool load_resident = false;   // record_iteration: skip the load pass
    uint32_t load_skip = 0;       // the load pass skips these parts (bit 0 colour, 1 zeta; surface_resident())
    // The batch leaves its colour surface as it is (batch_color_untouched()):
    // surface_resident() then neither needs nor loads the colour part.
    bool color_untouched = false;
    bool color_stale = false;     // surface_resident(): the target's colour not as RAM holds it (no chained store)
    // A CPU-known batch's store, postponed while the render's next batch may
    // continue on the same resident entry (state slots only): that batch then
    // takes the drawn rows over (rows_from_slot) and stores both; else the
    // store is recorded before anything else of that batch, or at a drain
    // or the render's end.  Only formats a load rebuilds
    // exactly (surface_color_exact): a postponed store writes what the two
    // would have.
    // The postponed store's own slot after the ring (state_slots; 0: none):
    // the postponing batch copies its surface records and drawn rows there,
    // so its ring slot is free at once.
    uint32_t save_slot = 0;
    uint32_t sets_count() const { return state_slots + (save_slot ? 1 : 0); }
    struct PendingStore { bool active = false; uint32_t slot = 0, entry = 0, rows = 0, zeta = 0, clip[4] = {}; };   // (zeta: the batch used it)
    PendingStore pend_store;
    uint32_t rows_from_slot = ~0u;   // record_iteration: a resident load's drawn rows from this slot, not empty
    static bool surface_color_exact(uint32_t fmt);
    // The store by rows of the batch in the slot whose set 0 is `set`.
    void record_store_rows(VkCommandBuffer cmd, VkDescriptorSet set, uint32_t rows);
    void record_pending_store(VkCommandBuffer cmd);
    void record_save(VkCommandBuffer cmd, const uint32_t* clip);   // clip: the store's rectangle, else the batch's (nullptr)
    // The pending store's entry left owned across renders (its RAM pages
    // guarded Executor::GPU_OWNED, its data only in the targets; owned_mt:
    // the same for other threads).  Written back when the store is
    // recorded: own_release then guards those pages with that serial.
    // own_take: the pending entry made owned at a deferred render end
    // (false: its pages cannot be guarded).  scanout_overlaps: entry k
    // holds RAM the next scanout reads (latch_display's ranges).
    bool owned = false;
    std::vector<uint8_t> own_bits;
    uint32_t own_lo = 0, own_hi = 0;   // own_bits' pages lie in [own_lo, own_hi)
    void own_mark();
    bool own_take();
    void own_release(uint64_t serial);
    void scanout_extent(uint32_t& fb_bytes, uint32_t& ov_bytes);
    bool scanout_overlaps(uint32_t k);
    bool wb_only = false;   // render(): no parse, the owned entry's write-back only (write_back_owned)
public:
    std::atomic<bool> owned_mt{false};
    // A write-back of the owned entry, asked for by another thread (the
    // lag model's GPU_OWNED hook): render() serves it at its next batch and
    // at its end; between renders the render thread calls write_back_owned.
    // wb_served(wb_user) follows each.
    std::atomic<bool> wb_wanted{false};
    void (*wb_served)(void* user) = nullptr;
    void* wb_user = nullptr;
    void write_back_owned();
private:
    // The vertex pre-transform pass for a CPU-known range's draws; returns
    // whether it ran (else the range draws with the full vertex shader).
    bool record_vxf(VkCommandBuffer cmd, const DrawRange& range);
    void write_back_dirty();
    void destroy_ram_buffer();
    uint32_t find_memory_type(uint32_t type_bits, VkMemoryPropertyFlags props);
};

} // namespace systems::xbox
