// ---------------------------------------------------------------------------
// nv2a_vxf.comp.glsl -- vertex pre-transform pass: one invocation per stream
// vertex of one draw (push constants: the draw slot, its first record, its
// stream vertex count), the transform of nv2a_xform.glsl, the record of
// nv2a_vxf.glsl.  Invocation 0 also writes the draw's first record into the
// buffer's header for the draw vertex shader (NV2A_VXF variant).
// ---------------------------------------------------------------------------
#version 450
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_control_flow_attributes : require
#include "nv2a_common.glsl"

layout(local_size_x = 64) in;

layout(push_constant) uniform PushConstants {
    uint pc_draw;
    uint pc_first_record;
    uint pc_count;
    uint pc_unused;
};

layout(set = 0, binding = 5) buffer VxfBuffer { uint data[]; } vxf;

#include "nv2a_xform_draw.glsl"
#define NV2A_VXF_WRITE
#include "nv2a_vxf.glsl"

void main() {
    uint s = gl_GlobalInvocationID.x;
    if (s == 0u) vxf.data[pc_draw] = pc_first_record;
    if (s >= pc_count) return;
    uint draw = pc_draw;
    g_draw = draw;
    select_vstate(draw);
    bool program = (dext(draw, EXT_TRANSFORM_MODE) & 3u) == 2u;
    vec4 screen = transform_vertex(draw, s);
    float psize = point_size(program);
    specular_outputs(program);
    vxf_store(pc_first_record + s, screen, psize);
}
