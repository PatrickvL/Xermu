// ---------------------------------------------------------------------------
// nv2a_vxf.comp.glsl -- vertex pre-transform pass: one invocation per stream
// vertex of one draw, or per vertex of its index range (push constants: the
// draw slot, its header (nv2a_vxf.glsl), the vertex count, the range's
// first index), the transform of nv2a_xform.glsl, the record of
// nv2a_vxf.glsl.  Invocation 0 also writes the draw's header into the
// buffer for the draw vertex shader (NV2A_VXF variant).
// ---------------------------------------------------------------------------
#version 450
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_control_flow_attributes : require
#include "nv2a_common.glsl"

layout(local_size_x = 64) in;

layout(push_constant) uniform PushConstants {
    uint pc_draw;
    uint pc_header;
    uint pc_count;
    uint pc_index_base;
};

layout(set = 0, binding = 5) buffer VxfBuffer { uint data[]; } vxf;

#ifdef VXF_SPEC_SLOTS   // (one vertex program's pass: nv2a_vxf_spec.glsl)
void run_program_spec();
#define XF_RUN_PROGRAM(start) run_program_spec()
#endif
#include "nv2a_xform_draw.glsl"
#ifdef VXF_SPEC_SLOTS
#include "nv2a_vxf_spec.glsl"
#endif
#define NV2A_VXF_WRITE
#include "nv2a_vxf.glsl"

void main() {
    xf_setup();
    uint s = gl_GlobalInvocationID.x;
    if (s == 0u) vxf.data[pc_draw] = pc_header;
    if (s >= pc_count) return;
    uint draw = pc_draw;
    g_draw = draw;
    select_vstate(draw);
    g_fetch_by_index = (pc_header & VXF_BY_INDEX) != 0u;
    uint v = g_fetch_by_index ? pc_index_base + s : s;
    bool program = xf_program(draw);
    vec4 screen = transform_vertex(draw, v);
    float psize = point_size(program);
    specular_outputs(program);
    vxf_store(vxf_record(pc_header, v), screen, psize);
}
