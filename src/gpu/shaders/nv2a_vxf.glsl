// ---------------------------------------------------------------------------
// nv2a_vxf.glsl -- the records of the vertex pre-transform pass: each stream
// vertex of a raster part's draws is transformed once (nv2a_vxf.comp.glsl)
// and the draw vertex shader's NV2A_VXF variant reads the results instead of
// running the transform per list vertex (and again for the triangle's other
// vertices, the provoking vertex, fill modes).  Shared with the C++ test
// (test_nv2a_xform).
//
// The includer provides the record buffer as vxf.data[] (dwords), and
// o_regs (nv2a_vsh.glsl).
//
// Buffer: [draw] = the draw's header (written by the pass), then the
// records.  Header: the record of the draw's stream vertex 0; or, with
// VXF_BY_INDEX, of its vertex index 0 (less that bit, modulo 2^31): an
// indexed draw whose indices repeat has one record per vertex of its index
// range, and stream vertex s reads the record of its index.  A record (VXF_RECORD_DWORDS): screen position, oD0, oD1, oB0,
// oB1 (after specular_outputs()), tex0..tex3, then (oFog.x, point size).
// ---------------------------------------------------------------------------

CONST uint VXF_HEADER_DWORDS = MAX_DRAWS;
CONST uint VXF_RECORD_DWORDS = 40u;

CONST uint VXF_BY_INDEX = 0x80000000u;
// The record of vertex v (a stream vertex, or a vertex index) under a header.
uint vxf_record(uint header, uint v) { return (header + v) & ~VXF_BY_INDEX; }

uint vxf_record_dw(uint rec) { return VXF_HEADER_DWORDS + rec * VXF_RECORD_DWORDS; }

vec4 vxf_get4(uint dw) {
    return vec4(uintBitsToFloat(vxf.data[dw]), uintBitsToFloat(vxf.data[dw + 1u]),
                uintBitsToFloat(vxf.data[dw + 2u]), uintBitsToFloat(vxf.data[dw + 3u]));
}

#ifdef NV2A_VXF_WRITE
void vxf_put4(uint dw, vec4 v) {
    vxf.data[dw] = floatBitsToUint(v.x);
    vxf.data[dw + 1u] = floatBitsToUint(v.y);
    vxf.data[dw + 2u] = floatBitsToUint(v.z);
    vxf.data[dw + 3u] = floatBitsToUint(v.w);
}

// Stores the transformed vertex (o_regs after specular_outputs()).
void vxf_store(uint rec, vec4 screen, float psize) {
    uint b = vxf_record_dw(rec);
    vxf_put4(b, screen);
    vxf_put4(b + 4u, o_regs[3]);
    vxf_put4(b + 8u, o_regs[4]);
    vxf_put4(b + 12u, o_regs[7]);
    vxf_put4(b + 16u, o_regs[8]);
    for (uint t = 0u; t < NV097_TEXTURE_STAGES; t++) vxf_put4(b + 20u + t * 4u, o_regs[9u + t]);
    vxf_put4(b + 36u, vec4(o_regs[5].x, psize, 0.0f, 0.0f));
}
#endif

// Loads a record into o_regs (the outputs the draw vertex shader reads);
// returns the screen position, the point size in psize.
vec4 vxf_load(uint rec, OUT(float) psize) {
    uint b = vxf_record_dw(rec);
    o_regs[3] = vxf_get4(b + 4u);
    o_regs[4] = vxf_get4(b + 8u);
    o_regs[7] = vxf_get4(b + 12u);
    o_regs[8] = vxf_get4(b + 16u);
    for (uint t = 0u; t < NV097_TEXTURE_STAGES; t++) o_regs[9u + t] = vxf_get4(b + 20u + t * 4u);
    vec4 e = vxf_get4(b + 36u);
    o_regs[5].x = e.x;
    psize = e.y;
    return vxf_get4(b);
}
