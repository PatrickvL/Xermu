# NV2A accuracy lessons from xemu's fixes

xemu has spent years making its NV2A match hardware, mostly checked against
abaire's `nxdk_pgraph_tests` golden images. This note mines that work for
behaviour Xermu's Vulkan renderer may still get wrong. Xermu's renderer is the
compute push-buffer parser plus the vertex and fragment ubershaders: raster
operations run in a pixel-interlocked fragment shader, and textures are decoded
from guest RAM (see `NV2A_Emulation_Vulkan.md`).

**Sources.**
- The full history of `hw/xbox/nv2a*` in `~/Git/xemu` (unshallowed on
  2026-11-30, up to `origin/master` e0f44c1): 655 commits. About 190 have
  fix-like subjects. About 85 of them change emulated hardware behaviour; the
  rest are host, GL/VK plumbing, caching or crash fixes. Those 85 are listed
  below.
- 180 closed issues labelled `graphics` on GitHub. They are tied to fixes
  through the `Fixes #NNN` lines in the commit messages.
- The current xemu sources, which settled the details of each behaviour.

**Method.** Code reading only: nothing was run. Each item was checked against
`src/gpu/shaders/{pushbuf_parse.comp,nv2a_draw.vert,nv2a_draw.frag,nv2a_vsh,surface.comp,scanout.frag}.glsl`
and `src/gpu/nv2a_vk_frame.hpp`. Status:

- **a**: Xermu already handles it.
- **b**: Xermu has the same bug, or lacks the feature.
- **c**: can't tell without a test.

The *test* column names the `nxdk_pgraph_tests` source (`src/tests/*.cpp`) or
golden-results page cited by the xemu commit. "(likely)" marks a suite I
believe exists but that no xemu commit cites; check the name before relying on
it.

## Findings by feature

### Register combiners and final combiner

| Fix | xemu commit / issue | Hardware behaviour | Xermu | Test |
|---|---|---|---|---|
| Default value of unbound stages | 89185e6937 | A stage in mode NONE gives t = (0,0,0,**1**), not 0 | **b**: `tex[t] = vec4(0)` | pixel_shader (likely) |
| r0.a initial value | psh.c (current) | r0.a = t0.a if stage 0 is active, else **1.0** | **b**: always `regs[8].a`, which is 0 when the stage is NONE | as above |
| Colour/alpha portions of one stage independent | 7d6da227ba | Both portions read their inputs before either writes | a: all inputs are read before the writes | — |
| AB/CD/SUM assignment independent | 4c8342725e | Outputs are computed first, then assigned | a, with a different write order. xemu writes AB, CD, SUM (CD wins over AB on the same register) and the alpha portion after RGB's blue-to-alpha. Xermu writes CD, AB, SUM, then blue-to-alpha last | **c**: combiner tests |
| Output clamping | f21c2d7ddb | Results clamp to [-1, 1] (NV_register_combiners) | a: `q9` | — |
| LSB / MSB mux select | cb0a92b46c | `COMBINER_CONTROL` bit 8 picks the r0.a MSB (≥ 0.5) or the LSB | a | — |
| V1+R0 sum flags | 2ff5f23235 | Final combiner: clamp the sum and invert V1 or R0 | a | — |
| Pass-through clamp | e7a681cf7f, #2523 | `PASSTHRU` clamps the coordinates to [0, 1] (Crazy Taxi 3) | a | pixel_shader_tests.cpp, texgen_matrix_tests.cpp |
| Bump env on stage 0 | 1a49f6066f | BUMPENVMAP on stage 0 is meaningless and its parameters are ignored | a | — |
| HILO modifier | 2be220df98 | HILO dot mappings (HI, LO, 1 / hemisphere) | a: `dot_map` 4..7 | — |

### Texture stage modes and dimensionality

| Fix | xemu commit / issue | Hardware behaviour | Xermu | Test |
|---|---|---|---|---|
| Cube map in a 2D projective stage | c086cd107a, #2384 (Chase: black water) | A cube texture in PROJECT2D is remapped (`remap2DToCube`) | **b**: samples face 0 as 2D | texture_3d_as_2d_tests.cpp |
| 2D texture in a cube-map mode | e6e828362e, #1622 (Dinosaur Hunting water) | A 2D texture in CUBEMAP / DOT_RFLCT / DOT_STR_CUBE is remapped (`remapCubeTo2D`) | **b**: `level_base` adds cube face offsets to a 2D texture and reads past it | texture_2d_as_cubemap_tests.cpp |
| 3D texture in PROJECT2D | a143f66ce4 | Samples the volume at r = 0 | **b**: uses r = tc.z / q | texture_3d_as_2d_tests.cpp |
| 2D texture in DOT_STR_3D | 6e513ed948 | Uses .xy | a: `vol` is false for 2D | — |
| 3D texture in BUMPENVMAP | 8f478e017a | Volume texture allowed | c | — |
| 3D texture in PROJECT3D | — | — | a | volume_texture (likely) |
| Cube q ignored | 02659dd3cc | The cube map lookup ignores the 4th coordinate | a: uses `tc.xyz` | — |
| Shadow compare in PROJECT2D | 7c5d8b6546 | Compares the texel against 0 | a: same as xemu | texture_shadow_comparator (likely) |
| Z16 float shadow compare | 8a97cec99f | Float depth textures compare as floats (Y16 float range 0..511.9375) | **b**: raw bits are compared against a fixed-point r | as above |
| Point sprite coordinates | 41fa73d44c, #3093; psh.c | Only **texture coordinate 3** gets the sprite coordinate (s, t, 1, 1). Sprites need POINT_SMOOTH, and points or point fill mode, and not a line primitive | **b**: replaces all four coordinates with (s, t, 0, 1). The fill-mode case is missing | point_sprite_tests.cpp |
| Linear texture for point sprites | 6f797b9c88, #3169 | Allowed | a | point_sprite_tests.cpp |
| Texture colour key | 348b03d6ce | Per stage: `CONTROL0` colour-key mode (discard / kill alpha / kill colour and alpha) against `COLOR_KEY_COLOR[i]`. X8 formats mask out alpha | **b**: not implemented | color_key (likely) |
| Alpha kill | — | Kills the fragment on texel alpha = 0 | a | — |
| BRDF mode | — | — | **b**: not modelled (rare) | — |

### Texture formats and decode

| Fix | xemu commit / issue | Hardware behaviour | Xermu | Test |
|---|---|---|---|---|
| R6G5B5 unsigned | 03b988c9d7, #3126 | Expands as unsigned unless the filter's signed bits are set | a | texture_format_tests.cpp |
| Y16 formats | ac72edfc2b, #2657 | Y16 reads as (1, hi, lo, 1) | a | texture_format_tests.cpp |
| G8B8 / R8B8 swizzle | 183ed86aa6, f0abe3c4fc | G8B8 → (B, G, B, G); R8B8 → (R, B, B, R) | a | texture_format_tests.cpp |
| A8Y8 / AY8 / Y8 | f3d7e72a5c | Replicates luminance; A8Y8 alpha is the high byte | a | texture_format_tests.cpp |
| YUV textures (LC_IMAGE_CR8YB8CB8YA8 0x24, YB8CR8YA8CB8 0x25) | be3df6ab8e, a3e507860e | 4:2:2 YUV, linear, 2 bytes per pixel, honouring the pitch | **b**: not in the linear or 2 bpp sets, so decoded as swizzled A8R8G8B8 | texture_format_tests.cpp |
| Palette length | 71e5f2477e, #2646 | A cache bug | a: the palette is read live from RAM | texture_palette_tests.cpp |
| DXT sizes not divisible by 4; compressed padding; cube face 128-byte alignment | a00820746f, 280a1bb6a1, bb0fdef251 | Block rounding and face alignment | a | texture_format_dxt_tests.cpp |
| Signed channels | 0f9b862e37 et al. | `SET_TEXTURE_FILTER` [31:28] converts channels to signed before filtering | a | texture_signed_component (likely) |
| Depth texture formats | 0f9b862e37, 6936945afa | X8_Y24 / Y16, fixed and float | partly (see the float shadow row) | — |

### Filtering, LOD, addressing and border

| Fix | xemu commit / issue | Hardware behaviour | Xermu | Test |
|---|---|---|---|---|
| LOD bias | 2d26f185a0, #2385 / #2444 (Wreckless mipmaps) | `SET_TEXTURE_FILTER` [12:0] s4.8 bias | a | — |
| Anisotropy | 518208e849 | `SET_TEXTURE_CONTROL0` aniso field | c: isotropic `max(|dx|, |dy|)` | — |
| `_LOD0` min filters | a3d0131a03 | CONVOLUTION / `_LOD0` filters sample level 0 only | a | — |
| Base / max level limits | 14748d9bbb | Clamp to the mip count and the CONTROL0 LOD clamps | a | — |
| Border colour (address mode 4) | 0d84befb82 | Mode 4 samples `SET_TEXTURE_BORDER_COLOR` | **b**: `address()` clamps to the edge | texture_border_tests.cpp |
| Border from texture data | 0d84befb82, c83b53e09d, #1171 | `TEXTURE_FORMAT` BORDER_SOURCE: the image carries a 4-texel border (3D: 4 border layers too) | **b**: not handled | texture_border_tests.cpp |
| CLAMP_OGL (mode 5) | af35a8b728 | xemu approximates with clamp to edge | same approximation | — |
| Rect-texture coordinates | ec59148333 | Linear textures are addressed in texels | a | — |

### Vertex program unit

| Fix | xemu commit / issue | Hardware behaviour | Xermu | Test |
|---|---|---|---|---|
| 0 × anything = 0 | 9723b435fb, #1008 (America's Army) | MUL/MAD/DP*/DST return 0 for 0 × Inf/NaN | a: `hw_mul` | americasarmyshader.cpp (nxdk_vsh_tests) |
| RCC clamp and −0.0 | 63cb75ce84, 3eb22b6b81 | Clamps \|1/x\| to [5.42101e-20, 1.884467e19]; −0 counts as negative | a, except RCC(−Inf) | — |
| EXP / LOG | c01c27d968 | NV_vertex_program semantics | a | — |
| MAC/ILU pairing, R12 read while writing oPos | 6dbd51fbe1, 0103939ba4 | Paired ops read their inputs before either writes; the ILU's temp destination is r1 | a | vertex_shader_independence_tests.cpp |
| oFog write mask | 176b574403, f245e08560 | oFog.x takes the **most significant written component** (mask x > y > z > w) | **b**: always `val.x` | fog_tests.cpp (Fog_coord_vec4) |
| oFog not forced to 1 | 6f878ede01 | oFog keeps its value until written | **b** (see carryover) | fog_tests.cpp |
| Register carryover | aa54c34cae, #2642 #2198 #1852 #1602 (FIFA, Sensible Soccer, shadows) | An output the program doesn't write keeps the **previous vertex's** value; tested for oFog | **b**: `o_regs` reset per vertex | fog_carryover_tests.cpp |
| NaN outputs | c720af00bb | NaN in oD*/oB*/oFog becomes 1.0 | **b**: `clamp(NaN)` is undefined in GLSL | — |
| LAUNCH_TRANSFORM_PROGRAM | 9d2d8691b5 | State shaders write constants | a | — |
| Specular enable for programs | 672e9cd553; vsh.c | With `SPECULAR_ENABLE` off, D1/B1 = (0,0,0,1) for programs too; without ALPHA_FROM_MATERIAL_SPECULAR, D1.a = 1 | **b**: only the fixed-function lighting path honours it | specular_tests.cpp |

### Fixed-function T&L

| Fix | xemu commit / issue | Hardware behaviour | Xermu | Test |
|---|---|---|---|---|
| Specular power | 5c516ff05f, #3075 | pf = (N·H + L) / (M·N·H + N) from `SET_SPECULAR_PARAMS` (patent US6417851) | **b**: fixed `pow(N·H, 16)` | specular_tests.cpp |
| Spot falloff | 136fa4fac9, #3077 | s = spotDir·VP + w; factor = clamp((s + L) / (M·s + N), 0, 1) for s > −L | **b**: polynomial L + s(M + sN) | lighting_spotlight (likely) |
| Light range | 34ed0f75de | Local lights contribute only for d ≤ `LOCAL_RANGE` | **b**: no range test | lighting_range (likely) |
| Local eye | 679f6d06bd | `LIGHT_CONTROL` LOCALEYE: VP_eye from `SET_EYE_POSITION`, also for the half vector of infinite lights | partly: assumes the eye is at the origin; infinite lights always use the stored half vector | — |
| Material colour sources | 04f12b57d0, fcd3764cce | Light ambient is scaled by the vertex colour when the ambient source is a vertex colour; scene ambient is rebuilt when both ambient and emission come from vertex colours | **b**: the light ambient term is never scaled by the vertex colour | material_color_source (likely) |
| Texgen view model | 5c59ae22e4, #3086 | INFINITE_VIEWER: sphere map / reflection use the eye vector (0,0,−1) | **b**: always the local viewer | texgen_tests.cpp |
| Texgen R / Q plane order | 4cff9c27f3 | A transform-context slot swap | a: reads the method registers in S, T, R, Q order | texgen_tests.cpp |
| Skinning modes | f3b7fefde4, c331854c55 | 1 = 2G, 2 = 2, ... ; G modes generate the last weight | a | — |
| Invalid w | f54b207812, 854a001063, 63cb75ce84 | w is clamped away from 0 and Inf, keeping its sign, **before** the viewport | **b**: w = 0 or Inf becomes 1 | w_param (likely) |
| Fog: ABS modes | vsh.c | `*_ABS` takes abs of the **fog factor** | **b**: abs of the distance, and `mode >= 0x802u` also catches LINEAR (0x2601), so plain linear fog uses \|d\| | fog_tests.cpp |
| Fog: clamping | 634577c753, db8d27b9f4, #2474 #2412 #2200 #632 | The per-vertex factor is only clamped to the finite float range; the [0, 1] clamp is **per pixel**. Infinite distance and NaN give mode-dependent constants | **b**: clamped to [0, 1] per vertex, which distorts the gradient across large triangles; no Inf/NaN handling | fog_tests.cpp (exceptional values) |
| Fog off | vsh.c | With fog off, the FOG register alpha is still oFog.x | c: Xermu forces 1.0 | fog_tests.cpp |
| Point params | febb54bd4d, #2378 (Stolen) | Size clamped to [min(p7, 63.875), min(p3 + min, 63.875)] | **b**: clamp(1, 64) | point_sprite_tests.cpp |
| SET_POINT_SIZE | aa496f863f, #1913 | Without point params, programs also use SET_POINT_SIZE (not oPts); values > 0x1FF are ignored | **b**: programs use oPts; the value is masked with 0x1FF | point_size (likely) |
| SET_POINT_SIZE inside BEGIN/END | e0f44c1cb9, #3173 | Ignored | **b**: applied | point_size (likely) |

### Rasterisation, clipping, primitives

| Fix | xemu commit / issue | Hardware behaviour | Xermu | Test |
|---|---|---|---|---|
| Subpixel precision | 11dcae01b9, a316d74872 | Screen x, y snap to 4 fractional bits by **truncation** | **b**: Vulkan's own subpixel precision | three_d_primitive_tests.cpp (ProjAdjacentGeometry) |
| Top-left fill rule | 11dcae01b9 | Top-left | a: Vulkan with y down is top-left | — |
| ZMIN_MAX_CONTROL | 875c0659d6, b3fc80b3a8, 191f927517 | `ZCLAMP_EN`: CULL discards outside [CLIP_MIN, CLIP_MAX], CLAMP clamps to it | **b**: always clips. Vulkan clips the normalised z, and in w-buffer mode it clips z, not w | z_min_max_control (likely) |
| Polygon fill mode | b2ded13f6b, 594f787343 | LINE / POINT fill; strip and fan inner edges are drawn twice | **b**: fill only | — |
| Flat shading | 4132845336, b2ded13f6b, 36e4772996 | `SET_SHADE_MODEL` FLAT, with the first or last provoking vertex | **b**: not implemented | shade_model_tests.cpp |
| Window clip | 2497e2d7c4, 910dadc5ab, ebcc77c6c8, 989dbcc76d | Up to 8 window-clip rectangles, inclusive or exclusive | **b**: not implemented | window_clip (likely) |
| Surface clip as scissor | 860bccb722 | The clip origin applies | a: stores only inside the clip rectangle | surface_clip (likely) |
| Line / polygon smoothing | a34cab69dd | AA lines and polygons | **b** (low) | antialiasing (likely) |
| ANTI_ALIASING_CONTROL (0x1D7C) | 5cd1e3cbca, bb05a4f181, #1162 | Sample mask / alpha-to-coverage control | **b**: ignored | three_d_primitive_tests.cpp |
| Empty BEGIN/END | 546fe068de, 3eff3370f6 | No-op | a | degenerate_begin_end_tests.cpp |

### Depth, stencil, zeta

| Fix | xemu commit / issue | Hardware behaviour | Xermu | Test |
|---|---|---|---|---|
| Depth interpolation precision | d6cb7536a2, #2041 (Riddick), #2191 (Battlefront II) | z interpolated precisely in zeta units, then **floored** | partly: `uint()` floors, but z comes from the driver-interpolated, normalised `gl_FragCoord.z` × range (fp32, ±1 LSB at 24 bits, vendor-dependent) | — |
| Polygon offset | d6cb7536a2 | `POLY_OFFSET_{POINT,LINE,FILL}_ENABLE`, `POLYGON_OFFSET_SCALE_FACTOR / BIAS`; slope term; in w mode scaled by w² | **b**: not implemented | — |
| W-buffer depth | 798ad30819 | Perspective-correct w stored in zeta units | a: `1 / gl_FragCoord.w` | — |
| Float zeta | 0cdcdde70c, 1c6e75885c, #322, #60 | `CONTROL0` Z_FORMAT float for Z16 / Z24S8 | **b**: always fixed point | depth_format (likely) |
| Invalid depth function | 9732026aca | Values outside 0x200..0x207 are ignored (the old one stays) | **b**: `func & 7` takes the new value | — |
| Clear ignores masks | 440f4c53ec | CLEAR_SURFACE ignores the colour and depth masks | a: uses the clear flags only | clear (likely) |
| Clear of X1A7 / X8 formats | 5c6c5501c7, #2426 #2427 | X bits forced on clear | c | — |

### Blending, surfaces, colour output

| Fix | xemu commit / issue | Hardware behaviour | Xermu | Test |
|---|---|---|---|---|
| Alpha test on the rounded value | f701573d44 | `round(a × 255)` compared with the 8-bit reference | a | alpha_func (likely) |
| Unknown blend factor / equation / front face | 21718399f2, 5622af4981, dcad9d62b3 | The method is discarded and the old state stays | c: unknown values map to defaults | — |
| Surface formats B8 (9), G8B8 (0xA) | — | 1 and 2 bytes per pixel | **b**: `fmt <= 8` drawable check, 4 bytes per pixel | surface_format (likely) |
| X8 / X1A7 alpha on store | 6e2446e91b, 5c6c5501c7 | Z / O variants write 0 / 1 | a: `surface.comp` | — |
| Dithering | — | `DITHER_ENABLE` on 16-bit surfaces | c: Xermu rounds; xemu relies on GL_DITHER | — |
| Logic op | — | `SET_LOGIC_OP_ENABLE` | c: neither emulator implements it | — |
| Gamma ramp | 69ceec4446, #2955 (Terminator 3) | The PRMDIO / PUSERDAC palette applies at scanout | **b**: scanout ignores it | — |

### PFIFO / pusher, vertex input, reports, PVIDEO

| Fix | xemu commit / issue | Hardware behaviour | Xermu | Test |
|---|---|---|---|---|
| SET_VERTEX_DATA2S / 4S | 47452495c0, 01c2f0fa74 | Raw s16 → float (not normalised) | a | set_vertex_data (likely) |
| 0-stride attributes | 6f507c80af | Only the first element is used | a: `vertex × 0` | zero_stride (likely) |
| Inline array alignment | 1c6f85cdd9, #104 | Attributes padded to a dword | a | — |
| Unaligned array data | 2f910eeacf | Allowed | a | — |
| DRAW_ARRAYS mixed with ARRAY_ELEMENT | 88409a92bf, baa7e914fb | Allowed within one BEGIN/END | c | — |
| Reports / occlusion | 80fda910b1, d47fef9467 | ZPASS count per sample | a | — |
| PTIMER alarm / rounding | d73326b621, 75650bd8cd | Alarm interrupt; exact numerator / denominator | a | — |
| PVIDEO colour key | 6b821d2062, fe030fdac9, 1fb9e050a4, #2421 | Key on R8G8B8, ignoring alpha | a | pvideo_tests.cpp |
| PVIDEO POINT_IN fixed point | c700b2a647, #2432 | s 12.4 [14:0], t 12.3 [31:17] | a | pvideo_tests.cpp |
| PVIDEO SIZE_IN > SIZE_OUT, ds_dx / dt_dy, STOP | a675666051, f29c2ff42c, ea0a906707 | Crop, scale, stop value | a | pvideo_tests.cpp |
| Surface as vertex array (CPU-visible writeback) | 25e1ee2fd5 | Rendered data read back as vertices | c: needs a test of the dirty / writeback path | surface_as_vertex_array_tests.cpp |
| Swizzled texture / linear surface aliasing | f7ec4e668b, #2036 | Render to a linear surface, then sample it as swizzled | c | texture_render_target_tests.cpp |

## Likely-wrong items in Xermu, ranked

Ranked by visibility × how often titles hit the case. The first four are cheap.

1. **Fog factor.** Three separate bugs in `fog_factor()`:
   - `mode >= 0x802u` makes LINEAR (0x2601) take |d|.
   - The `*_ABS` modes take abs of the distance, not of the factor.
   - The factor is clamped to [0, 1] per vertex, not per pixel, which skews
     the fog gradient across large ground and sky triangles. Infinite and NaN
     distances aren't handled either.

   *Next:* match xemu's vsh.c fog block (clamp only to ±FLT_MAX per vertex;
   the combiner's `q8` already clamps per pixel). Test: `fog_tests.cpp`, then
   the Fog golden pages.
2. **Polygon offset is missing.** Decals, projected shadows and coplanar
   multipass z-fight. *Next:* add the bias and slope offset in
   `fragment_depth()`, with the slope from `dFdx` / `dFdy` of z, or better
   from the triangle's plane as xemu does. No dedicated pgraph test is known;
   check the suite.
3. **Point sprites.**
   - Only texture coordinate 3 should get the sprite coordinate (s, t, 1, 1).
   - Vertex programs without point params should use SET_POINT_SIZE.
   - The point-params min/max clamp is missing.
   - SET_POINT_SIZE inside BEGIN/END and values above 0x1FF should be
     ignored.

   Tests: `point_sprite_tests.cpp` and the Point_size suite.
4. **Default stage output and r0.a.** A stage in mode NONE should give
   (0,0,0,1), and r0.a should start at 1.0 when stage 0 is NONE. This affects
   every combiner setup that reads an unused texture's alpha or r0.a.
   One-line fix in `texture_stages()` / `main()`. Test: the pixel-shader and
   combiner suites.
5. **ZMIN_MAX_CONTROL clamp vs cull.** Xermu always clips at the clip range,
   while CLAMP mode should draw geometry beyond the far or near plane at the
   clamped depth (skies, far terrain). In w-buffer mode it clips the wrong
   quantity. *Next:* turn off Vulkan depth clipping (`depthClampEnable` /
   `VK_EXT_depth_clip_enable`) and clip or clamp in the fragment shader in
   zeta units, as xemu does. Test: z_min_max_control (likely).
6. **SPECULAR_ENABLE / ALPHA_FROM_MATERIAL_SPECULAR for vertex programs**,
   and NaN colour outputs turning into 1.0. Specular should be zeroed (D1 =
   (0,0,0,1)) whenever SPECULAR_ENABLE is off, not only in the lit fixed
   function. Test: `specular_tests.cpp`.
7. **Fixed-function lighting model.** These differ from hardware:
   - the specular power ignores SPECULAR_PARAMS (fixed exponent 16);
   - the spot falloff formula;
   - no LOCAL_RANGE;
   - the light ambient term isn't scaled by the vertex colour source;
   - no texgen INFINITE_VIEWER.

   All of them have xemu reference code in `vsh-ff.c`. Tests:
   `specular_tests.cpp`, `texgen_tests.cpp`, and the lighting /
   material-colour-source suites.
8. **Texture borders.** Address mode 4 (border colour) is treated as clamp,
   and BORDER_SOURCE textures (a 4-texel border in the image, 4 extra layers
   for 3D) aren't handled. Test: `texture_border_tests.cpp`.
9. **Texture colour key** (`CONTROL0` colour-key mode, `COLOR_KEY_COLOR[i]`)
   isn't implemented. It is used for cut-out sprites in 2D and legacy-port
   titles. Test: Color_key (likely).
10. **Texture / mode dimension mismatches.** In Xermu:
    - a 2D texture in a cube mode reads past the texture;
    - a cube texture in PROJECT2D samples face 0;
    - a 3D texture in PROJECT2D samples at r/q instead of 0.

    Tests: `texture_2d_as_cubemap_tests.cpp`, `texture_3d_as_2d_tests.cpp`.
11. **Float zeta formats** (Z24S8 float, Z16 float) and **float depth texture
    compares**. Xermu treats them as fixed point and compares the raw bits.
    Test: the depth-format and shadow-comparator suites.
12. **Vertex program output carryover and the oFog write mask.** Unwritten
    outputs keep the previous vertex's value (seen for oFog in FIFA, Sensible
    Soccer, American Chopper 2), and oFog.x takes the most significant written
    component. Tests: `fog_carryover_tests.cpp`, `fog_tests.cpp`
    (Fog_coord_vec4).
13. **Raster precision.**
    - Positions should snap to 1/16 pixel by truncation.
    - Depth should be interpolated in zeta units, not as `gl_FragCoord.z` ×
      range, which loses about 1 LSB at 24 bits and varies by vendor.
    - The fixed-function w should be clamped away from 0 and Inf with its sign
      kept, not replaced by 1.

    Test: `three_d_primitive_tests.cpp` (ProjAdjacentGeometry_*) and w_param.
14. **Missing raster features.** Flat shading (`shade_model_tests.cpp`),
    polygon fill modes LINE / POINT, window clip, line and polygon smoothing,
    ANTI_ALIASING_CONTROL.
15. **Smaller format and surface gaps.** YUV textures 0x24 / 0x25 (FMV drawn
    through textures), B8 and G8B8 render targets, the scanout gamma ramp
    (Terminator 3, #2955), and keeping the old state on invalid depth
    functions.
16. **To confirm with a test (status c).** Combiner write order when AB and
    CD target one register, or blue-to-alpha meets an alpha-portion write
    (Xermu and xemu disagree; one of them is wrong). The FOG register when fog
    is off. Anisotropy. Dithering of 16-bit surfaces.

The best follow-up for all of these is the golden-image comparison: every
item marked with a test above should show as a diff in that suite before and
after the fix.
