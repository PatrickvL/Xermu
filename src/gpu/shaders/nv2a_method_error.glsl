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
//   - A register combiner input naming a register that does not exist there
//     (Emusyne hardware research, raddad772: px_c8; NSOURCE DATA_ERROR read
//     on a console).
//   - A texture offset only 64-byte aligned (XODK, MIT, results recorded
//     on a 1.6 console: "NV097_SET_TEXTURE_OFFSET \"invalid data\" for
//     0x...240 on a 1.6", src/graphics/gpu/memory.cpp), and a texture pitch
//     that is not a multiple of 8 bytes.  The pitch rule is the loosest
//     that fits both recorded results: XODK's "a 4-byte pitch is \"invalid
//     data\" on a 1.6" (src/engines/sdl3/render/sdl_render_nv2a.cpp), and
//     abaire's console goldens that render textures given pitches of 8, 16
//     and 32 bytes, swizzled and linear (nxdk_pgraph_tests
//     Texture_signed_component_tests: 16x16 DXT1 at 8, A1R5G5B5 at 32, Y8
//     at 16; Texture_border_color: 8x8 SZ_A8 and LU_A8 at 8).  XODK's
//     multiple of 64 refuses those; a console takes pitch 80 without an
//     error for a linear, a swizzled and a DXT1 format (the method alone, no
//     draw: nxdk_low_level_nv2a_tests PR #22, one console run).
//   - From that same run: SET_TEXTURE_PALETTE with the reserved bits 5:4
//     set (trapped method 0x1B20; NV_PGRAPH_TEXPALETTE0 keeps its value;
//     offsets aligned to 64, 128 or 256 bytes are taken), and
//     SET_SURFACE_PITCH with a colour or a zeta pitch that is not a multiple
//     of 64 (trapped method 0x020C: a linear surface's colour and zeta
//     pitch, a swizzled surface's colour pitch).  Whether the refused pitch
//     word is stored was not read back: refused as the others are.
//   - DRAW_ARRAYS with start index 0x10000 (the same PR, a later console
//     run: trapped method 0x1810, data 0x02010000, nothing drawn; starts 0
//     and 0xFFFD draw).  Taken as: a start above 0xFFFF is refused (only
//     0x10000 was run).
//   - CLEAR_SURFACE on a swizzled colour surface: not supported, the NV2A
//     raises an exception and does not clear (abaire, maintainer of
//     nxdk_pgraph_tests, on its PR #445).  Which NSOURCE bit it sets was
//     not reported: FORMAT_EXCEPTION is assumed, as for the blit's refused
//     surface format.  A zeta-only clear on a swizzled surface is untested
//     (cleared as before).
//   - A DRAW_ARRAYS whose general combiner stage sends its colour part's
//     blue to the alpha of the register its alpha part also writes:
//     STATE_INVALID (NSOURCE 800h) at the DRAW_ARRAYS, nothing drawn
//     (Emusyne hardware research, raddad772: px_c7 case 4, AB blue to alpha
//     into R0 with the alpha AB output R0).  The colour part's AB, CD and
//     sum all into one register raise nothing, nor do blue to alpha or the
//     alpha part alone.  The console draws the colour part's CD blue to
//     alpha into R1 with the alpha part's AB output R1 (nxdk_pgraph_tests
//     Combiner Independence, stage 1, after ColorAlphaIndependence left
//     that alpha output, as run in suite order): so only the same product
//     (AB with AB, CD with CD) counts.  Taken for every active stage and
//     CD as AB (only stage 0's AB was run); other draw methods (array
//     elements, immediate vertices) were not run (not checked).
//   - SET_WINDOW_CLIP_HORIZONTAL with XMIN above XMAX (20..10): one error
//     each, the rectangle keeps its old bounds (Emusyne hardware research,
//     raddad772: px_r20 set 3, types 0 and 1: "errors 2", the pixels of the
//     set before).  A reversed SET_WINDOW_CLIP_VERTICAL was not run (taken).
//     The NSOURCE was not logged: DATA_ERROR, as for the other values.
//   - CLEAR_SURFACE of some colour channels only (flags 70h, 10h, 80h) on
//     the 16-bit colour formats 1-3: nothing cleared, one error each (9 for
//     the three formats; Emusyne hardware research, raddad772:
//     px_r8_formats).  All four channels (F0h) clear; the 32-bit formats
//     take each mask.  The NSOURCE was not logged: FORMAT_EXCEPTION is
//     assumed, as for the swizzled clear.
//   - A draw that writes nothing with NV_PGRAPH_DEBUG_7 bit 11 set
//     (nxdk_low_level_nv2a_tests PR #22, PGRAPH Write Nothing Draw, one
//     console run): colour mask 0 with the depth and the stencil test off
//     raises LIMIT_COLOR | LIMIT_ZETA at an immediate-mode triangle's
//     SET_VERTEX4F W (trapped method 0x1524, data 1.0f), and PGRAPH then
//     never goes idle (Nv2aState::pgraph_hung).  Colour mask 0 with the
//     depth test on (depth writes off), or with the stencil test on
//     (stencil writes off), raises nothing.  Taken as: the word that
//     completes an immediate-mode vertex's position traps (every vertex
//     of that triangle is at 0x1524 with W 1.0f: which one traps was not
//     visible); array and index draws were not run (not checked).
// NSOURCE bits as nouveau names them (nvkm/engine/gr/regs.h,
// NV03_PGRAPH_NSOURCE_*; nv20.c's interrupt handler decodes them with
// nv04_gr_nsource).  DATA_ERROR for the refused value: envytools' hardware
// test raises it for every value a method refuses (hwtest/pgraph_mthd.cc,
// MthdTest::mutate: nv04_pgraph_blowup(&exp, 2), which also clears FIFO
// access), and xemu marks an invalid value so (pgraph.c,
// SET_ZMIN_MAX_CONTROL: "Should raise NV_PGRAPH_NSOURCE_DATA_ERROR_PENDING");
// px_c8 read the bit on a console.  FORMAT_EXCEPTION for the blit:
// pbkit's error screen (nxdk lib/pbkit/pbkit.c) names the exception so.
// ---------------------------------------------------------------------------
#ifndef NV2A_MERR_FN
#define NV2A_MERR_FN
#endif

NV2A_MERR_FN uint nv_nsource_notification()     { return 1u << 0; }
NV2A_MERR_FN uint nv_nsource_data_error()       { return 1u << 1; }
NV2A_MERR_FN uint nv_nsource_format_exception() { return 1u << 9; }
NV2A_MERR_FN uint nv_nsource_limit_color()      { return 1u << 4; }
NV2A_MERR_FN uint nv_nsource_limit_zeta()       { return 1u << 5; }
NV2A_MERR_FN uint nv_nsource_state_invalid()    { return 1u << 11; }

// Does Kelvin method `m` complete an immediate-mode vertex's position (the
// last word of a current-attribute method of attribute 0)?
NV2A_MERR_FN bool nv_vertex_word(uint m) {
    return m == NV097_SET_VERTEX3F + 8u || m == NV097_SET_VERTEX4F + 12u || m == NV097_SET_VERTEX4S + 4u ||
           m == NV097_SET_VERTEX_DATA2F_M + 4u || m == NV097_SET_VERTEX_DATA2S || m == NV097_SET_VERTEX_DATA4UB ||
           m == NV097_SET_VERTEX_DATA4S_M + 4u || m == NV097_SET_VERTEX_DATA4F_M + 12u;
}

// The NSOURCE such a vertex raises inside SET_BEGIN_END (0: none), from
// NV_PGRAPH_DEBUG_7 and the SET_COLOR_MASK, SET_DEPTH_TEST_ENABLE and
// SET_STENCIL_TEST_ENABLE values: a draw that writes nothing.
NV2A_MERR_FN uint nv_write_nothing_error(uint debug7, uint color_mask, uint depth_test, uint stencil_test) {
    uint writes = NV_PLACE(NV097_SET_COLOR_MASK_BLUE_WRITE_ENABLE) | NV_PLACE(NV097_SET_COLOR_MASK_GREEN_WRITE_ENABLE) |
                  NV_PLACE(NV097_SET_COLOR_MASK_RED_WRITE_ENABLE) | NV_PLACE(NV097_SET_COLOR_MASK_ALPHA_WRITE_ENABLE);
    return NV_TEST(debug7, NV_PGRAPH_DEBUG_7_WRITE_CHECK) && (color_mask & writes) == 0u && depth_test == 0u && stencil_test == 0u
               ? nv_nsource_limit_color() | nv_nsource_limit_zeta() : 0u;
}

// The NSOURCE a Kelvin SET_VERTEX_DATA_ARRAY_FORMAT value raises (0: none).
NV2A_MERR_FN uint nv_vertex_format_error(uint d) {
    return (d & 0xFFu) == 0x10u ? nv_nsource_data_error() : 0u;   // UB_D3D (0), size 1
}

// The NSOURCE a register combiner input word raises (0: none); the word
// is refused as a vertex format is (whether the console stores it was not
// settled: px_c8's pixels fit neither model fully).  Measured
// (px_c8): registers 6, 7, V1+R0 (0xE) and the EF product (0xF) in a
// general stage's A input (color and alpha ICW, the alpha bit either way);
// 6 and 7 in the final combiner's D; in its G 6, 7, 0xE and 0xF with the
// alpha bit, 6 alone without.  The other fields are taken to refuse as
// their measured neighbour (not measured): a general stage's B-D as A, the
// final combiner's A-C, E and F as D.
NV2A_MERR_FN uint nv_combiner_input_error(uint m, uint d) {
    bool general = (m & ~0x1Fu) == NV097_SET_COMBINER_ALPHA_ICW || (m & ~0x1Fu) == NV097_SET_COMBINER_COLOR_ICW;
    bool cw0 = m == NV097_SET_COMBINER_SPECULAR_FOG_CW0;
    if (!general && !cw0 && m != NV097_SET_COMBINER_SPECULAR_FOG_CW1) return 0u;
    for (uint f = 0u; f < 4u; f++) {   // the byte fields, from D (CW0) / the flags (CW1) up
        uint b = (d >> (f * 8u)) & 0xFFu;
        uint bad = general ? 0xC0C0u : cw0 ? 0x00C0u : f == 0u ? 0u :
                   f == 1u ? ((b & 0x10u) != 0u ? 0xC0C0u : 0x0040u) : 0x00C0u;
        if (((bad >> (b & 15u)) & 1u) != 0u) return nv_nsource_data_error();
    }
    return 0u;
}

// The NSOURCE a draw raises from a general combiner stage's output words
// (0: none): the colour part's AB (CD) blue to alpha and the alpha part's
// AB (CD) output into the same register.
NV2A_MERR_FN uint nv_combiner_output_error(uint cocw, uint aocw) {
    uint ab = NV_GET(cocw, NV097_SET_COMBINER_COLOR_OCW_AB_DST), cd = NV_GET(cocw, NV097_SET_COMBINER_COLOR_OCW_CD_DST);
    bool abx = NV_TEST(cocw, NV097_SET_COMBINER_COLOR_OCW_BLUETOALPHA_AB) && ab != 0u && ab == NV_GET(aocw, NV097_SET_COMBINER_COLOR_OCW_AB_DST);
    bool cdx = NV_TEST(cocw, NV097_SET_COMBINER_COLOR_OCW_BLUETOALPHA_CD) && cd != 0u && cd == NV_GET(aocw, NV097_SET_COMBINER_COLOR_OCW_CD_DST);
    return abx || cdx ? nv_nsource_state_invalid() : 0u;   // (register 0 discards)
}

// The NSOURCE a texture offset, pitch or palette raises (0: none): offsets
// 128-byte aligned, pitches multiples of 8 bytes, the palette's reserved
// bits clear.
NV2A_MERR_FN uint nv_alignment_error(uint m, uint d) {
    uint k = (m - NV097_SET_TEXTURE_OFFSET) & (NV097_TEXTURE_STRIDE - 1u);   // (a texture stage's method)
    uint bad = k == 0u ? d % 128u :
               k == NV097_SET_TEXTURE_CONTROL1 - NV097_SET_TEXTURE_OFFSET ? NV_GET(d, NV097_SET_TEXTURE_CONTROL1_IMAGE_PITCH) % 8u :
               k == NV097_SET_TEXTURE_PALETTE - NV097_SET_TEXTURE_OFFSET ? NV_GET(d, NV097_SET_TEXTURE_PALETTE_RESERVED) : 0u;
    return bad != 0u ? nv_nsource_data_error() : 0u;
}

// The NSOURCE a Kelvin method value raises (0: none): the methods of
// nv2a_method_code.glsl's MC_CHECKED, and SET_SURFACE_PITCH and
// SET_WINDOW_CLIP_HORIZONTAL (general path).
NV2A_MERR_FN uint nv_draw_arrays_error(uint d) {
    return NV_GET(d, NV097_DRAW_ARRAYS_START_INDEX) > 0xFFFFu ? nv_nsource_data_error() : 0u;
}
NV2A_MERR_FN uint nv_method_value_error(uint m, uint d) {
    if (m == NV097_DRAW_ARRAYS) return nv_draw_arrays_error(d);
    if (m - NV097_SET_WINDOW_CLIP_HORIZONTAL < NV097_SET_WINDOW_CLIP_VERTICAL - NV097_SET_WINDOW_CLIP_HORIZONTAL)
        return NV_GET(d, NV097_SET_WINDOW_CLIP_HORIZONTAL_XMIN) > NV_GET(d, NV097_SET_WINDOW_CLIP_HORIZONTAL_XMAX) ? nv_nsource_data_error() : 0u;
    if (m == NV097_SET_SURFACE_PITCH)
        return (NV_GET(d, NV097_SET_SURFACE_PITCH_COLOR) | NV_GET(d, NV097_SET_SURFACE_PITCH_ZETA)) % 64u != 0u ? nv_nsource_data_error() : 0u;
    return m - NV097_SET_VERTEX_DATA_ARRAY_FORMAT < 64u ? nv_vertex_format_error(d) :
           m - NV097_SET_TEXTURE_OFFSET < NV097_TEXTURE_STRIDE * NV097_TEXTURE_STAGES ? nv_alignment_error(m, d) :
           nv_combiner_input_error(m, d);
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

// The NSOURCE a CLEAR_SURFACE with flags `flags` raises on surface format
// `fmt` (NV097_SET_SURFACE_FORMAT) (0: none): a swizzled colour surface,
// and on a 16-bit colour format (1-3) a colour clear of some channels only.
NV2A_MERR_FN uint nv_clear_format_error(uint fmt, uint flags) {
    uint color = NV_GET(flags, NV097_CLEAR_SURFACE_COLOR), cf = NV_GET(fmt, NV097_SET_SURFACE_FORMAT_COLOR);
    bool partial16 = color != 0u && color != NV_FIELD_MASK(NV097_CLEAR_SURFACE_COLOR) &&
                     cf >= NV097_SET_SURFACE_FORMAT_COLOR_LE_X1R5G5B5_Z1R5G5B5 && cf <= NV097_SET_SURFACE_FORMAT_COLOR_LE_R5G6B5;
    return (NV_IS(fmt, NV097_SET_SURFACE_FORMAT_TYPE, SWIZZLE) && color != 0u) || partial16 ? nv_nsource_format_exception() : 0u;
}
