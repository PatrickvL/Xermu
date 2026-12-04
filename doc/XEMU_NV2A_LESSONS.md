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

**Golden checks (2026-11-30, Intel, full path).** "n/m" counts pages whose
pixels off by more than 8 are only raster edges (no 3 × 3 block of them);
the rest are named.

The *test* column names the `nxdk_pgraph_tests` source (`src/tests/*.cpp`) or
golden-results page cited by the xemu commit. "(likely)" marks a suite I
believe exists but that no xemu commit cites; check the name before relying on
it.

## Findings by feature

### Register combiners and final combiner

| Fix | xemu commit / issue | Hardware behaviour | Xermu | Test |
|---|---|---|---|---|
| Default value of unbound stages | 89185e6937 | A stage in mode NONE gives t = (0,0,0,**1**), not 0 | a (298c3c0) | Combiner UnboundTex |
| r0.a initial value | psh.c (current) | r0.a = t0.a if stage 0 is active, else **1.0** | a (298c3c0): r0.a = t0.a, which is 1.0 for a NONE stage | as above |
| Colour/alpha portions of one stage independent | 7d6da227ba | Both portions read their inputs before either writes | a: all inputs are read before the writes | — |
| AB/CD/SUM assignment independent | 4c8342725e | Outputs are computed first, then assigned | a, with a different write order. xemu writes AB, CD, SUM (CD wins over AB on the same register) and the alpha portion after RGB's blue-to-alpha. Xermu writes CD, AB, SUM, then blue-to-alpha last | **c**: no golden page tells them apart (Combiner AlphaFromBlue discards the alpha portion's outputs; no page sends AB and CD to one register), so Xermu's order stays | combiner tests |
| Output clamping | f21c2d7ddb | Results clamp to [-1, 1] (NV_register_combiners) | a: `q9` | — |
| LSB / MSB mux select | cb0a92b46c | `COMBINER_CONTROL` bit 8 picks the r0.a MSB (≥ 0.5) or the LSB | a | — |
| V1+R0 sum flags | 2ff5f23235 | Final combiner: clamp the sum and invert V1 or R0 | a | — |
| Pass-through clamp | e7a681cf7f, #2523 | `PASSTHRU` clamps the coordinates to [0, 1] (Crazy Taxi 3) | a | pixel_shader_tests.cpp, texgen_matrix_tests.cpp |
| Bump env on stage 0 | 1a49f6066f | BUMPENVMAP on stage 0 is meaningless and its parameters are ignored | a | — |
| HILO modifier | 2be220df98 | HILO dot mappings (HI, LO, 1 / hemisphere) | a: `dot_map` 4..7 | — |
| DOT_ZW depth units | — (golden images, ZSprite XDK sample) | DOT_ZW's quotient (dot of stage 2 / dot of stage 3) is the fragment's depth **in zeta units** (0..0xFFFFFF on Z24, as the screen z), not a 0..1 fraction: ZSprite divides by 1 / D3DZ_MAX_D24S8 to get "Zfinal [0..Zmax]" | a: clamped to the zeta range. Pixel shader DotZW mean 33 → 1.3 (it printed an all-white Z before). The remaining ~1–5 units were the fixed-function 1/128 pixel vertex nudge moving the interpolated texture coordinates: without it DotZW is ok, matching an exact (f64) model of the attributes at the pixel centres in 99.8 % of pixels. ZSprite: the teapot sprite's depth was the far plane, so the green bar covered it; the bar is now hidden where the sprite is nearer. Float zeta (value in float-zeta units, assumed) and a Z16 target not checked (see "Needs hardware") | pixel_shader_tests.cpp |
| HILO_1 on an A8R8G8B8 texel | — (ZSprite XDK sample) | The dot mapping takes the texel's 16-bit halves, HI = A:R and LO = G:B, scaled to 0..1 (ZSprite reads a D24S8 depth buffer as A8R8G8B8 and computes HI + LO / 65535) | a for A8R8G8B8 (0x06, 0x12); other 8-bit-per-channel formats still use (R, G) (not checked) | — |
| HILO_HEMISPHERE on a 32-bit texel | — (golden images) | As HILO_1, the texel's 16-bit halves HI = A:R and LO = G:B, but two's complement / 32767; z = √(1 − HI² − LO²) | a for the 32-bit formats HILO_1 splits: Texture_cubemap 10 *_HiLoHemi pages BAD → ok, DotSTR3D_HiLoHemi with the DOT_STR_3D q = 0 row (A8B8G8R8 normal map); whether the stage's sign flags matter is not tested | texture_cubemap_tests.cpp |
| DOT_RFLCT_SPEC with a zero normal | — (golden images) | R = 2·N·(N·E) / (N·N) − E degenerates for N = 0: the lookup is the zero vector (its cube map texel), whatever E | a (was −E): Texture_cubemap DotReflectSpecZeroVector, DotReflectSpecConstZeroVector BAD → ok (N = 0 with E = +X / +Z) | texture_cubemap_tests.cpp |
| Bump env matrix layout | — (golden images) | BUMP_ENV_MAT's four words (m00, m01, m10, m11 as pbkit passes them) act as s += m00·B + m11·G, t += m01·B + m10·G (Pixel shader BumpEnvMapChannels: B 40 moves x with m00 and y with m01, G 40 moves y with m10 and x with m11) | a: Bump_map 3 → 32 / 41, Bump_env_lum 0 → 36 / 42, Pixel shader +2, Texture signed component tests +3 (BumpEnvDecode / BumpEnvFiltered), no page worse | bump_map_tests.cpp, pixel_shader_tests.cpp |

### Texture stage modes and dimensionality

| Fix | xemu commit / issue | Hardware behaviour | Xermu | Test |
|---|---|---|---|---|
| Cube map in a 2D projective stage | c086cd107a, #2384 (Chase: black water) | A cube texture in PROJECT2D is remapped (`remap2DToCube`): (s, t) / q is the direction (1, t, −s) | a: as xemu | Texture 3D as 2D Cubemap_as_2D (mean 19.7 → 0.07) |
| 2D texture in a cube-map mode | e6e828362e, #1622 (Dinosaur Hunting water) | A 2D texture in CUBEMAP / DOT_RFLCT / DOT_STR_CUBE is remapped (`remapCubeTo2D`): the major axis's face coordinates in [−1, 1] address it, with its own wrap modes | a: as xemu | Texture 2D as cubemap (mean 5–28 → 0–0.55; the rest are edge pixels) |
| 3D texture in PROJECT2D | a143f66ce4 | Samples the volume at r = 0 | a | Texture 3D as 2D Volumetric_as_2D (close) |
| 2D texture in DOT_STR_3D | 6e513ed948 | Uses .xy | a: `vol` is false for 2D | — |
| Cube map in DOT_STR_3D with q = 0 | — (golden images) | With stage 3's texture coordinate q = 0, a cube map texture shows only its +X face's corner texels under clamp-to-edge, chosen by the signs of the dot products: as if (s, t) / q went to ±∞, **with s mirrored** (texel 0 in x where s > 0). Empirical fit, the mirror unexplained; a 2D texture with q = 0 is not divided (Texture_2D_as_cubemap DotSTR3D_Bad2D); q ≠ 0 and 3D textures unknown | a for cube maps with q = 0 only: Texture_cubemap DotSTR3D_0to1 / -1to1 / -1to1D3D / -1to1GL / HiLo_1 / HiLoHemi BAD → ok. See "Needs hardware" | texture_cubemap_tests.cpp |
| 3D texture in BUMPENVMAP | 8f478e017a | Volume texture allowed | c | — |
| 3D texture in PROJECT3D | — | — | a | volume_texture (likely) |
| Cube q ignored | 02659dd3cc | The cube map lookup ignores the 4th coordinate | a: uses `tc.xyz` | — |
| Shadow compare in PROJECT2D | 7c5d8b6546 | Compares the texel against 0 | a: same as xemu | texture_shadow_comparator (likely) |
| Shadow reference precision | — (golden images) | PROJECT3D compares the texel with r / q at the depth format's precision: truncated to an integer (Z16 / Z24 fixed), or to the stored float encoding (as a float zeta write). EQUAL / NOTEQUAL pass only on exact values | a | Texture shadow comparator: 32 pages better, none worse; 3P*16 EQ / NE mean 0.59 → 0 (match), 3P16f 1.59 → 0.001. Main 75eab76: 280 / 288 pages by cmp3 (core ≤ 20). The 8 left are 3F24 EQ / NE / LT / GE / GT / LE (fixed-function texgen, 24-bit): hardware's r / q lands exactly on the stored depth of one triangle (the EQUAL box), Xermu's float texgen and plane transform miss it by an LSB at 24 bits. The 3P (program) and 16-bit pages match, so the compare itself is right; only bit-exact fixed-function texgen arithmetic would close them |
| Z16 float shadow compare | 8a97cec99f | Float depth textures compare as floats (Y16 float: 4-bit exponent, bias 7, 12-bit mantissa, 0..511.9375; X8_Y24 float: fp32 >> 7) | a: decoded and compared as floats | Texture shadow comparator, Texture format DepthFmt_*_FLOAT (mean 19–21 → 0.01–0.17) |
| Point sprite coordinates | 41fa73d44c, #3093; psh.c | Only **texture coordinate 3** gets the sprite coordinate (s, t, 1, 1). Sprites need POINT_SMOOTH, and points or point fill mode, and not a line primitive | a (03b8d57): coordinate 3 only, (s, t, 1, 1). Point_sprite 5/5 (AlphaTest's sprites were one pixel off: the pixel centre, see the subpixel row) | point_sprite_tests.cpp |
| Linear texture for point sprites | 6f797b9c88, #3169 | Allowed | a | point_sprite_tests.cpp |
| Texture colour key | 348b03d6ce | Per stage: `CONTROL0` [1:0] colour-key mode (1 kill alpha, 2 kill colour and alpha, 3 discard) against `COLOR_KEY_COLOR[i]` as A8R8G8B8. X8 formats mask out alpha. Applies to every sampled stage, used by the combiners or not | a: per texel, before filtering (xemu keys the filtered texel; the same for point sampling) | Color key (programmable pages: mean 5–7 → < 0.1, XAlphaFormat matches; the fixed-function pages keep vertex-precision edges) |
| Alpha kill | — | Kills the fragment on texel alpha = 0 | a | — |
| BRDF mode | — | — | **b**: not modelled (rare) | — |

### Texture formats and decode

| Fix | xemu commit / issue | Hardware behaviour | Xermu | Test |
|---|---|---|---|---|
| R6G5B5 unsigned | 03b988c9d7, #3126 | Expands as unsigned unless the filter's signed bits are set | a | texture_format_tests.cpp |
| Y16 formats | ac72edfc2b, #2657 | Y16 reads as (1, hi, lo, 1) | a | texture_format_tests.cpp |
| G8B8 / R8B8 swizzle | 183ed86aa6, f0abe3c4fc | G8B8 → (B, G, B, G); R8B8 → (R, B, B, R) | a | texture_format_tests.cpp |
| A8 | — (golden images) | A8 reads as (1, 1, 1, A), as xemu's swizzle | a | Texture format TexFmt_A8(_L) (mean 50–57 → 0) |
| YB16YA16 (0x33, 0x36) | — (golden images) | Reads as (HI, LO, LO, HI), the 16-bit R8B8 pattern; the HILO dot mappings use (HI, LO) | a | Texture format TexFmt_R16B16(_L) (mean 44 → 0, match) |
| A8Y8 / AY8 / Y8 | f3d7e72a5c | Replicates luminance; A8Y8 alpha is the high byte | a | texture_format_tests.cpp |
| YUV textures (LC_IMAGE_CR8YB8CB8YA8 0x24, YB8CR8YA8CB8 0x25) | be3df6ab8e, a3e507860e | 4:2:2 YUV, linear, 2 bytes per pixel, honouring the pitch | a: BT.601 studio range, as the overlay | Texture format YUY2_L / UYVY_L (mean 55 → 0.7) |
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
| Border colour (address mode 4) | 0d84befb82 | Mode 4 samples `SET_TEXTURE_BORDER_COLOR` | a | Texture border, Texture border color (mean 8.8 → 1.2) |
| Border from texture data | 0d84befb82, c83b53e09d, #1171 | `TEXTURE_FORMAT` [3] BORDER_SOURCE = 0 (texture): each level of s texels is stored as the next power of two of s + 8, the image at offset 4 (3D: in depth too); border mode reads the border texels | a | Texture border 3D_BorderTex_* (9/9 match); 2D pages keep 1-texel coordinate offsets |
| CLAMP_OGL (mode 5) | af35a8b728 | xemu approximates with clamp to edge | same approximation | — |
| Rect-texture coordinates | ec59148333 | Linear textures are addressed in texels | a | — |

### Vertex program unit

| Fix | xemu commit / issue | Hardware behaviour | Xermu | Test |
|---|---|---|---|---|
| 0 × anything = 0 | 9723b435fb, #1008 (America's Army) | MUL/MAD/DP*/DST return 0 for 0 × Inf/NaN | a: `hw_mul` | americasarmyshader.cpp (nxdk_vsh_tests) |
| RCC clamp and −0.0 | 63cb75ce84, 3eb22b6b81 | Clamps \|1/x\| to [2^-64, 2^64] = [5.421011e-20, 1.8446744e19]; −0 counts as negative. xemu's upper bound 1.884467e19 is a typo of 2^64 | a, except RCC(−Inf). The 2^64 bound is golden-verified: W_param rcc_w_zero_inf_z±2 / ±4 / inf put 1/2^-65 at exactly 2^64 (the quad's corner lands on its pixel; with xemu's bound it is 2 % off) | w_param_tests.cpp |
| EXP / LOG | c01c27d968 | NV_vertex_program semantics | a | — |
| MAC/ILU pairing, R12 read while writing oPos | 6dbd51fbe1, 0103939ba4 | Paired ops read their inputs before either writes; the ILU's temp destination is r1 | a | vertex_shader_independence_tests.cpp |
| oFog write mask | 176b574403, f245e08560 | oFog.x takes the **most significant written component** (mask x > y > z > w) | a: Fog_coord_vec4 41/41 up to edge pixels on Intel (CoordNotSet through the carryover). Like xemu, any write mask writes `val.x` to oFog.x | fog_tests.cpp (Fog_coord_vec4) |
| oFog not forced to 1 | 6f878ede01 | oFog keeps its value until written | a (see carryover) | fog_tests.cpp |
| Register carryover | aa54c34cae, #2642 #2198 #1852 #1602 (FIFA, Sensible Soccer, shadows) | An unwritten oFog keeps the value of the vertex processed **six vertices earlier**: six output buffers, round robin across draws, starting at (0, 0, 0, 1) (CarryoverVertexSlots); the round robin starts over when the pusher runs idle (CarryoverNopDraw). Texture coordinates do **not** carry (an unwritten oT0 / oT3 is (0, 0, 0, 1), Texcoord_carryover) | a: the parser counts vertices into the six buffers, runs the program on the batch's last six vertices at the end of a dispatch (only while some draw reads carried values, or the batch ends at a program upload) and the vertex shader reads the buffer of its batch; a draw reading carried values after a draw of its own batch starts a new batch. Intel: Fog_carryover 12/14 (the two left are line-strip joins, raster), Texcoord_carryover 6/6. The fixed function carries oFog only for the SPEC_ALPHA / FOG_X generators | fog_carryover_tests.cpp, texcoord_carryover_tests.cpp |
| Attribute carryover | — (golden images) | After an array draw (arrays, indices or inline vertices), an attribute it fetched from an array keeps the **last vertex sent**'s value as its current value, as the program sees it (D3DCOLOR as BGRA; stride 0: element 0) | a: read from that vertex when the attribute is set or a draw takes the current value, and at the end of a dispatch. Attrib_carryover 22 → 99/99 on Intel | attribute_carryover_tests.cpp |
| NaN outputs | c720af00bb | NaN in oD*/oB*/oFog becomes 1.0 | a (2c76792) for oD*/oB*; oFog's NaN gives the per-mode fog constant (aee6a8e) | — |
| ARL of exceptional values | — (golden images) | An infinite, NaN or huge (±MAX) ARL operand makes A0-relative constant reads return zero; denormals and ±0 give A0 = 0 | a: Vertex_shader_exceptional_ILU ARL matches | vertex_shader_exceptional_value_tests.cpp |
| Vertex-program float rounding (xqemu #78) | — | The NV2A adder truncates the smaller addend to a 2^-28 window and rounds differently from IEEE | a: MUL / ADD / MAD / DP3 / DPH / DP4 truncate the exact product to 24 bits, align the terms of a sum to the largest one in a 2^-28 window (no sticky bit), add exactly and truncate; infinities, NaNs and denormals take the IEEE path. OpRounding_* 11/11 on Intel (0/11 before); no other page of the suite changed. The fixed-function transform still rounds to nearest | vertex_shader_rounding_tests.cpp |
| Comparisons, MIN / MAX, NaN, overflow | — (golden images) | SLT / SGE compare the operands' bits in sign-magnitude order, a total order: SGE(NaN, NaN) = 1, -0 < +0 < denormals. MIN / MAX select an operand in the same order (MAX(1.5, NaN) = NaN, MIN(1.5, -qNaN) = -qNaN, MAX(-0, +0) = +0). Arithmetic (MUL, ADD, MAD, DP*, RCP, RSQ, RCC, ...) returns the canonical NaN 0x7FFFFFFF for any NaN result, inf - inf included. Finite results don't overflow to infinity: they saturate at ±MAX (MUL MAX·2, ADD MAX + MAX). Denormal results flush to zero (signed for products), and denormal operands count as zero in products | a. Vertex_shader_exceptional_MAC 0 → 22/22, _ILU 1 → 19/53 (RCC of -inf is -2^-64: W_param rcc_w_zero_inf__z-inf mismatch → close). EXPP / LOGP's reduced-precision z and LIT's power: next row | vertex_shader_exceptional_value_tests.cpp |
| EXP / LOG z and LIT's power (ILU tables) | — (golden images, nxdk_pgraph_tests ILU precision pages) | EXP.z = 2^floor(x) × E(frac): the fraction truncated to 13 bits, a 5-bit index into a 33-entry table and an 8-bit linear interpolation between neighbours (EXPP(-1.5).z = 0x3EB50600). LOG.z = the exponent plus a 33-entry table interpolated the same way, computed exactly and then truncated toward zero. LIT.z = EXP(w × LOG(y)) through the same tables. EXP.y of a negative integer is 0 | a: `ilu_expp_table` / `ilu_logp_table` in nv2a_vsh.glsl. Vertex_shader_ILU_precision 3 → 10/13, Vertex_shader_exceptional_ILU 35 → 51/53 on Intel; no other page changed verdict. Still wrong: RCP / RSQ precision (3 pages; no truncation rule tried fits all of them), and 2 exceptional_ILU pages, not analysed yet | vertex_shader_ilu_precision_tests.cpp, vertex_shader_exceptional_value_tests.cpp |
| LAUNCH_TRANSFORM_PROGRAM | 9d2d8691b5 | State shaders write constants | a | — |
| Specular enable for programs | 672e9cd553; vsh.c | With `SPECULAR_ENABLE` off, D1/B1 = (0,0,0,1) for programs too; without ALPHA_FROM_MATERIAL_SPECULAR, D1.a = 1 | a (2c76792), also fixed function without SEPARATE_SPECULAR (D0 += lit specular, D1 = vertex specular). With SPECULAR_ENABLE off the fixed function still adds the lit specular to D0 (Lighting_control FF_*NoSpec now equal to their SPECULAR_ENABLE pages). Fixed-function back side (Specular_back): with lighting off, the back colours are (0, 0, 0, 1), not the vertex back colours (ControlFlagsLightDisable_FF); without SEPARATE_SPECULAR both sides pass the *front* vertex specular through (ControlFlagsNoLight_FF). The ControlFlags_FF quads were the light direction (see the specular power row). Specular 15/22, Specular_back 7/17 on Intel. Still wrong: the SpecParams_FF_Pow0_1 / Pow1_0 / Pow2_0 / InvMechAssault highlights (5–15 % off in both directions, low powers only), and the ControlFlags*_VS pages, whose golden quads are the fixed function's lit colours (see "Needs hardware") | specular_tests.cpp |

### Fixed-function T&L

| Fix | xemu commit / issue | Hardware behaviour | Xermu | Test |
|---|---|---|---|---|
| Specular power | 5c516ff05f, #3075 | pf = (N·H + L) / (M·N·H + N) from `SET_SPECULAR_PARAMS` (patent US6417851) | a (2c76792). An infinite light's direction is used as given, **not normalised** (xemu normalises): Specular ControlFlags_FF's (1, 0, 1) light is √2 brighter on hardware, 65k bad pixels → 227. **Two triplets:** SET_SPECULAR_PARAMS holds six values; the second triplet approximates half the first's power. A half vector the light unit builds per vertex (local lights) is evaluated as (N·H)² / (H·H) with the second triplet, i.e. cos² at half the power, as if H were never normalised; infinite lights use the first triplet on N·(LIGHT_HALF_VECTOR). The factor is **not clamped at 0**: a negative denominator (N·H past the pole, e.g. unnormalised normals) gives a negative factor that takes light off the sum; only N·H ≤ −L and N·L ≤ 0 give 0 (xemu zeroes a negative denominator). Intel: SpecParams_FF_* 13/13 (Specular), Specular_back 12/13 (Pow2_0 keeps ~40 core pixels), Lighting_accumulation 10/10, Lighting_control 32/32 | specular_tests.cpp |
| Spot falloff | 136fa4fac9, #3077 | s = spotDir·VP + w; factor = clamp((s + L) / (M·s + N), 0, 1) for s > −L | a (2c76792). A zero denominator gives an **infinite** factor (xemu: 1), and the light unit's products follow 0 · Inf = 0: FoFixed (0, 0, 0) and AtFixed (0, 0, 0) (attenuation 1/0) saturate exactly the light colour components that are not 0 (78k core pixels → 9k / 16k). A zero denominator saturates inside the inner cone (s ≥ 1) too (FoFixed (0, 0, 0)); otherwise s ≥ 1 gives 1 (the steep D3D falloffs turn their denominator negative just past s = 1). Lighting_spotlight 23/24 (the falloff-ring pages were the pixel centre); AtFixed (0, 0, 0) still lights a wider disc than hardware (see "Needs hardware") | lighting_spotlight_tests.cpp |
| Light range | 34ed0f75de | Local lights contribute only for d ≤ `LOCAL_RANGE` | a (2c76792); Lighting_range 3/3 with the pixel centre (the 600–800 pixels were the range boundary half a pixel off) | lighting_range_tests.cpp |
| Local eye | 679f6d06bd | `LIGHT_CONTROL` LOCALEYE: VP_eye from `SET_EYE_POSITION`, also for the half vector of infinite lights | a (2c76792); Lighting_control 32/32: the twelve pages without SEPARATE_SPECULAR (and the NoSpec ones) were the negative specular factor added to the diffuse (see the specular power row) | lighting_control_tests.cpp |
| Material colour sources | 04f12b57d0, fcd3764cce | Light ambient is scaled by the vertex colour when the ambient source is a vertex colour; scene ambient is rebuilt when both ambient and emission come from vertex colours. The back side takes its sources from `SET_COLOR_MATERIAL` [15:8], from the front vertex colours | a (2c76792): Material_color_source 28/28, Lighting_normals 28/28. Back sources [15:8], and the back light colours, back scene ambient / material and SET_SPECULAR_PARAMS_BACK are versioned per draw (they were read live, the batch's last value): Lighting_Two_Sided 1 → 4/4 (TwoSidedLighting's ~970 pixels were the pixel centre: pixel-identical now). Lighting_accumulation 10/10: Point-2/4/5's off-axis point-light specular was the second specular triplet (see the specular power row) | material_color_source_tests.cpp, lighting_two_sided_tests.cpp |
| Texgen view model | 5c59ae22e4, #3086 | INFINITE_VIEWER: sphere map / reflection use a constant eye vector (xemu: (0, 0, 1)) | a (2c76792), xemu's (0, 0, 1). Texgen 10/10 (the two NormalMap pages are not produced by this suite build); Texgen_normal_map 15/27: MatrixOff / Shift*Minus sample outside [0, 1], i.e. the border colour (texture side, see the border rows) | texgen_tests.cpp, texgen_normal_map_tests.cpp |
| Texgen R / Q plane order | 4cff9c27f3 | A transform-context slot swap | a: reads the method registers in S, T, R, Q order | texgen_tests.cpp |
| Skinning modes | f3b7fefde4, c331854c55 | 1 = 2G, 2 = 2, ... ; G modes generate the last weight | a | — |
| Invalid w and viewport offset | f54b207812, 854a001063, 63cb75ce84; vsh-ff.c | w is clamped away from 0 and Inf, keeping its sign, **before** the viewport. The fixed function adds SET_VIEWPORT_OFFSET after the w divide (the composite matrix carries the viewport scale only), as xemu's vsh-ff.c | a (aee6a8e; the offset with the 1/16 truncation of the subpixel row): ±[2^-64, 2^64] for fixed function and programs. W_param 44 → 78 of 110 on Intel (by cmp3, core ≤ 20). An infinite screen position (RCC's 2^64 times a large x) is drawn as a far finite one (±2^40) instead of dropping the triangle: rcc_w_zero_inf 7 pages match. With the linear interpolation row below, W_param 89 / 110. Still open: ff_w_zero_inf with a w of ±0 / ±1e-37 / ±Inf (the hardware draws the 2^-64 corner's quad as a band towards the bottom right; Xermu's finite but huge x / w is placed differently), prog_w_zero_inf -0 / tiny, and the "_tex_persp" w_gaps / w_neg_strip pages, where w ≤ 0 corners are behind the eye for Vulkan's clipper but drawn by the NV2A (see "Needs hardware"). Adding the offset alone (without the truncation) shifted every D3D fixed-function draw by its 0.53125 | w_param_tests.cpp |
| Fog: curves and ABS modes | vsh.c; golden images | Golden fit (Fog_param, Fog_exceptional_value): EXP 2^(16(t + b − 1.5)), EXP_ABS 2^(−16\|t + b − 1.5\|), EXP2 / EXP2_ABS 2^(−32(t + b − 1.5)²), LINEAR b + t − 1, LINEAR_ABS b + \|d\|·scale − 1, with t = d·scale. xemu instead adds the bias outside the exponential and takes abs of the factor | a (aee6a8e), verified on Intel: Fog_param 54/54. The factor is clamped to [0, 1] before the NaN / infinity constant is mixed in (an infinite EXP factor made it NaN) | fog_tests.cpp, fog_param_tests.cpp |
| Fog: clamping | 634577c753, db8d27b9f4, #2474 #2412 #2200 #632 | The [0, 1] clamp is **per pixel**, and so is the curve: hardware evaluates it on the interpolated distance (interpolating the factor, as xemu, leaves ~0.05 too little fog inside large EXP triangles; Fog_vsh). Infinite t and a NaN factor give mode-dependent constants | a (aee6a8e): Fog_vsh and Fog_inf_coord 6/6 up to edge pixels. Fog_exceptional_value 96/96 on Intel: a NaN distance stays NaN times a multiplier of 0, an infinite one times 0 is 0 for the EXP modes but NaN for LINEAR / LINEAR_ABS. With multiplier 0, x = b − 1.5 holds: b = 1 gives 2^-8, which the hardware shows as no fog at all (Xermu: 1 LSB off) | fog_tests.cpp, fog_exceptional_value_tests.cpp |
| Fog off | vsh.c | With fog off, the FOG register alpha is still oFog.x | c: Xermu forces 1.0 | fog_tests.cpp |
| Fog generator with programs | — (golden images) | A vertex program uses oFog.x, but with the RADIAL generator the distance is huge: fully fogged in every mode | a: FLT_MAX for RADIAL; Fog_gen 60/60 on Intel. The fixed-function SPEC_ALPHA LINEAR / LINEAR_ABS pages ("0.05 more fogged") were a half-pixel shift of the gradient: they match with the viewport offset and pixel centre (subpixel row) | fog_gen_tests.cpp |
| Fog distance and eye w | — (golden images) | Planar / radial fog use the eye position after its w divide: scaling the model view (eye w = k) or the vertex w leaves the fog unchanged. xemu ignores the eye w | a (aee6a8e); Intel: Fog_eye_space_W 34/36. The divide is a multiply by 1/w with 0 · x = 0 (eye (0, 0, 0, 0): distance 0); RADIAL is r² · rsq(r²), 0 when r² is infinite (eye w 0). Still wrong: ABS_PLANAR with eye w −1e-6 (hardware: unfogged, as if the sign of w survived the abs, while MVScale k = −1 keeps \|d\|) | fog_eye_space_w_tests.cpp |
| Point params | febb54bd4d, #2378 (Stolen) | Size clamped to [min(p7, 63.875), min(p3 + min, 63.875)] | a (03b8d57); Point_params 24/25 with the pixel centre (the SmoothOn pages were edges); Detailed_FF still differs in ~450 interior pixels (open) | point_params_tests.cpp |
| SET_POINT_SIZE | aa496f863f, #1913 | Without point params, programs also use SET_POINT_SIZE (not oPts); values > 0x1FF are ignored | a (03b8d57); Point_size 22/22 | point_size_tests.cpp |
| SET_POINT_SIZE inside BEGIN/END | e0f44c1cb9, #3173 | Ignored | a (03b8d57); Point_size 22/22 | point_size_tests.cpp |

### Rasterisation, clipping, primitives

| Fix | xemu commit / issue | Hardware behaviour | Xermu | Test |
|---|---|---|---|---|
| Subpixel precision and pixel centre | 11dcae01b9, a316d74872 | Screen x, y snap to 4 fractional bits by **truncation**, after the fixed function's SET_VIEWPORT_OFFSET (see the invalid-w row). Pixel centres are at n + 0.5 (Vulkan's), so D3D's sub-pixel offset 0.53125 truncates to 0.5 and puts its integer-aligned edges exactly on pixel centres, decided by the top-left rule | a: the vertex shader truncates x, y to 1/16 for programs and the fixed function. Golden (Intel), against main: Combiner Independence / Mux / ColorAlphaIndependence 564 / 1534 / 745 → 0 bad pixels, the checkerboard pages at or below main (TextureDestination 7354 → 5818); Depth Clamp 8 → 40 of 40, Material alpha 2 → 24 of 24, Point sprite 4 → 5 of 5, Point params 22 → 24 of 25, Lighting spotlight 17 → 22, Lighting control 16 → 20, Specular 10 → 14, Specular back 2 → 4, Lighting range 1 → 3, Fog gen 58 → 60, Texture render target 40 → 42; Texture format unchanged (52 identical). **Tie rule:** where an attribute's value at a pixel centre falls exactly on a texel boundary (D3D's unprojected checkerboards, texel n at pixel n), the hardware picks one side per triangle in y (not modelled) and the larger texel in x. Xermu evaluates attributes exactly at the pixel centres and makes point-sampled y ties of interpolated coordinates take the larger texel (up to 1/2048 of the coordinate's change per pixel, at most 1/2048 texel, below the boundary counts as on it: Vulkan's interpolation rounding scales with that change, and a coordinate constant over the primitive, as on Texgen normal map's flat faces, gets no tie; not for bump / dot-product computed coordinates). This replaced a 1/128 pixel nudge of fixed-function vertices, which moved every attribute (Pixel shader DotZW and BumpEnvMap BAD → ok, the Combiner and Point params pages unchanged); see "Needs hardware" | three_d_primitive_tests.cpp (ProjAdjacentGeometry) |
| Perspective-correct interpolation | — (golden images) | `CONTROL0` TEXTURE_PERSPECTIVE_ENABLE [20] off interpolates **every** attribute, the colours too, linearly in screen space; the w-buffer still stores w | a: the vertex shader draws with w = 1 and passes 1 / w in a noperspective varying for the fragment shader's w-buffer and polygon offset. W_param 78 → 83 / 110: ff_w_zero bitri / quad, w_gaps, w_pos_strip and w_neg_strip (their pages without "_tex_persp") match | w_param_tests.cpp |
| Top-left fill rule | 11dcae01b9 | Top-left | a: Vulkan with y down is top-left | — |
| ZMIN_MAX_CONTROL | 875c0659d6, b3fc80b3a8, 191f927517 | `ZCLAMP_EN` [7:4]: CULL discards outside [CLIP_MIN, CLIP_MAX], CLAMP clamps to it, per pixel, in zeta units (w with w-buffering). `CULL_NEAR_FAR_EN` [0]: a primitive whose vertices all lie before CLIP_MIN or all beyond it (screen z, also with w-buffering) is culled whole. `CULL_IGNORE_W` [8] changes no golden page | a where the device has `depthClamp` (else Vulkan clips the normalised z, as before): no Vulkan depth clipping; the fragment shader culls or clamps, the vertex shader culls near / far primitives | ZMinMaxControl 1 match / 4 close / 28 mismatch → 1 / 16 / 16 (all Ctrl_* close; CtrlFixed_* keep fixed-function edge pixels); W buffering (59-page subset) 16 / 6 / 96 → 24 / 20 / 74; Depth Clamp depth_equal_WBuf mean 39.8 → 0.13. Depth Clamp 40/40 by cmp3; its ~500 residual pixels per page are one checker row of the perspective floor (row 304: the texel boundary falls between rows 303 / 304 in Xermu, 304 / 305 on hardware) plus single boundary pixels, a texture-coordinate interpolation tie at float precision, not the clamp |
| Polygon fill mode | b2ded13f6b, 594f787343 | LINE / POINT fill; strip and fan inner edges are drawn twice | a: each polygon's edges / corners as line / point quads; facing (culling, two-sided colours) from the polygon; POINT fill draws sprites | Shade model ProgLM_* (mean 11–38 → < 1) |
| Flat shading | 4132845336, b2ded13f6b, 36e4772996 | `SET_SHADE_MODE` FLAT: the colours (D0, D1, B0, B1) of the provoking vertex (`SET_PROVOKING_VERTEX`): triangles / strips their first or last vertex, fans never the hub, polygons their first vertex and quads / quad strips their last either way; lines in LINE fill mode their own end | a: the vertex shader transforms the provoking vertex too | Shade model (flat pages mean 4–39 → < 1; QuadStrip pages: the strip's diagonal is 1–2) |
| Window clip | 2497e2d7c4, 910dadc5ab, ebcc77c6c8, 989dbcc76d | Up to 8 window-clip rectangles (inclusive min [11:0], max [27:16]), inclusive or exclusive (`SET_WINDOW_CLIP_TYPE`); writing rectangle i sets i..7 | a | Window clip (8 → 92/92 match) |
| Surface clip as scissor | 860bccb722 | The clip origin applies | a: stores only inside the clip rectangle | surface_clip (likely) |
| Line / polygon smoothing | a34cab69dd | AA lines and polygons | **b** (low) | antialiasing (likely) |
| ANTI_ALIASING_CONTROL (0x1D7C) | 5cd1e3cbca, bb05a4f181, #1162 | Sample mask / alpha-to-coverage control | **b**: ignored (now kept in the vertex state for the fragment shader); no golden page isolates it | three_d_primitive_tests.cpp |
| Empty BEGIN/END | 546fe068de, 3eff3370f6 | No-op | a | degenerate_begin_end_tests.cpp |

### Depth, stencil, zeta

| Fix | xemu commit / issue | Hardware behaviour | Xermu | Test |
|---|---|---|---|---|
| Depth interpolation precision | d6cb7536a2, #2041 (Riddick), #2191 (Battlefront II) | z interpolated precisely in zeta units, then **floored** | partly: `uint()` floors, but z comes from the driver-interpolated, normalised `gl_FragCoord.z` × range (fp32, ±1 LSB at 24 bits, vendor-dependent) | — |
| Polygon offset | d6cb7536a2 | `POLY_OFFSET_{POINT,LINE,FILL}_ENABLE` per the polygon's fill mode, `POLYGON_OFFSET_SCALE_FACTOR / BIAS`; slope term; in w mode scaled by w² | a: bias + factor × max(\|dz/dx\|, \|dz/dy\|) from the derivatives, polygons only (as xemu). **W mode:** the slope is constant per triangle: w(R)² · max(\|d(1/w)/dx\|, \|d(1/w)/dy\|), the w gradient at one reference point R (not the plane through the vertex w values, which gives the same slope for both triangles of the W buffering quads). R is the lower right corner of the triangle's first pixel: its first row of pixel centres inside the window clip, at the end of that row nearer the top vertex. The vertex shader transforms the triangle's other two vertices for it (only for w-buffered draws with POLY_OFFSET_FILL and a non-zero factor) and passes the slope flat. Golden W buffering *_ZS1 (Z = w + 65536 · slope printed on the page): RoofQuad / WallQuad / FloorQuad / LargeZ within 1–5 units of offsets of 2^12..2^18 (16D, 16F, 24D checked; Xermu printed 0xFFFF / 0xFFFFFF before). Clip* and TriH / TriV still differ: their R lies on a 4-pixel grid (see "Needs hardware") | Depth Clamp depth_equal_*; W buffering *_ZS1 (the Z values printed on the page) |
| W-buffer depth | 798ad30819 | Perspective-correct w stored in zeta units | a: `1 / gl_FragCoord.w` (the TEXTURE_PERSPECTIVE_ENABLE-off path: a noperspective 1 / w). W buffering, all 265 pages on main cc01ebd: 449 / 530 images (colour + _ZB) ok by cmp3; compare.py match / close / mismatch 102 / 76 / 352, the mismatches being mostly the printed Z text. What is left: Z-buffer 24-bit pages one LSB low (ZBuf24D FloorQuad / WallQuad / RoofQuad: `gl_FragCoord.z` × range in fp32, floored; LargeZ shows 0xFFFF57 / 58 where hardware keeps 0xFFFF56 for z 16777046 → 16777047), LineStrip one sample where hardware wrote nothing (line end coverage), and the ZS1 Clip* / TriH / TriV reference point (see "Needs hardware"). Exact depth for vertex programs: the triangle's first vertex gives a reference z (floored, flat) and each vertex passes its z minus that (noperspective); the fragment shader adds the integer part and the floored remainder. Measured: ZBuf24D *_V1_* pages (with their _ZB dumps) 73 → 80 of 96 ok, LargeZ and FloorQuad / WallQuad ZS0 print the golden Z, no page from ok to BAD; Texture shadow comparator 24-bit pages unchanged (identical); the FF regression groups pixel-identical. Not applied to the fixed function: its own screen z prints 1–2 low (FloorQuad_V0), and exact interpolation moved those pages further off. Costs one more vertex transform for two of three vertices of each program-drawn triangle with a fixed-point Z-buffer (performance not measured) | W buffering |
| Float zeta | 0cdcdde70c, 1c6e75885c, #322, #60 | `CONTROL0` Z_FORMAT [12] float for Z16 (e4m12, bias 7, max 511.9375) / Z24S8 (fp32 >> 7) | a: depths are encoded (truncated) and compared as their bits | Texture format DepthFmt_*_FLOAT, Texture shadow comparator *F16f* |
| Invalid depth function | 9732026aca | Values outside 0x200..0x207 are ignored (the old one stays) | a: the parser drops the method | — |
| Clear ignores masks | 440f4c53ec | CLEAR_SURFACE ignores the colour and depth masks | a: uses the clear flags only | clear (likely) |
| Clear of X1A7 / X8 formats | 5c6c5501c7, #2426 #2427 | The clear forces the X bits (X8: the alpha byte, X1A7: bit 31, X1R5G5B5: bit 15) to 0 (Z) or 1 (O). 16-bit formats take the value's low 16 bits as they are (already in the surface format) | a (196ce29; 32-bit X bits 0ded88a) | Clear SCF_* / SFC_* (32/32) |

### Blending, surfaces, colour output

| Fix | xemu commit / issue | Hardware behaviour | Xermu | Test |
|---|---|---|---|---|
| Alpha test on the rounded value | f701573d44 | `round(a × 255)` compared with the 8-bit reference | a | alpha_func (likely) |
| Vertex colour precision | — (golden images) | A vertex program's colour outputs (oD0 / oD1 / oB0 / oB1) reach the rasteriser rounded to 8 bits: Alpha_func's 0.495 → 0.505 alpha ramp passes EQUAL 0x7F exactly where 126 → 129 interpolates to [126.5, 127.5) | a: the vertex shader rounds a program's colours. Alpha_func 12 → 14 / 16 (Equal / NotEqual keep a 1–2 pixel boundary offset). Rounding the fixed function's lit colours too moved Shade_model Fixed_*_Smooth gradients away from golden (while the Specular pages came closer), so it is left out (see "Needs hardware") | alpha_func_tests.cpp |
| Unknown blend factor / equation / front face | 21718399f2, 5622af4981, dcad9d62b3 | The method is discarded and the old state stays | c: unknown values map to defaults | — |
| Surface formats B8 (9), G8B8 (0xA) | — | 1 and 2 bytes per pixel: B8 holds blue, G8B8 green (high) and blue (low) | a | Surface format Fmt_B8 match, Fmt_G8B8 close (mean 5.3 / 9.9 → 0) |
| X8 / X1A7 alpha on store | 6e2446e91b, 5c6c5501c7 | Z / O variants write 0 / 1, but only in the pixels drawn: pixels no draw touched keep their memory | a (0ded88a; drawn mask): formats without stored alpha (X1R5G5B5, R5G6B5, X8R8G8B8, B8, G8B8) mark drawn pixels in the render target's alpha, which the blender reads as one; the store writes exactly those. X1A7 keeps a real alpha, so there the store skips unchanged pixels | Surface format (3 → 5 match; X1R5G5B5_O mean 30.7 → 1.2) |
| 16-bit surface quantisation | — (golden images) | With `DITHER_ENABLE` off, R5G6B5 / X1R5G5B5 keep the top bits of the 8-bit colour (truncation, not rounding). When blending, the blender sees the source colour with the bits below the surface depth cleared (`c & 0xF8`, green `& 0xFC` in R5G6B5), blends in 8 bits with rounding, then truncates. 32-bit surfaces blend the full colour, round(c·a / 255) | a | Surface format: R5G6B5 mean 0.97 → 0, X1R5G5B5_Z 0.86 → 0 (match), X1R5G5B5_O 1.22 → 0 (close; with the drawn mask, pixels drawn with colour 0 get the X bit) |
| Dithering | — | `DITHER_ENABLE` on 16-bit surfaces | c: Xermu truncates, as with dithering off; no golden page enables it; xemu relies on GL_DITHER | — |
| Logic op | — | `SET_LOGIC_OP_ENABLE` | c: neither emulator implements it | — |
| Gamma ramp | 69ceec4446, #2955 (Terminator 3) | The PRMDIO / PUSERDAC palette applies at scanout | a: PRMDIO 0x3C7–0x3C9 ports; scanout passes the framebuffer (not the overlay, whose colour key compares the raw value) through it once the guest wrote it | — (scanout, not in the test images) |

### PFIFO / pusher, vertex input, reports, PVIDEO

| Fix | xemu commit / issue | Hardware behaviour | Xermu | Test |
|---|---|---|---|---|
| SET_VERTEX_DATA2S / 4S | 47452495c0, 01c2f0fa74 | Raw s16 → float (not normalised) | a | set_vertex_data (likely) |
| 0-stride attributes | 6f507c80af | Only the first element is used | a: `vertex × 0` | zero_stride (likely) |
| Inline array alignment | 1c6f85cdd9, #104 | Attributes padded to a dword | a | — |
| Unaligned array data | 2f910eeacf | Allowed, at any byte alignment | a: 16-bit components at odd addresses too (Turok Evolution's skinned menu meshes: stride 27, S32K positions and bone indices; read with the odd byte dropped, the panels exploded into huge stretched polygons) | — |
| Fewer than 4 byte components | — | A UB_D3D / UB_OGL attribute of 1–3 components fills the rest with (0, 0, 1) (assumed: GL’s defaults, which xemu gets from glVertexAttribPointer; not checked on hardware) | a: it took the bytes that follow (the next attribute) | — |
| DRAW_ARRAYS mixed with ARRAY_ELEMENT | 88409a92bf, baa7e914fb | Allowed within one BEGIN/END | c | — |
| M2MF (class 0x39) | — | Memory-to-memory copy (OFFSET_IN / OUT, PITCH, LINE_LENGTH / COUNT, FORMAT, BUFFER_NOTIFY) | **b**: not implemented; neither nxdk_pgraph_tests nor pbkit uses it and no title has been seen to, so it waits for one | — |
| Reports / occlusion | 80fda910b1, d47fef9467 | ZPASS count per sample | a | — |
| PTIMER alarm / rounding | d73326b621, 75650bd8cd | Alarm interrupt; exact numerator / denominator | a | — |
| PVIDEO colour key | 6b821d2062, fe030fdac9, 1fb9e050a4, #2421 | Key on R8G8B8, ignoring alpha | a | pvideo_tests.cpp |
| PVIDEO POINT_IN fixed point | c700b2a647, #2432 | s 12.4 [14:0], t 12.3 [31:17] | a | pvideo_tests.cpp |
| PVIDEO SIZE_IN > SIZE_OUT, ds_dx / dt_dy, STOP | a675666051, f29c2ff42c, ea0a906707 | Crop, scale, stop value | a | pvideo_tests.cpp |
| Surface as vertex array (CPU-visible writeback) | 25e1ee2fd5 | Rendered data read back as vertices | c: needs a test of the dirty / writeback path | surface_as_vertex_array_tests.cpp |
| Swizzled texture / linear surface aliasing | f7ec4e668b, #2036 | Render to a linear surface, then sample it as swizzled | a: textures are read from RAM, and RenderTextureClearLoop(_UnchangedRegs) match | texture_render_target_tests.cpp |
| Render target through its DMA object | — | The surface address is the colour / zeta DMA object's base + the offset; render to texture switches both, one method at a time | a (196ce29): SET_CONTEXT_DMA_COLOR / _ZETA end the batch like the surface offsets | Clear SCF_* |
| Sampling the surface being drawn | — | A draw may sample what earlier draws rendered to the same surface (render to a texture, then read it back without a surface change) | a (196ce29): such a draw ends the batch, so the surface is in RAM | Texture render update in place |
| Swizzled surface with a stale clip | — | Direct3D and pbkit leave the clip at the framebuffer's size when they switch to a swizzled surface; its rectangle is the clip limited to the swizzled size | a (1c958d4) | Texture render target (mean 33 → 0.3) |

## Likely-wrong items in Xermu, ranked

Ranked by visibility × how often titles hit the case. The first four are cheap.

1. **Fog factor.** Fixed in aee6a8e: the curve is evaluated per pixel on the
   interpolated scaled distance, with the curves fitted to the golden images
   (the bias sits inside the exponential; EXP_ABS takes abs of the exponent,
   LINEAR_ABS of the distance), see the fog rows above. xemu's formulas
   differ. Verified on Intel: Fog_vsh / Fog_inf_coord 6/6, Fog_param 54/54,
   Fog_exceptional_value 96/96, Fog_gen 58/60, Fog_eye_space_W 34/36.
2. **Polygon offset.** *(Done.)* Bias and slope offset in zeta units,
   the slope from `dFdx` / `dFdy` of the depth (w mode: of 1/w, times w²).
   Test: Depth Clamp depth_equal_*.
3. **Point sprites.** Done in 03b8d57 (coordinate 3 only, SET_POINT_SIZE
   rules, point-params clamp); Point_size 22/22, Point_params 24/25,
   Point_sprite 5/5. Polygons in POINT fill mode draw sprites too. Tests: `point_sprite_tests.cpp` and the
   Point_size suite.
4. **Default stage output and r0.a.** *(Done: 298c3c0.)* A stage in mode NONE should give
   (0,0,0,1), and r0.a should start at 1.0 when stage 0 is NONE. This affects
   every combiner setup that reads an unused texture's alpha or r0.a.
   One-line fix in `texture_stages()` / `main()`. Test: the pixel-shader and
   combiner suites.
5. **ZMIN_MAX_CONTROL clamp vs cull.** *(Done where the device has
   `depthClamp`.)* The pipeline enables depth clamping, so Vulkan no longer
   clips at the depth range; the fragment shader culls (ZCLAMP_EN CULL) or
   clamps (CLAMP) at [CLIP_MIN, CLIP_MAX] in zeta units, w with
   w-buffering. Fragments inside the range keep `gl_FragCoord.z`, so
   frames that never left the range are unchanged. Without the feature
   (or with `XERMU_VK_DISABLE=depthclamp`) Vulkan clips as before. Tests:
   ZMinMaxControl, Depth Clamp.
6. **SPECULAR_ENABLE / ALPHA_FROM_MATERIAL_SPECULAR for vertex programs**,
   and NaN colour outputs turning into 1.0. Done in 2c76792; only the
   Specular / Specular_back ControlFlags*_VS pages remain (see "Needs
   hardware").
7. **Fixed-function lighting model.** Done in 2c76792 after xemu's `vsh-ff.c`:
   SPECULAR_PARAMS power, spot falloff, LOCAL_RANGE, light ambient times the
   vertex colour source, LOCALEYE with SET_EYE_POSITION, texgen
   INFINITE_VIEWER, and the two SET_SPECULAR_PARAMS triplets. Golden
   results in the rows above: Material_color_source, Lighting_normals,
   Texgen, range, control, accumulation and two-sided pages match; the
   spotlight (0, 0, 0) pages remain.
8. **Texture borders.** *(Done.)* Address mode 4 samples the border
   colour; BORDER_SOURCE texture levels are stored padded with their 4-texel
   border. Test: Texture border (3D pages match).
9. **Texture colour key.** *(Done.)* Per stage, per texel before filtering.
   Test: Color key.
10. **Texture / mode dimension mismatches.** *(Done, as xemu's remaps.)*
    Tests: Texture 2D as cubemap, Texture 3D as 2D.
11. **Float zeta formats and float depth texture compares.** *(Done.)*
    Test: Texture format DepthFmt_*_FLOAT, Texture shadow comparator.
12. **Vertex program output carryover and the oFog write mask.** *(Done:
    see the carryover rows.)* An unwritten oFog keeps the value of the vertex
    six before it (seen in FIFA, Sensible Soccer, American Chopper 2), and
    oFog.x takes the most significant written component. Tests:
    `fog_carryover_tests.cpp`, `fog_tests.cpp` (Fog_coord_vec4).
13. **Raster precision.**
    - Positions snap to 1/16 pixel by truncation, after the fixed
      function's viewport offset (done: see the subpixel row).
    - Depth should be interpolated in zeta units, not as `gl_FragCoord.z` ×
      range, which loses about 1 LSB at 24 bits and varies by vendor.
    - The fixed-function w should be clamped away from 0 and Inf with its sign
      kept, not replaced by 1 (done in aee6a8e).

    Test: `three_d_primitive_tests.cpp` (ProjAdjacentGeometry_*) and w_param.
14. **Missing raster features.** Flat shading, the LINE / POINT fill modes
    and window clip are done (Shade model, Window clip). Left: line and
    polygon smoothing, ANTI_ALIASING_CONTROL.
15. **Smaller format and surface gaps.** *(Done.)* YUV textures 0x24 / 0x25,
    B8 and G8B8 render targets, the scanout gamma ramp, invalid depth
    functions; also A8 and YB16YA16 texels (Texture format).
16. **To confirm with a test (status c).** Combiner write order when AB and
    CD target one register, or blue-to-alpha meets an alpha-portion write
    (Xermu and xemu disagree; no golden page tells them apart, so Xermu's
    order stays). The FOG register when fog is off. Anisotropy. Dithering
    of 16-bit surfaces (their rounding is done: truncation, see the
    quantisation row).

The best follow-up for all of these is the golden-image comparison: every
item marked with a test above should show as a diff in that suite before and
after the fix.

## Needs hardware

Cases the existing golden images can't settle. Each entry gives the question,
why no `nxdk_pgraph_tests` page answers it, and what a new test would have to
render. The list is meant to become new tests for abaire's repository.

- **Combiner: AB and CD output to the same register.** *Question:* when a
  general combiner stage sends its AB and CD products to one register, which
  write wins? xemu writes AB, then CD (CD wins); Xermu writes CD, then AB.
  *Why open:* no golden page sends AB and CD to one register. *Test:* one
  stage with AB = (1, 0, 0) and CD = (0, 1, 0), both written to r0, SUM
  discarded, final combiner outputting r0. The result is red or green.
- **Combiner: blue-to-alpha vs the alpha portion's write.** *Question:* when
  the RGB portion's AB_BLUE_TO_ALPHA (or CD_) is set and the alpha portion
  writes the same register's alpha, which alpha survives? *Why open:*
  Combiner AlphaFromBlue discards the alpha portion's outputs. *Test:* RGB
  portion AB = (0, 0, 1) with blue-to-alpha into r0; alpha portion writes 0.25
  to r0.a; the final combiner outputs r0.a as grey. The result is 1.0 or
  0.25.
- **ANTI_ALIASING_CONTROL (0x1D7C).** *Question:* what do its enable,
  alpha-to-coverage, alpha-to-one and sample-mask fields do on 1x and on
  multisampled (2x1, 2x2) surfaces? *Why open:* no golden page isolates
  its fields (Xermu keeps the value but ignores it). *Test:* per field, a quad with an
  alpha gradient on a 2x2 surface, then the surface sampled 1:1 into the
  framebuffer (so the samples show), for sample masks 0x1, 0x3, 0xF and
  alpha-to-coverage on and off.
- **16-bit dithering.** *Question:* with SET_DITHER_ENABLE on, how does the
  NV2A dither R5G6B5 / X1R5G5B5 writes (matrix size, pattern, whether the
  blender input or only the store is dithered)? With it off, the store
  truncates and the blender sees the source with its low bits cleared
  (Surface format pages). *Why open:* nxdk_pgraph_tests never enables
  dithering (pbkit writes 0). *Test:* the Surface format R5G6B5 and X1R5G5B5
  pages with dithering on: a horizontal 0..255 ramp per channel into the
  16-bit surface, read back raw as in the existing pages (a 4x4 or 2x2
  pattern shows directly in the stored words), once opaque and once blended.
- **Destination expansion of 16-bit surfaces when blending.** *Question:*
  when blending onto R5G6B5 / X1R5G5B5, is the stored 5 / 6-bit destination
  expanded by bit replication (Xermu) or with zero low bits (as the source)?
  *Why open:* the blended Surface format quads draw over a zeroed surface.
  *Test:* clear a 16-bit surface to a mid grey (e.g. 0x7BEF), then blend a
  quad with ONE / ONE (source 0) or ZERO / ONE and with DST_COLOR factors,
  reading the raw words back.

- **W-buffer polygon offset: the slope's reference point.** *Question:*
  where exactly does the NV2A evaluate the w gradient that scales the
  w-buffer polygon offset? *Why open:* the W buffering *_ZS1 pages fit
  w(R)² · |∇(1/w)| with R found from the printed Z: (x, 1) and (151, y)
  for the unclipped quads' first triangles, (·, 367) and (637, ·) for the
  second (the lower right corner of the first pixel, at the end of the
  first row nearer the top vertex, which Xermu models). But TriH gives
  R.y = 3.0 for top vertices on rows 0, 1, 2 and 3 alike (the next
  triangles repeat it 4 rows lower), TriV R.x = 165.0 for top vertices in
  columns 160..163, ClipF-150-032 / -224 R.y = 35 / 227 and ClipW-261
  R.x = 261: a 4 × 4 tile grid whose offset in x and y no single rule
  fits with the quads. *Test:* the w-buffer ZS1 setup (factor 65536,
  bias 0, w from 58 at one edge to 325 at the other) with one small
  triangle per page whose top vertex steps through the 16 positions of a
  4 × 4 tile, in x and in y separately, plus the same with the window clip
  edge stepped through a tile instead of the vertex; read back the Z of
  one pixel per triangle.

- **Infinite attenuation times a small spot factor.** *Question:* with
  LOCAL_ATTENUATION (0, 0, 0) (attenuation 1 / 0), which vertices of a
  spotlight's cone does the NV2A light? *Why open:* Lighting_spotlight
  AtFixed_0_0_0 (falloff "2.0": L = −0.170208) shows the saturated disc
  about 6 % smaller in radius than "infinite × any positive spot factor":
  vertices with a spot factor up to roughly 0.08 stay unlit. That fits a
  large but finite attenuation, a quantised spot factor or a gate on s,
  and one page with one falloff can't tell them apart. *Test:* a finely
  tessellated quad under a spotlight with attenuation (0, 0, 0), the light
  colour 1/256 in one channel and 1 in another, for falloffs whose
  factor rises slowly (L = 0, M = 1, N = 0 and D3D falloffs 0.5, 1, 2);
  then the same with attenuation (2^-20, 0, 0) and (2^-60, 0, 0). The
  lit radius per channel separates the cases.

- **Rasterising corners with w ≤ 0 or w = 2^-64.** *Question:* how does
  the NV2A set up a triangle with a vertex whose (clamped) w is negative or
  2^-64, with perspective-correct interpolation on? *Why open:* W_param
  ff_w_zero_inf_* (w ±0, ±1e-37, ±Inf), prog_w_zero_inf -0 / -1.88e-37 and
  w_gaps / w_neg_strip "_tex_persp" show such triangles drawn as bands and
  wedges reaching the screen edge, with colours that look like linear
  interpolation; Vulkan clips the w ≤ 0 part away, and x / w ≈ 2^70 has no
  pixel position to compare. The pages give one geometry per w and can't
  tell a screen-space clamp of x / w, a fixed-point wrap or a separate
  setup path apart. *Test:* one triangle with two fixed corners and a
  third whose clip x, y = (100, 100) · w for w = 2^-64, 2^-40, 2^-20, -2^-20,
  -1, with the fixed function (viewport offset 320, 240) and with a
  program, perspective on; a single-colour texture per corner (or a 4 × 4
  checker in s, t) shows where the far corner lands and how attributes
  run towards it.

- **Fixed-function colour precision.** *Question:* at what precision do
  the fixed function's lit colours enter the rasteriser? *Why open:*
  rounding them to 8 bits (as a program's outputs evidently are) brings the
  Specular / Lighting pages' 1-LSB residue closer to golden but moves
  Shade_model Fixed_*_Smooth further away; both are sub-threshold
  gradients with several other 1-LSB sources (interpolator, combiner).
  *Test:* fixed function, lighting on with one infinite light, scene
  ambient k / 1024 for k = 0..8 per page (so the lit colour runs between
  8-bit steps), a 640-pixel wide quad with constant colour, read back:
  rounding, truncation or more bits give different step positions.

- **DOT_ZW with a float or 16-bit Z-buffer, and HILO halves of other formats.** *Question:* on a float zeta
  surface, is DOT_ZW's quotient a float-zeta value (Xermu's assumption), and on Z16 is it in 0..0xFFFF units
  or 24-bit units shifted down? Do the HILO dot mappings take the 16-bit halves of every 32-bit texel format
  (A8B8G8R8, X8R8G8B8 with its X byte), or only of A8R8G8B8? *Why open:* Pixel shader DotZW draws on Z24 fixed
  with the default dot mapping only; the cube map HiLo pages use A8B8G8R8 with values that don't separate
  the cases. *Test:* the DotZW page on Z16, Z16F and Z24F surfaces, and a HILO_1 DOT_ZW page with a texel
  pattern whose halves differ from its (R, G) bytes, per 32-bit format.
- **DOT_ZW precision on a gradient quad.** *Question:* how precisely does the NV2A interpolate DOT_ZW's two dot
  products and divide them? *Why open:* the Pixel shader DotZW page (Z16, its four corners with very different z
  and w, the depth read back raw) shows the golden depth 0 to 5 units above Xermu's float32 quotient: 1 to 3 in
  the upper-right triangle, 0 to 1 in the lower-left one, growing with the depth (about 1e-4 relative), and a
  band of 2 to 20 pixels along the quad diagonal where the values alternate by several hundred units from pixel
  to pixel. The DotZW_Z16 / Z24 pages draw constant z / w per quad and match exactly, so they don't show the
  interpolation. *Test:* DOT_ZW quads on Z24 where only one dot product varies: z = s interpolated from 0 to
  2^k across 256 pixels with w = 1, then w interpolated from 1 to 2 with z constant, per triangle of the quad,
  reading back the stored depth of every pixel of one row and one column; and a quad whose z and w ramps run
  across the diagonal to show the band.
- **Cube map in DOT_STR_3D with q = 0: the s mirror.** *Question:* why does
  a cube map texture in DOT_STR_3D, with stage 3's q = 0, take texel 0 in x
  where s > 0 (and texel 63 in y where t > 0)? Is the coordinate divided by
  q for cube maps only, and what happens for q != 0 and for 3D textures?
  *Why open:* Texture_cubemap DotSTR3D_* only show the +X face's corner
  texels under clamp-to-edge (Xermu fits them with (s, t) going to ±∞,
  s mirrored), and Texture_2D_as_cubemap DotSTR3D_Bad2D shows that a 2D
  texture with q = 0 is not divided. *Test:* DOT_STR_3D on a cube map whose
  +X face encodes each texel's position, wrap mode, with stage 3's q = 0,
  1 and 2 and dot products of both signs, plus the same with a 3D texture.
  The texel read shows the scale and whether s is mirrored.
- **Screen z precision (fixed function).** *Question:* is screen z kept
  with fewer bits than fp32 before interpolation, e.g. a 22-bit mantissa?
  *Why open:* W_buffering ZBuf24D_FloorQuad_V0 prints depth samples 2 below
  an exact model of the floor at the pixel centres on every sample (the
  fp32 and f64 transforms agree). Clearing the fp32 screen z's lowest
  mantissa bit fits all 10 samples, but that is 1 of about 15 quantisations
  tried, and in Xermu it changed no golden verdict. *Test:* a fixed-function
  quad whose vertex screen z values sit just above and below 2^23 and 2^24,
  depth read back at several pixels: the steps show the stored precision.

### Vertex and fog side

### Fog factor quantisation: truncate or round?
- **Question.** Is the per-pixel fog factor (the FOG register alpha)
  truncated or rounded to 8 bits before the final combiner uses it?
- **Why no page settles it.** The only exact data point is
  INF-FogExc-*-fog_x with multiplier 0 and bias 1 (x = b − 1.5 = −0.5): EXP
  gives 2^-8, and the hardware shows pure fog colour. Truncation gives
  0 there, rounding 1/255. A single 1-LSB pixel value can come from other
  places too (combiner precision, the curve itself), and every other fog
  page has smooth gradients where the two differ by 1 LSB in scattered
  pixels.
- **New test.** Fixed function, fog on, FOG_GEN FOG_X, LINEAR mode,
  multiplier 0, so the factor is the constant b − 1. Draw a row of
  full-screen-height strips with b − 1 = k/255 + 0.25/255,
  k/255 + 0.5/255 and k/255 + 0.75/255 for a few k (say 0, 1, 127, 254).
  Use fog colour 0x000000 and diffuse 0xFFFFFF with the final combiner
  A = fog alpha, B = diffuse, C = 0 (the output is the factor × 255).
  Read back each strip's value: truncation gives k for all three offsets;
  rounding gives k, k + 1, k + 1.

### Fog with an infinite distance times a zero multiplier
- **Question.** Does the EXP family really compute t = inf · 0 = 0
  (x = b − 1.5), while LINEAR takes it as NaN? Or are both NaN, with the
  EXP NaN constant depending on the bias?
- **Why no page settles it.** INF-FogExc has only four biases (−1, 1, 1.5,
  1000). They fit x = b − 1.5 for EXP / EXP_ABS / EXP2 / EXP2_ABS. But the
  b = 1 case is within 1 LSB of full fog (see above), so it does not
  separate "2^-8" from "0".
- **New test.** oFog = +inf from a vertex program, multiplier 0, EXP
  mode. Use biases chosen so that 2^(16 (b − 1.5)) spans the range: b =
  1.5 − n/16 for n = 0, 1, 2, 4, 8 (factors 1, 0.5, 0.25, 1/16, 1/256).
  Read the factor as above. x = b − 1.5 gives those values; a NaN rule
  gives one constant for all of them.

### ABS_PLANAR fog with a negative eye w
- **Question.** In ABS_PLANAR, is the abs applied before or after the
  eye-space w divide, and how does a tiny negative w behave?
- **Why no page settles it.** Two pages disagree with every single
  formula tried. Fog_eye_space_W MVZeroW w = −1e-6 acts like a large
  negative distance (unfogged). MVScale k = −1 (xyz and w negated) keeps
  the reference distance.
- **New test.** ABS_PLANAR, LINEAR, plane (0, 0, 1, 0). Draw strips with
  eye position (0, 0, z, w) for z ∈ {+10, −10} × w ∈ {1, −1, 1e-6, −1e-6,
  0.5, −0.5}, by putting the w into the model view's last column. Read the
  fog factor per strip. That gives d's sign and magnitude for each
  sign / size combination of z and w.

### Attribute value exactly on a texel boundary (pixel-centre ties)
- **Question.** When a pixel centre lies exactly where an interpolated
  texture coordinate crosses a texel boundary, which texel does the NV2A
  sample, and what decides it?
- **Why no page settles it.** D3D's sub-pixel offset (0.53125, truncated to
  0.5) puts a texture mapped 1:1 to integer screen positions exactly on
  such ties. The unprojected checkerboards behind the Combiner, Specular
  and Lighting pages show the hardware taking the larger texel in x
  everywhere, but in y the lower-left triangle of each quad takes the
  larger texel and the upper-right one the smaller (the boundary rows 15,
  30, ... change at the quad diagonals). The pages only show the outcome
  for one gradient direction and one vertex order, so the rule (interpolator
  rounding relative to which vertex, or a fixed-point bias) can't be
  derived. Xermu makes point-sampled y ties of interpolated coordinates take
  the larger texel (in sample_level(): within 1/2048 of the coordinate's
  change per pixel, at most 1/2048 texel, below the boundary; no tie for constant
  coordinates).
- **New test.** A 32 × 32 checkerboard texture with point sampling, drawn
  1:1 as quads at integer screen positions plus 0.5 (through a program, so
  no viewport offset is involved) as (a) two triangles with each diagonal,
  (b) the four vertex rotations of the same quad, and (c) mirrored texture
  coordinates (t decreasing downwards, s decreasing to the right). Read back
  which texel each boundary row and column shows per triangle.

### Specular ControlFlags_VS: lit quads from a vertex program
- **Question.** Does the NV2A apply any fixed-function lighting or
  LIGHT_CONTROL behaviour to vertex-program output, or did the golden
  ControlFlags_VS / ControlFlagsNoLight_VS pages (Specular, Specular_back)
  run without the program?
- **Why no page settles it.** The golden VS quads are the fixed function's
  lit colours, pixel for pixel like the _FF pages: lit diffuse instead of the
  vertex diffuse, and the SEPARATE_SPECULAR columns differing as in the
  fixed function, although the test's program (PerspectiveVertexShader
  NoLighting) only copies the vertex colours. A program can't see
  SEPARATE_SPECULAR, so either the program did not run on the machine that
  made the images (an older test build whose shader computed lighting?) or
  the hardware overrides oD0 / oD1. With lighting disabled (LightDisable_VS)
  the program output matches.
- **New test.** The same quads with a program writing constant, distinctive
  oD0 / oD1 (e.g. (0.1, 0.2, 0.3, 0.4) / (0.5, 0.6, 0.7, 0.8)) under
  LIGHTING_ENABLE on and off, SPECULAR_ENABLE on and off and each
  LIGHT_CONTROL value, plus one page with SET_TRANSFORM_EXECUTION_MODE read
  back. Constant colours prove whether the program's outputs reach the
  combiners.
