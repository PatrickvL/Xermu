#pragma once
// ---------------------------------------------------------------------------
// pgraph.hpp — NV2A PGRAPH state shadow.
//
// Captures 3D pipeline state from NV097 (Kelvin) method calls dispatched
// by the PFIFO DMA pusher.  This is the CPU-side state mirror that will
// eventually feed the Vulkan rendering backend.
// ---------------------------------------------------------------------------

#include <cstdint>
#include <cstring>
#include "gpu/shaders/nv2a_regs.h"

namespace systems::inline microsoft::xbox {

// NV097 (Kelvin) method offsets and fields: gpu/shaders/nv2a_regs.h.

// ============================= PGRAPH State ================================

struct PgraphState {
    // --- Flat register file ---
    // Indexed by method/4.  Covers the NV097 method space (0x0000..0x1FFF).
    // Some slots hold integer data, others hold IEEE 754 floats (e.g. viewport).
    static constexpr uint32_t METHOD_SPACE = 0x2000;          // 8 KB method range
    static constexpr uint32_t REG_COUNT    = METHOD_SPACE / 4; // 2048 uint32_t slots
    uint32_t regs[REG_COUNT] = {};

    // Typed access helpers.
    uint32_t& reg(uint32_t method)       { return regs[method / 4]; }
    uint32_t  reg(uint32_t method) const { return regs[method / 4]; }

    float reg_float(uint32_t method) const {
        float f; memcpy(&f, &regs[method / 4], 4); return f;
    }
    void set_reg_float(uint32_t method, float f) {
        memcpy(&regs[method / 4], &f, 4);
    }

    // --- Vertex shader program (streaming upload, not direct registers) ---
    uint32_t vs_program_load  = 0;  // current load slot
    uint32_t vs_program[136 * 4] = {};  // 136 instruction slots × 4 dwords
    uint32_t vs_program_write_pos = 0;

    // --- Vertex shader constants (192 × 4 floats = 768 floats) ---
    uint32_t vs_const_load = 0;  // current load index
    float    vs_constants[192][4] = {};
    uint32_t vs_const_write_pos = 0;

    // --- Stats ---
    uint32_t draw_count = 0;  // number of SET_BEGIN_END transitions from 0→nonzero
    uint32_t clear_count = 0;
    uint32_t total_methods = 0;
    uint32_t clear_color_count = 0;  // clears that include color buffer
    uint32_t clear_depth_count = 0;  // clears that include depth buffer

    // --- Surface decode helpers ---
    // SET_SURFACE_FORMAT encoding:
    //   bits [3:0]   = color format (1=X1R5G5B5, 3=R5G6B5, 5=X8R8G8B8, 8=A8R8G8B8)
    //   bits [7:4]   = zeta format (1=Z16, 2=Z24S8)
    //   bits [11:8]  = type (1=pitch, 2=swizzle)
    //   bits [15:12] = anti-alias mode
    //   bits [19:16] = width log2  (swizzle mode)
    //   bits [23:20] = height log2 (swizzle mode)

    uint32_t surface_color_format() const { return NV_GET(reg(NV097_SET_SURFACE_FORMAT), NV097_SET_SURFACE_FORMAT_COLOR); }
    uint32_t surface_zeta_format()  const { return NV_GET(reg(NV097_SET_SURFACE_FORMAT), NV097_SET_SURFACE_FORMAT_ZETA); }
    uint32_t surface_type()         const { return NV_GET(reg(NV097_SET_SURFACE_FORMAT), NV097_SET_SURFACE_FORMAT_TYPE); }
    uint32_t surface_aa_mode()      const { return NV_GET(reg(NV097_SET_SURFACE_FORMAT), NV097_SET_SURFACE_FORMAT_ANTI_ALIASING); }
    uint32_t surface_width_log2()   const { return NV_GET(reg(NV097_SET_SURFACE_FORMAT), NV097_SET_SURFACE_FORMAT_WIDTH) & 0xF; }
    uint32_t surface_height_log2()  const { return (reg(NV097_SET_SURFACE_FORMAT) >> 20) & 0xF; }
    uint32_t surface_color_pitch()  const { return NV_GET(reg(NV097_SET_SURFACE_PITCH), NV097_SET_SURFACE_PITCH_COLOR); }
    uint32_t surface_zeta_pitch()   const { return NV_GET(reg(NV097_SET_SURFACE_PITCH), NV097_SET_SURFACE_PITCH_ZETA); }
    uint32_t surface_clip_x()       const { return NV_GET(reg(NV097_SET_SURFACE_CLIP_HORIZONTAL), NV097_SET_SURFACE_CLIP_HORIZONTAL_X); }
    uint32_t surface_clip_width()   const { return NV_GET(reg(NV097_SET_SURFACE_CLIP_HORIZONTAL), NV097_SET_SURFACE_CLIP_HORIZONTAL_WIDTH); }
    uint32_t surface_clip_y()       const { return NV_GET(reg(NV097_SET_SURFACE_CLIP_VERTICAL), NV097_SET_SURFACE_CLIP_VERTICAL_Y); }
    uint32_t surface_clip_height()  const { return NV_GET(reg(NV097_SET_SURFACE_CLIP_VERTICAL), NV097_SET_SURFACE_CLIP_VERTICAL_HEIGHT); }

    // Process a single GPU method call.
    void handle_method(uint32_t subchannel, uint32_t method, uint32_t data) {
        (void)subchannel;
        total_methods++;

        // --- Methods that need special handling ---
        switch (method) {
        case NV097_SET_BEGIN_END:
            if (reg(NV097_SET_BEGIN_END) == 0 && data != 0)
                draw_count++;
            reg(method) = data;
            return;

        case NV097_CLEAR_SURFACE:
            reg(method) = data;
            clear_count++;
            if (NV_TEST(data, NV097_CLEAR_SURFACE_COLOR)) clear_color_count++;
            if (NV_TEST(data, NV097_CLEAR_SURFACE_ZETA)) clear_depth_count++;
            return;

        case NV097_SET_TRANSFORM_PROGRAM_LOAD:
            vs_program_load = data;
            vs_program_write_pos = data * 4;
            reg(method) = data;
            return;

        case NV097_SET_TRANSFORM_CONSTANT_LOAD:
            vs_const_load = data;
            vs_const_write_pos = data * 4;
            reg(method) = data;
            return;

        default:
            break;
        }

        // --- Vertex shader program upload (streaming) ---
        if (method >= NV097_SET_TRANSFORM_PROGRAM_START &&
            method <  NV097_SET_TRANSFORM_PROGRAM_START + 136 * 4 * 4) {
            uint32_t idx = vs_program_write_pos;
            if (idx < 136 * 4)
                vs_program[idx] = data;
            vs_program_write_pos++;
            return;
        }

        // --- Vertex shader constant upload (streaming, float data) ---
        if (method >= NV097_SET_TRANSFORM_CONSTANT &&
            method <  NV097_SET_TRANSFORM_CONSTANT + 192 * 4 * 4) {
            uint32_t idx = vs_const_write_pos;
            if (idx < 192 * 4) {
                float fval;
                memcpy(&fval, &data, 4);
                vs_constants[idx / 4][idx % 4] = fval;
            }
            vs_const_write_pos++;
            return;
        }

        // --- Default: store data directly into the register file ---
        if (method / 4 < REG_COUNT)
            regs[method / 4] = data;
    }
};

// Static method handler function for use with Nv2aState::method_handler.
static void pgraph_method_handler(void* user, uint32_t subchannel,
                                   uint32_t method, uint32_t data) {
    auto* pg = static_cast<PgraphState*>(user);
    pg->handle_method(subchannel, method, data);
}

} // namespace systems::xbox
