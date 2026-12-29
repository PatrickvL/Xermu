// ---------------------------------------------------------------------------
// nv2a_vxf.comp.glsl -- vertex pre-transform pass: one invocation per stream
// vertex of one draw, or per vertex of its index range (push constants: the
// draw slot, its header (nv2a_vxf.glsl), the vertex count, the range's
// first index; or the draw VXF_MERGED: all draws of nv2a_vxf_table.glsl's
// table from a workgroup word on), the transform of nv2a_xform.glsl, the
// record of nv2a_vxf.glsl.  Invocation 0 also writes the draw's header into
// the buffer for the draw vertex shader (NV2A_VXF variant).
// ---------------------------------------------------------------------------
#version 450
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_control_flow_attributes : require
#include "nv2a_common.glsl"
#include "nv2a_convert.glsl"
#include "nv2a_vxf_table.glsl"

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
    uint draw = pc_draw, header = pc_header, count = pc_count, index_base = pc_index_base;
    uint s = gl_GlobalInvocationID.x;
    if (draw == VXF_MERGED) {
        // One dispatch for several draws: this workgroup's draw and place
        // from the table, the draw's constants from its entry.
        uint w = gpu.data[VXF_TABLE_DW + VXF_WG_DW + pc_header + gl_WorkGroupID.x];
        draw = vxf_wg_draw(w);
        s = vxf_wg_first(w) + gl_LocalInvocationID.x;
        uint e = VXF_TABLE_DW + VXF_ENTRY_DW + draw * 4u;
        header = gpu.data[e];
        count = gpu.data[e + 1u];
        index_base = gpu.data[e + 2u];
    }
    if (s == 0u) vxf.data[draw] = header;
    if (s >= count) return;
    g_draw = draw;
    select_vstate(draw);
    g_fetch_by_index = (header & VXF_BY_INDEX) != 0u;
    uint v = g_fetch_by_index ? index_base + s : s;
    bool program = xf_program(draw);
    vec4 screen = transform_vertex(draw, v);
    float psize = point_size(program);
    specular_outputs(program);
    vxf_store(vxf_record(header, v), screen, psize);
}
