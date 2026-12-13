// ---------------------------------------------------------------------------
// nv2a_method_error.glsl — PGRAPH method errors: a method value the hardware
// refuses raises the PGRAPH ERROR interrupt instead of executing, and PGRAPH
// waits as at a software method trap.  Shared source: the parser
// (pushbuf_parse.glsl, GPU and CPU builds) and the stop-point scanner
// (nv2a_fetch.hpp).  GLSL and C++: needs only `uint`.
//
// Only what hardware showed (nxdk_pgraph_tests):
//   - SET_VERTEX_DATA_ARRAY_FORMAT with type UB_D3D and size 1 (PR #410:
//     trapped method 0x176C, data 0x10; NV_PGRAPH_FIFO access disabled).
//     Sizes 2 and 3 were not run (the test halted at size 1).
//   - An NV09F image blit launched (SIZE) with an operation that NV062
//     surface format does not support: a "format exception" reported at
//     NV09F_SIZE (PR #421; the combinations: PR #424, image_blit_tests.cpp
//     kUnsupportedCombinations).
// NSOURCE bits as nouveau names them (nvkm/engine/gr/regs.h,
// NV03_PGRAPH_NSOURCE_*; nv20.c's interrupt handler decodes them with
// nv04_gr_nsource).  DATA_ERROR for the refused value: envytools' hardware
// test raises it for every value a method refuses (hwtest/pgraph_mthd.cc,
// MthdTest::mutate: nv04_pgraph_blowup(&exp, 2), which also clears FIFO
// access), and xemu marks an invalid value so (pgraph.c,
// SET_ZMIN_MAX_CONTROL: "Should raise NV_PGRAPH_NSOURCE_DATA_ERROR_PENDING");
// the bit itself was not read on an NV2A.  FORMAT_EXCEPTION for the blit:
// pbkit's error screen (nxdk lib/pbkit/pbkit.c) names the exception so.
// ---------------------------------------------------------------------------
#ifndef NV2A_MERR_FN
#define NV2A_MERR_FN
#endif

NV2A_MERR_FN uint nv_nsource_notification()     { return 1u << 0; }
NV2A_MERR_FN uint nv_nsource_data_error()       { return 1u << 1; }
NV2A_MERR_FN uint nv_nsource_format_exception() { return 1u << 9; }

// The NSOURCE a Kelvin SET_VERTEX_DATA_ARRAY_FORMAT value raises (0: none).
NV2A_MERR_FN uint nv_vertex_format_error(uint d) {
    return (d & 0xFFu) == 0x10u ? nv_nsource_data_error() : 0u;   // UB_D3D (0), size 1
}

// The NSOURCE an NV09F SIZE (the blit's launch) raises with operation `op`
// (NV09F SET_OPERATION) on NV062 colour format `fmt` (0: none).
// BLEND_AND (2) and BLEND_AND_PREMULT (5) refuse Y8 (1), Y16 (5),
// X1A7R8G8B8 (8, 9), A8R8G8B8 (0xA) and Y32 (0xB); SRCCOPY_PREMULT (4)
// refuses Y8, Y16 and Y32.
NV2A_MERR_FN uint nv_blit_format_error(uint op, uint fmt) {
    uint refused = (op == 2u || op == 5u) ? 0xF22u : op == 4u ? 0x822u : 0u;
    return fmt < 32u && ((refused >> fmt) & 1u) != 0u ? nv_nsource_format_exception() : 0u;
}
