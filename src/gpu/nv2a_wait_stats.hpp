// Why the NV2A renderer submits and waits (counters only, the render-thread
// design's S0 counters): every queue submission by what it carries, every
// batch the parser ends by why it ended there, and every wait for the GPU
// by the CPU-side reason it is needed.  A wait is counted only when the
// submission waited for was not done yet when the wait started (as
// Nv2aVkRenderer::s0_fence_waits).  Nothing reads them back to decide
// anything.  Printed with the capture tool's S0 summary (nv2a_s0_stats.hpp).
#pragma once

#include <cstdint>

namespace systems::inline microsoft::xbox {

// What made render() wait for the GPU.
enum Nv2aWaitCause : uint32_t {
    NW_CMD_SLOT,       // a submission slot's command buffer and fence reused (SUBMIT_SLOTS ring)
    NW_STATE_SLOT,     // a state slot reused while its last batch was queued
    NW_BATCH_END,      // a batch's last raster part waits for the batch (one state slot, copy mode)
    NW_GPU_PARSE,      // the GPU parser's result read by the CPU (draw count, status, GET)
    NW_AUTO_MEASURE,   // Auto's measurement of the GPU parser (whole submissions)
    NW_HZ_RAM_WRITE,   // the CPU parser writes RAM queued work reads or writes
    NW_HZ_RAM_READ,    // the CPU parser reads RAM queued work writes
    NW_TEX_HASH,       // the texture cache hashes RAM queued work writes
    NW_TEX_IMAGES,     // the texture cache changes host images queued work samples
    NW_ZPASS,          // the next parse reads the occlusion count queued draws count
    NW_RENDER_END,     // render() returns: all work done (the guest sees RAM and registers)
    NW_RT_INIT,        // the render target's one-time layout set-up
    NW_N
};

inline const char* nv2a_wait_cause_name(uint32_t c) {
    static const char* const n[NW_N] = {"cmd-slot", "state-slot", "batch-end", "gpu-parse", "auto-measure",
                                        "hz-ram-write", "hz-ram-read", "tex-hash", "tex-images", "zpass",
                                        "render-end", "rt-init"};
    return c < NW_N ? n[c] : "?";
}

// What a queue submission carries.
enum Nv2aSubmitKind : uint32_t {
    NS_RT_INIT,        // the render target's set-up
    NS_RASTER_PART,    // a raster part of a batch that is not its last (submit_target_ns chunks)
    NS_BATCH_LAST,     // a batch's last raster part (with the next GPU parse when pipelined)
    NS_GPU_PARSE,      // a GPU parse with no raster part before it
    NS_GPU_BATCHED,    // the GPU parser's batched iterations (XERMU_VK_PIPELINED_RASTER=0)
    NS_N
};

inline const char* nv2a_submit_kind_name(uint32_t k) {
    static const char* const n[NS_N] = {"rt-init", "raster-part", "batch-last", "gpu-parse", "gpu-batched"};
    return k < NS_N ? n[k] : "?";
}

// Why a parser dispatch (a batch) ended.  1-4 from its status; 5-16 the
// method that ends the batch (pushbuf_parse.glsl batch_end_reason, the
// CTL_S0_BATCH_END codes); 0 neither (loop budget, MAX_ITERATIONS).
enum Nv2aBatchEnd : uint32_t {
    NB_OTHER, NB_IDLE, NB_TRAP, NB_FLIP_STALL, NB_DMA_FAULT,
    NB_2D, NB_CLEAR_SLOTS, NB_VERTEX_ARRAY, NB_SURFACE, NB_CLEAR, NB_REPORT, NB_PROGRAM, NB_VSTATE,
    NB_CARRY, NB_SAMPLES, NB_LIMITS, NB_PROGRAM_SAME,
    NB_N
};

inline const char* nv2a_batch_end_name(uint32_t b) {
    static const char* const n[NB_N] = {"other", "idle", "trap", "flip-stall", "dma-fault", "2d-op",
                                        "clear-slots", "vertex-array", "surface", "clear-after-draws",
                                        "report", "program-upload", "vstate-full", "carry-read",
                                        "samples-surface", "limits", "program-same"};
    return b < NB_N ? n[b] : "?";
}

// A dispatch's end from its control block: `status` (CTL_STATUS) and
// `code` (CTL_S0_BATCH_END).  (Parsed with nothing to draw counts too.)
inline uint32_t nv2a_batch_end_of(uint32_t status, uint32_t code) {
    switch (status) {
    case 0: return NB_IDLE;
    case 2: return NB_TRAP;
    case 3: return NB_FLIP_STALL;
    case 4: return NB_DMA_FAULT;
    default: return code >= NB_2D && code < NB_N ? code : NB_OTHER;
    }
}

} // namespace systems::xbox
