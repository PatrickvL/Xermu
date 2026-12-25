// ---------------------------------------------------------------------------
// nv2a_vxf_table.glsl -- the vertex pre-transform pass's dispatch table: one
// dispatch per pipeline runs all of a range's draws on it.  Per state slot,
// after the vertex arena's map (nv2a_common.glsl VXF_TABLE_DW), in dwords:
//   VXF_ENTRY_DW + d * 4   draw d's header, vertex count and index base
//                          (nv2a_vxf.comp.glsl's push constants of a
//                          dispatch of its own)
//   VXF_WG_DW + k          the dispatch's workgroup k: its draw, and its
//                          place among the draw's workgroups
// A draw keeps its workgroups of VXF_LANES invocations, one at least
// (invocation 0 writes its header).  Shared source: the pass and the
// renderer, which fills it (nv2a_vxf_table.hpp).  GLSL and C++: needs only
// `uint`.
// ---------------------------------------------------------------------------
#ifndef NV2A_VXF_TABLE_FN
#define NV2A_VXF_TABLE_FN
#endif

CONST uint VXF_LANES        = 64u;     // (nv2a_vxf.comp.glsl local_size_x)
CONST uint VXF_TABLE_DRAWS  = 1024u;   // (MAX_DRAWS)
CONST uint VXF_ENTRY_DW     = 0u;
CONST uint VXF_WG_DW        = VXF_TABLE_DRAWS * 4u;
CONST uint VXF_WG_MAX       = 16384u;  // workgroup words per batch
CONST uint VXF_TABLE_DWORDS = VXF_WG_DW + VXF_WG_MAX;
// The draw push constant of a dispatch through the table (its header
// constant: the first workgroup's word).
CONST uint VXF_MERGED       = 0xFFFFFFFFu;

NV2A_VXF_TABLE_FN uint vxf_workgroups(uint count) { return count != 0u ? (count + VXF_LANES - 1u) / VXF_LANES : 1u; }
NV2A_VXF_TABLE_FN uint vxf_wg_word(uint draw, uint k) { return draw + k * VXF_TABLE_DRAWS; }
NV2A_VXF_TABLE_FN uint vxf_wg_draw(uint w) { return w % VXF_TABLE_DRAWS; }
// The stream position (or index range position) of the workgroup's first invocation.
NV2A_VXF_TABLE_FN uint vxf_wg_first(uint w) { return w / VXF_TABLE_DRAWS * VXF_LANES; }
