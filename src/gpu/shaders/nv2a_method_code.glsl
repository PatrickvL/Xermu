// ---------------------------------------------------------------------------
// nv2a_method_code.glsl — how the push buffer parser takes each Kelvin
// method: a code per method dword (NV_METHOD_CODE, a byte each, four to a
// word, the lowest method in the low byte; 2 KB), one per combination that
// occurs, ordered so that each of the parser's tests is one compare:
//   0..28                 a named current-attribute method, within its
//                         attribute's dwords: the code is its NAMED_ATTRIBUTE
//                         entry (general path);
//   MC_GENERAL            the general path (process_method(), kelvin_method(),
//                         ends_batch(), method_done());
//   MC_GENERAL_VERSIONED  the same, with a register whose change makes a new
//                         vertex state version (vstate_tracks());
//   MC_FAST and above     the fast path: the method only stores its register
//                         (versioned from MC_VERSIONED on), or extends the
//                         pending DRAW_ARRAYS range; MC_CHECKED[_VERSIONED]
//                         (vertex formats, combiner inputs, texture offsets and
//                         pitches) and MC_DEPTH_FUNC have
//                         their value checked first (a method error,
//                         nv2a_method_error.glsl; an invalid depth function
//                         is ignored).
// The fast path: most Kelvin methods of a frame only store their register
// (and mark the vertex state dirty when it changed), or extend the pending
// DRAW_ARRAYS range.  Going through process_method() and kelvin_method() cost
// such a method ~10 times what it needs on an Intel Xe: the serial walk is
// latency bound, and the general path is long branchy code with register
// spills.  (Gauntlet Dark Legacy in-game: ~1 M methods per 1000 steps, half
// of them plain register writes; INVALIDATE_VERTEX_CACHE_FILE, 0x1710, alone
// is one per draw.)
// Shared source: the parser (pushbuf_parse.glsl, GPU and CPU builds) and
// test_nv2a_method_code, which prints the table from its rules (--print) and
// checks it against them.
// ---------------------------------------------------------------------------

// The named current-attribute methods (SET_VERTEX3F .. SET_WEIGHT4F), by
// code: {method, attribute, kind (0 = float, 1 = two s16 per dword, 2 = 4
// unorm bytes, 3 = two s16 per dword normalized as S1), components}.  The components a method leaves out take (0, 0,
// 0, 1); completing attribute 0 emits an immediate-mode vertex
// (pushbuf_parse.glsl set_attribute_dword()).
CONST_ARRAY(uvec4, NAMED_ATTRIBUTE, 32)
    uvec4(NV097_SET_VERTEX3F, 0u, 0u, 3u), uvec4(NV097_SET_VERTEX4F, 0u, 0u, 4u), uvec4(NV097_SET_VERTEX4S, 0u, 1u, 4u),   // VERTEX
    uvec4(NV097_SET_NORMAL3F, 2u, 0u, 3u), uvec4(NV097_SET_NORMAL3S, 2u, 3u, 3u),                             // NORMAL
    uvec4(NV097_SET_DIFFUSE_COLOR4F, 3u, 0u, 4u), uvec4(NV097_SET_DIFFUSE_COLOR3F, 3u, 0u, 3u), uvec4(NV097_SET_DIFFUSE_COLOR4UB, 3u, 2u, 4u),   // DIFFUSE
    uvec4(NV097_SET_SPECULAR_COLOR4F, 4u, 0u, 4u), uvec4(NV097_SET_SPECULAR_COLOR3F, 4u, 0u, 3u), uvec4(NV097_SET_SPECULAR_COLOR4UB, 4u, 2u, 4u),   // SPECULAR
    uvec4(NV097_SET_TEXCOORD0_2F, 9u, 0u, 2u), uvec4(NV097_SET_TEXCOORD0_2S, 9u, 1u, 2u), uvec4(NV097_SET_TEXCOORD0_4F, 9u, 0u, 4u), uvec4(NV097_SET_TEXCOORD0_4S, 9u, 1u, 4u),
    uvec4(NV097_SET_TEXCOORD1_2F, 10u, 0u, 2u), uvec4(NV097_SET_TEXCOORD1_2S, 10u, 1u, 2u), uvec4(NV097_SET_TEXCOORD1_4F, 10u, 0u, 4u), uvec4(NV097_SET_TEXCOORD1_4S, 10u, 1u, 4u),
    uvec4(NV097_SET_TEXCOORD2_2F, 11u, 0u, 2u), uvec4(NV097_SET_TEXCOORD2_2S, 11u, 1u, 2u), uvec4(NV097_SET_TEXCOORD2_4F, 11u, 0u, 4u), uvec4(NV097_SET_TEXCOORD2_4S, 11u, 1u, 4u),
    uvec4(NV097_SET_TEXCOORD3_2F, 12u, 0u, 2u), uvec4(NV097_SET_TEXCOORD3_2S, 12u, 1u, 2u), uvec4(NV097_SET_TEXCOORD3_4F, 12u, 0u, 4u), uvec4(NV097_SET_TEXCOORD3_4S, 12u, 1u, 4u),
    uvec4(NV097_SET_FOG_COORD, 5u, 0u, 1u),                                                                          // FOG
    uvec4(NV097_SET_WEIGHT1F, 1u, 0u, 1u), uvec4(NV097_SET_WEIGHT2F, 1u, 0u, 2u), uvec4(NV097_SET_WEIGHT3F, 1u, 0u, 3u), uvec4(NV097_SET_WEIGHT4F, 1u, 0u, 4u) CONST_ARRAY_END;   // WEIGHT

CONST uint MC_ATTRS = 32u;   // codes 0..31: NAMED_ATTRIBUTE entries
CONST uint MC_GENERAL = 32u, MC_GENERAL_VERSIONED = 33u;
CONST uint MC_FAST = 34u, MC_PLAIN = 34u, MC_CHECKED = 35u, MC_DRAW_ARRAYS = 36u,
           MC_DEPTH_FUNC = 37u, MC_VERSIONED = 38u, MC_CHECKED_VERSIONED = 39u;

// The transform constant dword (row * 4 + component) a fixed-function state
// method also writes, plus one; 0 for none.  Measured on a console (Emusyne
// hardware research, raddad772: xf_context): the composite matrix c0-c3, the
// projection c4-c7, model view n c8+8n, its inverse c12+8n, light n's local
// position c40+n (its z also goes to w: xf_light_w()) and spot direction
// c48+n, the eye position c56, the fog plane c57, the viewport scale c58 and
// offset c59, texture stage n's texgen planes c64+8n and texture matrix
// c68+8n; the rows of xemu's NV_IGRAPH_XF_XFCTX_* (nv2a_regs.h).  Back
// lights, materials, scene ambient, fog, specular and point parameters and
// the eye direction write none.
uint xf_row_dword(uint m) {
    uint k = (m >> 2) & 15u, row;
    if (m >= NV097_SET_PROJECTION_MATRIX && m < NV097_TEX(NV097_SET_TEXGEN_PLANE_S, NV097_TEXTURE_STAGES)) {   // 16-dword blocks: matrices, texgen planes
        uint i = (m - NV097_SET_PROJECTION_MATRIX) >> 6;
        if (i == 14u || i == 15u) return 0u;
        row = i == 0u ? 4u : i <= 4u ? 8u * i : i <= 8u ? 8u * i - 28u : i == 9u ? 0u : i <= 13u ? 8u * i - 12u : 8u * i - 64u;
        return row * 4u + k + 1u;
    }
    if (m >= NV097_SET_LIGHT && m < NV097_LIGHT_N(NV097_SET_LIGHT, NV097_LIGHTS)) {
        uint n = (m - NV097_SET_LIGHT) >> 7, w = (m >> 2) & 31u;
        if (w >= 19u && w <= 22u) return (48u + n) * 4u + w - 19u + 1u;   // SPOT_DIRECTION
        if (w >= 23u && w <= 25u) return (40u + n) * 4u + w - 23u + 1u;   // LOCAL_POSITION
        return 0u;
    }
    k &= 3u;
    row = (m & ~15u) == NV097_SET_EYE_POSITION ? 56u : (m & ~15u) == NV097_SET_FOG_PLANE ? 57u :
          (m & ~15u) == NV097_SET_VIEWPORT_SCALE ? 58u : (m & ~15u) == NV097_SET_VIEWPORT_OFFSET ? 59u : 0u;
    return row != 0u ? row * 4u + k + 1u : 0u;
}
// Light n's LOCAL_POSITION z, which also writes the row's w.
bool xf_light_w(uint m) { return m >= NV097_SET_LIGHT && m < NV097_LIGHT_N(NV097_SET_LIGHT, NV097_LIGHTS) && ((m >> 2) & 31u) == 25u; }

// Generated: test_nv2a_method_code --print.
CONST_ARRAY(uint, NV_METHOD_CODE, 512)
    0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, // 0x0000
    0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, // 0x0080
    0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, // 0x0100
    0x22222220u, 0x22202022u, 0x22222022u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, // 0x0180
    0x20202020u, 0x22222020u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x23232323u, 0x23232323u, // 0x0200
    0x27272626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, // 0x0280
    0x22222222u, 0x26262626u, 0x22262626u, 0x22262626u, 0x22222222u, 0x22222522u, 0x22222222u, 0x26222222u, // 0x0300
    0x26262626u, 0x22262626u, 0x26262622u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, // 0x0380
    0x26262626u, 0x26262626u, 0x26262626u, 0x21262626u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, // 0x0400
    0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, // 0x0480
    0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, // 0x0500
    0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, // 0x0580
    0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, // 0x0600
    0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, // 0x0680
    0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, // 0x0700
    0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, // 0x0780
    0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, // 0x0800
    0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, // 0x0880
    0x21212121u, 0x21212121u, 0x21212121u, 0x21212121u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, // 0x0900
    0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x21212121u, 0x26262626u, 0x26262626u, // 0x0980
    0x26262626u, 0x26262626u, 0x21212121u, 0x26262626u, 0x26262626u, 0x21212121u, 0x26262626u, 0x26262626u, // 0x0A00
    0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x27272727u, 0x27272727u, 0x26262626u, 0x21212121u, // 0x0A80
    0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, // 0x0B00
    0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, // 0x0B80
    0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, // 0x0C00
    0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, // 0x0C80
    0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, // 0x0D00
    0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, // 0x0D80
    0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, // 0x0E00
    0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, // 0x0E80
    0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, // 0x0F00
    0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, // 0x0F80
    0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x21262626u, 0x21212121u, 0x26262121u, 0x26262626u, // 0x1000
    0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x21262626u, 0x21212121u, 0x26262121u, 0x26262626u, // 0x1080
    0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x21262626u, 0x21212121u, 0x26262121u, 0x26262626u, // 0x1100
    0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x21262626u, 0x21212121u, 0x26262121u, 0x26262626u, // 0x1180
    0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x21262626u, 0x21212121u, 0x26262121u, 0x26262626u, // 0x1200
    0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x21262626u, 0x21212121u, 0x26262121u, 0x26262626u, // 0x1280
    0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x21262626u, 0x21212121u, 0x26262121u, 0x26262626u, // 0x1300
    0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x21262626u, 0x21212121u, 0x26262121u, 0x26262626u, // 0x1380
    0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x26222222u, // 0x1400
    0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, 0x26262626u, // 0x1480
    0x20000000u, 0x01012020u, 0x02020101u, 0x20030303u, 0x20200404u, 0x05050505u, 0x07060606u, 0x08080808u, // 0x1500
    0x0A090909u, 0x200C0B0Bu, 0x0D0D0D0Du, 0x0F0F0E0Eu, 0x11112010u, 0x12121111u, 0x20141313u, 0x15151515u, // 0x1580
    0x17171616u, 0x20202018u, 0x19191919u, 0x20201A1Au, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, // 0x1600
    0x20202020u, 0x1C1B2020u, 0x22221D1Du, 0x221E1E1Eu, 0x1F1F1F1Fu, 0x22222222u, 0x22222222u, 0x22222222u, // 0x1680
    0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x23232323u, 0x23232323u, // 0x1700
    0x23232323u, 0x23232323u, 0x26262626u, 0x26262626u, 0x22202226u, 0x22222220u, 0x22222222u, 0x20222222u, // 0x1780
    0x20202020u, 0x20202024u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, // 0x1800
    0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, // 0x1880
    0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, // 0x1900
    0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, // 0x1980
    0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, // 0x1A00
    0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u, // 0x1A80
    0x22222223u, 0x22222223u, 0x22222622u, 0x22222222u, 0x22222223u, 0x22222223u, 0x22222622u, 0x22222222u, // 0x1B00
    0x22222223u, 0x22222223u, 0x22222622u, 0x22222222u, 0x22222223u, 0x22222223u, 0x22222622u, 0x22222222u, // 0x1B80
    0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, // 0x1C00
    0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, // 0x1C80
    0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x20222222u, 0x26262220u, // 0x1D00
    0x22222222u, 0x22222022u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x20202020u, 0x20202020u, // 0x1D80
    0x20202020u, 0x20202020u, 0x26262626u, 0x26262626u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, // 0x1E00
    0x22222222u, 0x20222220u, 0x22222022u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, // 0x1E80
    0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, // 0x1F00
    0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u  // 0x1F80
CONST_ARRAY_END;
