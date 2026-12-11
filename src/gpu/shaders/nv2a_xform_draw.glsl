// ---------------------------------------------------------------------------
// nv2a_xform_draw.glsl -- the vertex transform as the draws run it (the draw
// vertex shader, the vertex pre-transform pass nv2a_vxf.comp.glsl and
// test_nv2a_xform): constants from the draw's vertex state version, no
// constant writes, current attributes from the vertex state.
// ---------------------------------------------------------------------------

// ===================== Vertex program interpreter ==========================

uint g_draw;

vec4 vsh_const(uint i) {
    uint b = vconst_dword(g_vstate_consts, min(i, 191u));
    return vec4(uintBitsToFloat(gpu.data[b]), uintBitsToFloat(gpu.data[b + 1u]),
                uintBitsToFloat(gpu.data[b + 2u]), uintBitsToFloat(gpu.data[b + 3u]));
}
// A draw's vertex program cannot write constant memory (only a state
// shader, see LAUNCH_TRANSFORM_PROGRAM, can).
void vsh_const_write(uint i, vec4 v, uint mask) {}

// ===================== Vertex attribute decode =============================
// Attributes the draw has no array for take the current value of the
// draw's vertex state (the fetch itself: nv2a_fetch.glsl).

vec4 current_attribute(uint i) {
    uint b = g_vstate_regs + VSTATE_CUR_ATTR + i * 4u;
    return vec4(uintBitsToFloat(gpu.data[b]), uintBitsToFloat(gpu.data[b + 1u]),
                uintBitsToFloat(gpu.data[b + 2u]), uintBitsToFloat(gpu.data[b + 3u]));
}

#include "nv2a_vsh.glsl"
// The draws fetch their arrays from the vertex arena where the batch has
// them there (nv2a_fetch.glsl).
#define NV2A_VERTEX_ARENA
#include "nv2a_fetch.glsl"
#include "nv2a_xform.glsl"
