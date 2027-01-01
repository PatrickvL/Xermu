// ---------------------------------------------------------------------------
// nv2a_tex_key.glsl — a texture stage's class, for the draw fragment
// shader's specialisation (Nv2aFsKey: specialization constants 17-20, one
// word per stage).  The classes say which parts of the sample path a draw
// can reach; the shader compiles out the rest (nv2a_texel.glsl, TK_HAS_*).
// 0 in a field is generic: everything compiled in.  One source: the shader
// (the field layout) and, as C++, the key builder (nv_tex_stage_key(), from
// the draw's state snapshot words; nv2a_fs_key_tex.hpp).  Uses
// nv2a_texdecode.glsl's format sets.
//
// The word:
//   [2:0]  mode class: 0 generic, 1 no sample (mode PASS_THROUGH or
//          CLIP_PLANE), 2 2D / 3D projective of a 2D / 3D texture, 3 cube
//          map (mode CUBE_MAP, or PROJECT2D of a cube map texture), 4 mode
//          NONE (the stage's result is (0, 0, 0, 1)), 5 a 2D / 3D / cube
//          mode with the texture disabled (the result is 0).  Classes 2 and
//          3 always sample (an enabled texture in mode 1, 2 or 3).
//   [6:3]  format class: 0 generic, 1 the colour bytes (raw texel words
//          through nv_texel_bytes()), 2 the 16-bit pairs (Y16, YB16YA16),
//          3 DXT, 4 P8, 5 YUV 4:2:2, 6 depth, 7 none (the stage samples no
//          texture).  2 and 4 also use 1's path.
//   [8:7]  filter class: 0 generic, 1 point (one texel, one level),
//          2 one level of at most 4 texels, 3 two levels of at most 4 texels.
//          Convolution and 3D-filtered textures are generic only.
//   [9]    the stage's texture from a host image through the device's
//          sampler (nv_tex_host_ok(); set only when its texture has one).
//   [10]   colour key in use (CONTROL0 [1:0] != 0).
//   [11]   signed channels (SET_TEXTURE_FILTER [31:28] != 0).
//   [12]   filter classes 2 and 3: MAG and MIN both filter linearly (the
//          stage point-samples at no LOD).
//   [13]   anisotropic filtering (CONTROL0 [5:4] != 0): several taps per
//          level.
//   [14]   the generic filter class is the 2D convolution at every LOD
//          (MAG CONVOLUTION_2D_LOD0 with MIN the same, or a linear format,
//          which filters with MAG only; not a 3D texture): level 0 through
//          the kernel, none of the other filters' paths.
//   [15]   with [14]: the kernel is GAUSSIAN_3 (else QUINCUNX).
//   [16]   a linear format: the texture's sizes need not be powers of two
//          (every other format's are; a host image stage without the bit
//          has no path for such sizes).
//   [17]   CONTROL0 ALPHA_KILL on a stage that tests its texel's alpha: a
//          stage without the bit whose result nothing reads samples nothing.
//   Mode class 0 only (a word of class 0 that has them; 0 = from the state):
//   [22:18] the stage's SET_SHADER_STAGE_PROGRAM mode (6 and up).
//   [24:23] stages 2 and 3: the stage SET_SHADER_OTHER_STAGE_INPUT names
//          (as texture_stage() reads it: at most the stage before).
//   [28:25] stages 1-3: the stage's SET_DOT_RGBMAPPING field.
//   [29]   the mode samples a 2D texture (not a cube map) at (s, t) it
//          computes: BUMPENVMAP(_LUM), DOT_ST, DEPENDENT_AR / _GB.
//   [30]   a 3D texture (filter class 0) whose MAG and MIN filters are
//          point or linear, no convolution: a host image stage may sample
//          it (nv_tex_host_ok(), its 3D image).
//   [31]   a host image stage (bit 9) with U or V in border mode (4):
//          its taps outside the level read the border colour.
// A stage of format class 0 counts as having bits 10, 11 and 13.
// ---------------------------------------------------------------------------

CONST uint TK_MODE_GENERIC = 0u;
CONST uint TK_MODE_OFF     = 1u;
CONST uint TK_MODE_PROJ    = 2u;
CONST uint TK_MODE_CUBE    = 3u;
CONST uint TK_MODE_NONE    = 4u;
CONST uint TK_MODE_DISABLED = 5u;
CONST uint TK_FMT_SHIFT    = 3u;
CONST uint TK_FMT_GENERIC  = 0u;
CONST uint TK_FMT_BYTES    = 1u;
CONST uint TK_FMT_WIDE16   = 2u;
CONST uint TK_FMT_DXT      = 3u;
CONST uint TK_FMT_P8       = 4u;
CONST uint TK_FMT_YUV      = 5u;
CONST uint TK_FMT_DEPTH    = 6u;
CONST uint TK_FMT_NONE     = 7u;
CONST uint TK_FILT_SHIFT   = 7u;
CONST uint TK_FILT_GENERIC = 0u;
CONST uint TK_FILT_POINT   = 1u;
CONST uint TK_FILT_LEVEL   = 2u;
CONST uint TK_FILT_LEVELS2 = 3u;
CONST uint TK_HOST_IMAGE   = 0x200u;
CONST uint TK_CKEY         = 0x400u;
CONST uint TK_SIGNED       = 0x800u;
CONST uint TK_LINEAR       = 0x1000u;
CONST uint TK_ANISO        = 0x2000u;
CONST uint TK_CONV         = 0x4000u;
CONST uint TK_CONV_GAUSS   = 0x8000u;
CONST uint TK_NPOT         = 0x10000u;
CONST uint TK_AKILL        = 0x20000u;
CONST uint TK_GMODE_SHIFT  = 18u;
CONST uint TK_GIN_SHIFT    = 23u;
CONST uint TK_GMAP_SHIFT   = 25u;
CONST uint TK_DEP2D        = 0x20000000u;
CONST uint TK_VOL          = 0x40000000u;
CONST uint TK_BORDER       = 0x80000000u;

// Whether a stage in SET_SHADER_STAGE_PROGRAM mode `mode` with CONTROL0 `c0`
// samples its texture (texture_stages()): an enabled texture in mode 1-3,
// 6, 7, 9, 11-16 or 18.  Any other stage reads no texel.
bool nv_tex_samples(uint mode, uint c0) {
    return (c0 & 0x40000000u) != 0u && (mode == 1u || mode == 2u || mode == 3u || mode == 6u || mode == 7u ||
                                        mode == 9u || (mode >= 11u && mode <= 16u) || mode == 18u);
}

// The class word of a stage: its SET_SHADER_STAGE_PROGRAM mode (5 bits) and
// its TEXTURE_FORMAT, CONTROL0 and FILTER words.  It must cover every path
// texture_stages() and sample_stage() can take for that state (a class
// that is too wide only keeps code in).
uint nv_tex_stage_key(uint mode, uint fmt, uint c0, uint filt) {
    bool en = (c0 & 0x40000000u) != 0u;
    uint cf = (fmt >> 8) & 0xFFu;
    bool cube = (fmt & 4u) != 0u;
    uint dims = (fmt >> 4) & 0xFu;
    bool samples = nv_tex_samples(mode, c0);
    uint m;
    if (mode == 0u) m = TK_MODE_NONE;
    else if (!en && mode <= 3u) m = TK_MODE_DISABLED;
    else if (mode == 4u || mode == 5u) m = TK_MODE_OFF;
    else if ((mode == 1u || mode == 2u) && !cube) m = TK_MODE_PROJ;
    else if ((mode == 1u || mode == 3u) && cube) m = TK_MODE_CUBE;
    else m = TK_MODE_GENERIC;
    // CONTROL0 ALPHA_KILL on a stage whose texel alpha is tested (texture_stage()).
    if (NV_TEST(c0, NV097_SET_TEXTURE_CONTROL0_ALPHA_KILL_ENABLE) && (m == TK_MODE_PROJ || m == TK_MODE_CUBE || m == TK_MODE_GENERIC)) m |= TK_AKILL;
    // The generic class's mode, and whether it samples a 2D texture at
    // computed (s, t) (texture_stage(): sample mode 1).
    if ((m & 7u) == TK_MODE_GENERIC && mode >= 6u) {
        m |= mode << TK_GMODE_SHIFT;
        if (samples && !cube && (mode == 6u || mode == 7u || mode == 9u || mode == 15u || mode == 16u)) m |= TK_DEP2D;
    }
    if (!samples) return m | (TK_FMT_NONE << TK_FMT_SHIFT) | (TK_FILT_POINT << TK_FILT_SHIFT);

    uint f;
    if (nv_fmt_depth(cf) != 0u) f = TK_FMT_DEPTH;
    else if (nv_fmt_dxt(cf)) f = TK_FMT_DXT;
    else if (nv_fmt_yuv(cf)) f = TK_FMT_YUV;
    else if (cf == 0x0Bu) f = TK_FMT_P8;
    else if (nv_fmt_wide16(cf)) f = TK_FMT_WIDE16;
    else f = TK_FMT_BYTES;

    // sample_stage(): MAG at LOD <= 0, MIN above; *_MIPMAP_* with one level
    // read level 0 only.
    uint minf = (filt >> 16) & 0xFFu, magf = (filt >> 24) & 0xFu;
    uint levels = nv_fmt_linear(cf) ? 1u : ((fmt >> 16) & 0xFu) > 1u ? (fmt >> 16) & 0xFu : 1u;
    uint k;
    if (magf != 1u && magf != 2u) k = TK_FILT_GENERIC;              // convolution, unknown
    else if (minf < 1u || minf > 6u) k = TK_FILT_GENERIC;           // convolution, unknown
    else if (magf == 1u && (minf == 1u || minf == 3u || (minf == 5u && levels == 1u))) k = TK_FILT_POINT;
    else if (dims == 3u) k = TK_FILT_GENERIC;                       // 8 texels
    else if (minf <= 4u || levels == 1u) k = TK_FILT_LEVEL;
    else k = TK_FILT_LEVELS2;

    uint w = m | (f << TK_FMT_SHIFT) | (k << TK_FILT_SHIFT);
    // A linear format: its sizes need not be powers of two.
    if (nv_fmt_linear(cf)) w |= TK_NPOT;
    // The convolution at every LOD (a linear texture filters with MAG
    // only), of a 2D texture: its kernel.
    if (magf == 4u && (minf == 7u || nv_fmt_linear(cf)) && dims != 3u)
        w |= ((filt >> 13) & 7u) == 2u ? TK_CONV | TK_CONV_GAUSS : TK_CONV;
    if ((c0 & 3u) != 0u) w |= TK_CKEY;
    if ((filt >> 28) != 0u) w |= TK_SIGNED;
    if (((c0 >> 4) & 3u) != 0u) w |= TK_ANISO;
    // (A 3D texture through the point or linear filters.)
    if (dims == 3u && !cube && magf != 0u && magf <= 2u && minf >= 1u && minf <= 6u) w |= TK_VOL;
    // MAG linear and MIN linear at every level: no LOD point-samples.
    if ((k == TK_FILT_LEVEL || k == TK_FILT_LEVELS2) && magf == 2u && (minf == 2u || minf == 4u || minf == 6u))
        w |= TK_LINEAR;
    return w;
}

// The bits [28:23] of a generic class word with a mode (texture_stage()'s
// input stage and dot mapping): stage t of SET_SHADER_OTHER_STAGE_INPUT
// `inputs` and SET_DOT_RGBMAPPING `dotmaps`.
uint nv_tex_stage_inputs(uint t, uint inputs, uint dotmaps) {
    uint in_stage = t <= 1u ? 0u : (inputs >> (t == 2u ? 16u : 20u)) & 3u;
    if (t >= 2u && in_stage >= t) in_stage = t - 1u;
    uint dmap = t == 0u ? 0u : (dotmaps >> ((t - 1u) * 4u)) & 0xFu;
    return (in_stage << TK_GIN_SHIFT) | (dmap << TK_GMAP_SHIFT);
}

// The lean pipeline (specialization constant 23, nv2a_texel.glsl tk_setup():
// the generic shader without its seldom used parts, compiled first) draws a
// stage of class word `w` as the generic one does: the stage needs none of
// the parts the lean shader leaves out, which are the generic mode class
// (the dependent and dot product modes, a 2D texture in a cube mode), the
// generic filter class (convolution, 3D filtering), the depth formats, the
// 16-bit pairs and anisotropic filtering.  A draw may use the lean pipeline when all four stages'
// words pass.  (A word of format class 0, an unkeyed stage, does not.)
bool nv_tex_lean_ok(uint w) {
    uint m = w & 7u, f = (w >> TK_FMT_SHIFT) & 15u, k = (w >> TK_FILT_SHIFT) & 3u;
    return m != TK_MODE_GENERIC && f != TK_FMT_GENERIC && f != TK_FMT_WIDE16 && f != TK_FMT_DEPTH &&
           k != TK_FILT_GENERIC && (w & TK_ANISO) == 0u;
}

// Whether a stage of class word `w` (without bit 9) and SET_TEXTURE_ADDRESS
// `am` may sample its texture's host image (bit 9), given the texture has
// one (the texture cache's: 2D, cube map or 3D, colour, no in-image border,
// power-of-two sizes): 2D / 3D projective, cube map (the face picked by
// the shader, its wrap modes within the face) or a 2D read at computed
// (s, t) (bit 29), a colour format, unsigned, no colour key,
// point or up to 4 texels per level (anisotropy: that per tap) (no convolution), or a
// 3D texture's point or linear filter (bit 30: projective mode, not anisotropic), and U and V wrap,
// mirror or clamp to edge (the device's samplers), for a 3D texture P as well,
// or, for a 2D read (projective or bit 29, not a cube map or 3D texture),
// border (mode 4: the shader reads the border colour for the taps outside
// the level, nv_tex_host_border(); the OpenGL clamp stays generic).
bool nv_tex_host_ok(uint w, uint am) {
    uint f = (w >> TK_FMT_SHIFT) & 15u, k = (w >> TK_FILT_SHIFT) & 3u;
    uint u = am & 15u, v = (am >> 8) & 15u, p = (am >> 16) & 15u;
    bool vol = (w & TK_VOL) != 0u;
    uint top = vol || (w & 7u) == TK_MODE_CUBE ? 3u : 4u;
    return ((w & 7u) == TK_MODE_PROJ || (w & 7u) == TK_MODE_CUBE || (w & TK_DEP2D) != 0u) &&
           (f == TK_FMT_BYTES || f == TK_FMT_DXT || f == TK_FMT_P8 || f == TK_FMT_YUV) &&
           (vol ? (w & 7u) == TK_MODE_PROJ && (w & TK_ANISO) == 0u && p >= 1u && p <= 3u : k != TK_FILT_GENERIC) &&
           (w & (TK_CKEY | TK_SIGNED)) == 0u && u >= 1u && u <= top && v >= 1u && v <= top;
}
// Bit 31 for a host image stage (bit 9) of SET_TEXTURE_ADDRESS `am`: U or V
// in border mode, so its shader compiles the border taps.
bool nv_tex_host_border(uint am) { return (am & 15u) == 4u || ((am >> 8) & 15u) == 4u; }
