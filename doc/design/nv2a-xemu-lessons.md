# NV2A accuracy lessons from xemu's fixes

xemu has spent years making its NV2A match hardware, mostly checked against
abaire's `nxdk_pgraph_tests` golden images. This note mines that work for
behaviour Xermu's Vulkan renderer may still get wrong. Xermu's renderer is the
compute push-buffer parser plus the vertex and fragment ubershaders: raster
operations run in a pixel-interlocked fragment shader, and textures are decoded
from guest RAM (see [nv2a-renderer.md](nv2a-renderer.md)).

**Sources.**
- The full history of `hw/xbox/nv2a*` in [xemu](https://github.com/xemu-project/xemu)
  (as of 2026-11-30, up to master e0f44c1): 655 commits. About 190 have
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
| AB/CD/SUM assignment independent | 4c8342725e | Outputs are computed first, then assigned | a. Outputs naming the same register: CD wins, also over AB + SUM with CD discarded (hardware, Combiner SameDestination; xemu writes AB, CD, SUM). Blue-to-alpha together with an alpha-portion write to the same register raises a PGRAPH exception on hardware (see "Settled by hardware", round 2) | combiner tests |
| Output clamping | f21c2d7ddb | Results clamp to [-1, 1] (NV_register_combiners) | a: `q9` | — |
| LSB / MSB mux select | cb0a92b46c | `COMBINER_CONTROL` bit 8 picks the r0.a MSB (≥ 0.5) or the LSB | a | — |
| V1+R0 sum flags | 2ff5f23235 | Final combiner: clamp the sum and invert V1 or R0 | a | — |
| Pass-through clamp | e7a681cf7f, #2523 | `PASSTHRU` clamps the coordinates to [0, 1] (Crazy Taxi 3) | a | pixel_shader_tests.cpp, texgen_matrix_tests.cpp |
| Bump env on stage 0 | 1a49f6066f | BUMPENVMAP on stage 0 is meaningless and its parameters are ignored | a | — |
| HILO modifier | 2be220df98 | HILO dot mappings (HI, LO, 1 / hemisphere) | a: `dot_map` 4..7 | — |
| DOT_ZW depth units | — (golden images, ZSprite XDK sample) | DOT_ZW's quotient (dot of stage 2 / dot of stage 3) is the fragment's depth **in zeta units** (0..0xFFFFFF on Z24, as the screen z), not a 0..1 fraction: ZSprite divides by 1 / D3DZ_MAX_D24S8 to get "Zfinal [0..Zmax]" | a: clamped to the zeta range. Pixel shader DotZW mean 33 → 1.3 (it printed an all-white Z before). The remaining ~1–5 units were the fixed-function 1/128 pixel vertex nudge moving the interpolated texture coordinates: without it DotZW is ok, matching an exact (f64) model of the attributes at the pixel centres in 99.8 % of pixels. ZSprite: the teapot sprite's depth was the far plane, so the green bar covered it; the bar is now hidden where the sprite is nearer. Float zeta (value in float-zeta units, assumed) and a Z16 target not checked (see "Settled by hardware") | pixel_shader_tests.cpp |
| HILO_1 on an A8R8G8B8 texel | — (ZSprite XDK sample) | The dot mapping takes the texel's 16-bit halves, HI = A:R and LO = G:B, scaled to 0..1 (ZSprite reads a D24S8 depth buffer as A8R8G8B8 and computes HI + LO / 65535) | a for A8R8G8B8 (0x06, 0x12); other 8-bit-per-channel formats still use (R, G) (not checked) | — |
| HILO_HEMISPHERE on a 32-bit texel | — (golden images) | As HILO_1, the texel's 16-bit halves HI = A:R and LO = G:B, but two's complement / 32767; z = √(1 − HI² − LO²) | a for the 32-bit formats HILO_1 splits: Texture_cubemap 10 *_HiLoHemi pages BAD → ok, DotSTR3D_HiLoHemi with the DOT_STR_3D cube map row (A8B8G8R8 normal map); whether the stage's sign flags matter is not tested | texture_cubemap_tests.cpp |
| DOT_RFLCT_SPEC with a zero normal | — (golden images) | R = 2·N·(N·E) / (N·N) − E degenerates for N = 0: the lookup is the zero vector (its cube map texel), whatever E | a (was −E): Texture_cubemap DotReflectSpecZeroVector, DotReflectSpecConstZeroVector BAD → ok (N = 0 with E = +X / +Z) | texture_cubemap_tests.cpp |
| Bump env matrix layout | — (golden images) | BUMP_ENV_MAT's four words (m00, m01, m10, m11 as pbkit passes them) act as s += m00·B + m11·G, t += m01·B + m10·G (Pixel shader BumpEnvMapChannels: B 40 moves x with m00 and y with m01, G 40 moves y with m10 and x with m11) | a: Bump_map 3 → 32 / 41, Bump_env_lum 0 → 36 / 42, Pixel shader +2, Texture signed component tests +3 (BumpEnvDecode / BumpEnvFiltered), no page worse | bump_map_tests.cpp, pixel_shader_tests.cpp |

### Texture stage modes and dimensionality

| Fix | xemu commit / issue | Hardware behaviour | Xermu | Test |
|---|---|---|---|---|
| Cube map in a 2D projective stage | c086cd107a, #2384 (Chase: black water) | A cube texture in PROJECT2D is remapped (`remap2DToCube`): (s, t) / q is the direction (1, t, −s) | a: as xemu | Texture 3D as 2D Cubemap_as_2D (mean 19.7 → 0.07) |
| 2D texture in a cube-map mode | e6e828362e, #1622 (Dinosaur Hunting water) | A 2D texture in CUBEMAP / DOT_RFLCT / DOT_STR_CUBE is remapped (`remapCubeTo2D`): the major axis's face coordinates in [−1, 1] address it, with its own wrap modes | a: as xemu | Texture 2D as cubemap (mean 5–28 → 0–0.55; the rest are edge pixels) |
| 3D texture in PROJECT2D | a143f66ce4 | Samples the volume at r = 0 | a | Texture 3D as 2D Volumetric_as_2D (close) |
| 2D texture in DOT_STR_3D | 6e513ed948 | Uses .xy | a: `vol` is false for 2D | — |
| Cube map in DOT_STR_3D | — (hardware readback, golden images) | Stage 3's cube map is read as its +X face, a 2D texture at ((1 + s) / 2, (1 - t) / 2), whatever r and q (Dot_STR_3D_cube_q @tc DotSTR3D_CubeQ_PlusX / _MinusX: s = ±1 alike, column 0 under wrap, row (1 - t) · 32, q = 0, 1, −1 alike). The sign of s is fixed by Texture_cubemap DotSTR3D_* (small s, t under clamp read column 32, not 31). A volume texture is read at (s, t, r), q ignored (@tc DotSTR3D_Volume_Q); a 2D texture with q = 0 is not divided (Texture_2D_as_cubemap DotSTR3D_Bad2D) | a: Dot_STR_3D_cube_q 1/3 → 3/3; Texture_cubemap DotSTR3D_* (6) and Texture_2D_as_cubemap stay ok | dot_str3d_cube_q_tests.cpp, texture_cubemap_tests.cpp |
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
| Register carryover | aa54c34cae, #2642 #2198 #1852 #1602 (FIFA, Sensible Soccer, shadows) | An unwritten oFog keeps the value of the vertex processed **six vertices earlier**: six output buffers, round robin across draws, starting at (0, 0, 0, 1) (CarryoverVertexSlots); the round robin starts over when the pusher runs idle (CarryoverNopDraw). Texture coordinates do **not** carry (an unwritten oT0 / oT3 is (0, 0, 0, 1), Texcoord_carryover) | a: the parser counts vertices into the six buffers, runs the program on the batch's last six vertices at the end of a dispatch (only while some draw reads carried values, or the batch ends at a program upload past its last program version) and the vertex shader reads the buffer of its batch; a draw reading carried values after a draw of its own batch starts a new batch. Intel: Fog_carryover 12/14 (the two left are line-strip joins, raster), Texcoord_carryover 6/6. The fixed function carries oFog only for the SPEC_ALPHA / FOG_X generators | fog_carryover_tests.cpp, texcoord_carryover_tests.cpp |
| Attribute carryover | — (golden images) | After an array draw (arrays, indices or inline vertices), an attribute it fetched from an array keeps the **last vertex sent**'s value as its current value, as the program sees it (D3DCOLOR as BGRA; stride 0: element 0) | a: read from that vertex when the attribute is set or a draw takes the current value, and at the end of a dispatch. Attrib_carryover 22 → 99/99 on Intel | attribute_carryover_tests.cpp |
| NaN outputs | c720af00bb | NaN in oD*/oB*/oFog becomes 1.0 | a (2c76792) for oD*/oB*; oFog's NaN gives the per-mode fog constant (aee6a8e) | — |
| ARL of exceptional values | — (golden images) | An infinite, NaN or huge (±MAX) ARL operand makes A0-relative constant reads return zero; denormals and ±0 give A0 = 0 | a: Vertex_shader_exceptional_ILU ARL matches | vertex_shader_exceptional_value_tests.cpp |
| Vertex-program float rounding (xqemu #78) | — | The NV2A adder truncates the smaller addend to a 2^-28 window and rounds differently from IEEE | a: MUL / ADD / MAD / DP3 / DPH / DP4 truncate the exact product to 24 bits, align the terms of a sum to the largest one in a 2^-28 window (no sticky bit), add exactly and truncate; infinities, NaNs and denormals take the IEEE path. OpRounding_* 11/11 on Intel (0/11 before); no other page of the suite changed. The fixed-function transform still rounds to nearest | vertex_shader_rounding_tests.cpp |
| Comparisons, MIN / MAX, NaN, overflow | — (golden images) | SLT / SGE compare the operands' bits in sign-magnitude order, a total order: SGE(NaN, NaN) = 1, -0 < +0 < denormals. MIN / MAX select an operand in the same order (MAX(1.5, NaN) = NaN, MIN(1.5, -qNaN) = -qNaN, MAX(-0, +0) = +0). Arithmetic (MUL, ADD, MAD, DP*, RCP, RSQ, RCC, ...) returns the canonical NaN 0x7FFFFFFF for any NaN result, inf - inf included. Finite results don't overflow to infinity: they saturate at ±MAX (MUL MAX·2, ADD MAX + MAX). Denormal results flush to zero (signed for products), and denormal operands count as zero in products | a. Vertex_shader_exceptional_MAC 0 → 22/22, _ILU 1 → 19/53 (RCC of -inf is -2^-64: W_param rcc_w_zero_inf__z-inf mismatch → close). EXPP / LOGP's reduced-precision z and LIT's power: next row | vertex_shader_exceptional_value_tests.cpp |
| EXP / LOG z and LIT's power (ILU tables) | — (golden images, nxdk_pgraph_tests ILU precision pages) | EXP.z = 2^floor(x) × E(frac): the fraction truncated to 13 bits, a 5-bit index into a 33-entry table and an 8-bit linear interpolation between neighbours (EXPP(-1.5).z = 0x3EB50600). LOG.z = the exponent plus a 33-entry table interpolated the same way, computed exactly and then truncated toward zero. LIT.z = EXP(w × LOG(y)) through the same tables. EXP.y of a negative integer is 0 | a: `ilu_expp_table` / `ilu_logp_table` in nv2a_vsh.glsl. Vertex_shader_ILU_precision 3 → 10/13, Vertex_shader_exceptional_ILU 35 → 51/53 on Intel; no other page changed verdict. Still wrong: RCP / RSQ precision (3 pages; no truncation rule tried fits all of them), and 2 exceptional_ILU pages, not analysed yet | vertex_shader_ilu_precision_tests.cpp, vertex_shader_exceptional_value_tests.cpp |
| LAUNCH_TRANSFORM_PROGRAM | 9d2d8691b5 | State shaders write constants | a | — |
| Specular enable for programs | 672e9cd553; vsh.c | With `SPECULAR_ENABLE` off, D1/B1 = (0,0,0,1) for programs too; without ALPHA_FROM_MATERIAL_SPECULAR, D1.a = 1 | a (2c76792), also fixed function without SEPARATE_SPECULAR (D0 += lit specular, D1 = vertex specular). With SPECULAR_ENABLE off the fixed function still adds the lit specular to D0 (Lighting_control FF_*NoSpec now equal to their SPECULAR_ENABLE pages). Fixed-function back side (Specular_back): with lighting off, the back colours are (0, 0, 0, 1), not the vertex back colours (ControlFlagsLightDisable_FF); without SEPARATE_SPECULAR both sides pass the *front* vertex specular through (ControlFlagsNoLight_FF). The ControlFlags_FF quads were the light direction (see the specular power row). Specular 15/22, Specular_back 7/17 on Intel. Still wrong: the SpecParams_FF_Pow0_1 / Pow1_0 / Pow2_0 / InvMechAssault highlights (5–15 % off in both directions, low powers only), and the ControlFlags*_VS pages, whose golden quads are the fixed function's lit colours (lighting with a vertex program is not deterministic on hardware, see "Settled by hardware", round 2) | specular_tests.cpp |

### Fixed-function T&L

| Fix | xemu commit / issue | Hardware behaviour | Xermu | Test |
|---|---|---|---|---|
| Specular power | 5c516ff05f, #3075 | pf = (N·H + L) / (M·N·H + N) from `SET_SPECULAR_PARAMS` (patent US6417851) | a (2c76792). An infinite light's direction is used as given, **not normalised** (xemu normalises): Specular ControlFlags_FF's (1, 0, 1) light is √2 brighter on hardware, 65k bad pixels → 227. **Two triplets:** SET_SPECULAR_PARAMS holds six values; the second triplet approximates half the first's power. A half vector the light unit builds per vertex (local lights) is evaluated as (N·H)² / (H·H) with the second triplet, i.e. cos² at half the power, as if H were never normalised; infinite lights use the first triplet on N·H with H = INFINITE_HALF_VECTOR, a negative N·H too; INFINITE_HALF_VECTOR and LOCAL_ATTENUATION share one register (see "Round 7" under "Settled by hardware"). The factor is **not clamped at 0**: a negative denominator (N·H past the pole, e.g. unnormalised normals) gives a negative factor that takes light off the sum; only a numerator ≤ 0 and N·L < 0 give 0 (N·L = 0 is lit; xemu zeroes a negative denominator). Intel: SpecParams_FF_* 13/13 (Specular), Specular_back 12/13 (Pow2_0 keeps ~40 core pixels), Lighting_accumulation 10/10, Lighting_control 32/32 | specular_tests.cpp |
| Spot falloff | 136fa4fac9, #3077 | s = spotDir·VP + w; factor = clamp((s + L) / (M·s + N), 0, 1) for s > −L | a (2c76792). A zero denominator gives an **infinite** factor (xemu: 1), and the light unit's products follow 0 · Inf = 0: FoFixed (0, 0, 0) and AtFixed (0, 0, 0) (attenuation 1/0) saturate exactly the light colour components that are not 0 (78k core pixels → 9k / 16k). A zero denominator saturates inside the inner cone (s ≥ 1) too (FoFixed (0, 0, 0)); otherwise s ≥ 1 gives 1 (the steep D3D falloffs turn their denominator negative just past s = 1). Lighting_spotlight 23/24 (the falloff-ring pages were the pixel centre); AtFixed (0, 0, 0) still lights a wider disc than hardware (see "Settled by hardware") | lighting_spotlight_tests.cpp |
| Light range | 34ed0f75de | Local lights contribute only for d ≤ `LOCAL_RANGE` | a (2c76792); Lighting_range 3/3 with the pixel centre (the 600–800 pixels were the range boundary half a pixel off) | lighting_range_tests.cpp |
| Local eye | 679f6d06bd | `LIGHT_CONTROL` LOCALEYE: VP_eye from `SET_EYE_POSITION`, also for the half vector of infinite lights | a (2c76792); with LOCALEYE a negative N·H gives 0; without it a local light's half vector is normalize(L + SET_EYE_DIRECTION), the eye direction as given (Round 7); Lighting_control 32/32: the twelve pages without SEPARATE_SPECULAR (and the NoSpec ones) were the negative specular factor added to the diffuse (see the specular power row) | lighting_control_tests.cpp |
| Material colour sources | 04f12b57d0, fcd3764cce | Light ambient is scaled by the vertex colour when the ambient source is a vertex colour; scene ambient is rebuilt when both ambient and emission come from vertex colours. The back side takes its sources from `SET_COLOR_MATERIAL` [15:8], from the front vertex colours | a (2c76792): Material_color_source 28/28, Lighting_normals 28/28. Back sources [15:8], and the back light colours, back scene ambient / material and SET_SPECULAR_PARAMS_BACK are versioned per draw (they were read live, the batch's last value): Lighting_Two_Sided 1 → 4/4 (TwoSidedLighting's ~970 pixels were the pixel centre: pixel-identical now). Lighting_accumulation 10/10: Point-2/4/5's off-axis point-light specular was the second specular triplet (see the specular power row) | material_color_source_tests.cpp, lighting_two_sided_tests.cpp |
| Texgen view model | 5c59ae22e4, #3086 | INFINITE_VIEWER: sphere map / reflection use a constant eye vector (xemu: (0, 0, 1)) | a (2c76792), xemu's (0, 0, 1). Texgen 10/10 (the two NormalMap pages are not produced by this suite build); Texgen_normal_map 15/27: MatrixOff / Shift*Minus sample outside [0, 1], i.e. the border colour (texture side, see the border rows) | texgen_tests.cpp, texgen_normal_map_tests.cpp |
| Texgen R / Q plane order | 4cff9c27f3 | A transform-context slot swap | a: reads the method registers in S, T, R, Q order | texgen_tests.cpp |
| Skinning modes | f3b7fefde4, c331854c55 | 1 = 2G, 2 = 2, ... ; G modes generate the last weight | a | — |
| Invalid w and viewport offset | f54b207812, 854a001063, 63cb75ce84; vsh-ff.c | w is clamped away from 0 and Inf, keeping its sign, **before** the viewport. The fixed function adds SET_VIEWPORT_OFFSET after the w divide (the composite matrix carries the viewport scale only), as xemu's vsh-ff.c | a (aee6a8e; the offset with the 1/16 truncation of the subpixel row): ±[2^-64, 2^64] for fixed function and programs. W_param 44 → 78 of 110 on Intel (by cmp3, core ≤ 20). An infinite screen position (RCC's 2^64 times a large x) is drawn as a far finite one (±2^40) instead of dropping the triangle: rcc_w_zero_inf 7 pages match. With the linear interpolation row below, W_param 89 / 110. Still open: ff_w_zero_inf with a w of ±0 / ±1e-37 / ±Inf (the hardware draws the 2^-64 corner's quad as a band towards the bottom right; Xermu's finite but huge x / w is placed differently), prog_w_zero_inf -0 / tiny, and the "_tex_persp" w_gaps / w_neg_strip pages, where w ≤ 0 corners are behind the eye for Vulkan's clipper but drawn by the NV2A (see "Settled by hardware"). Adding the offset alone (without the truncation) shifted every D3D fixed-function draw by its 0.53125 | w_param_tests.cpp |
| Fog: curves and ABS modes | vsh.c; golden images | Golden fit (Fog_param, Fog_exceptional_value): EXP 2^(16(t + b − 1.5)), EXP_ABS 2^(−16\|t + b − 1.5\|), EXP2 / EXP2_ABS 2^(−32(t + b − 1.5)²), LINEAR b + t − 1, LINEAR_ABS b + \|d\|·scale − 1, with t = d·scale. xemu instead adds the bias outside the exponential and takes abs of the factor | a (aee6a8e), verified on Intel: Fog_param 54/54. The factor is clamped to [0, 1] before the NaN / infinity constant is mixed in (an infinite EXP factor made it NaN) | fog_tests.cpp, fog_param_tests.cpp |
| Fog: clamping | 634577c753, db8d27b9f4, #2474 #2412 #2200 #632 | The [0, 1] clamp is **per pixel**, and so is the curve: hardware evaluates it on the interpolated distance (interpolating the factor, as xemu, leaves ~0.05 too little fog inside large EXP triangles; Fog_vsh). Infinite t and a NaN factor give mode-dependent constants | a (aee6a8e): Fog_vsh and Fog_inf_coord 6/6 up to edge pixels. Fog_exceptional_value 96/96 on Intel: a NaN distance stays NaN times a multiplier of 0, an infinite one times 0 is 0 for the EXP modes but NaN for LINEAR / LINEAR_ABS. With multiplier 0, x = b − 1.5 holds: b = 1 gives 2^-8, which the hardware shows as no fog at all (Xermu: 1 LSB off) | fog_tests.cpp, fog_exceptional_value_tests.cpp |
| Fog off | vsh.c | With fog off, the FOG register alpha is still oFog.x | c: Xermu forces 1.0 | fog_tests.cpp |
| Fog generator with programs | — (golden images) | A vertex program uses oFog.x, but with the RADIAL generator the distance is huge: fully fogged in every mode | a: FLT_MAX for RADIAL; Fog_gen 60/60 on Intel. The fixed-function SPEC_ALPHA LINEAR / LINEAR_ABS pages ("0.05 more fogged") were a half-pixel shift of the gradient: they match with the viewport offset and pixel centre (subpixel row) | fog_gen_tests.cpp |
| Fog distance and eye w | — (golden images) | Planar / radial fog use the eye position after its w divide: scaling the model view (eye w = k) or the vertex w leaves the fog unchanged. xemu ignores the eye w | a (aee6a8e); Intel: Fog_eye_space_W 34/36. The divide is a multiply by 1/w with 0 · x = 0 (eye (0, 0, 0, 0): distance 0); RADIAL is r² · rsq(r²), 0 when r² is infinite (eye w 0). ABS_PLANAR is PLANAR: the signed distance (plane · eye) / eye w, the plane's w scaled with the eye w; only the *_ABS fog modes take the absolute value (hardware, ConstEyePosSign / ConstEyePosAbs / ConstEyePlaneW). Specular alpha (SPEC_ALPHA) is not clamped (SpecAlphaFF). Fog_eye_space_W 38/38 (the published goldens; the #425 pages ConstEyePosAbs, ConstEyePlaneW, ConstEyePosExp, FogCoordFF and SpecAlphaFF have none yet, so the last two rules are implemented from their `@tc` text, untested) | fog_eye_space_w_tests.cpp |
| Point params | febb54bd4d, #2378 (Stolen) | Size clamped to [min(p7, 63.875), min(p3 + min, 63.875)] | a (03b8d57); Point_params 24/25 with the pixel centre (the SmoothOn pages were edges); Detailed_FF still differs in ~450 interior pixels (open) | point_params_tests.cpp |
| SET_POINT_SIZE | aa496f863f, #1913 | Without point params, programs also use SET_POINT_SIZE (not oPts); values > 0x1FF are ignored | a (03b8d57); Point_size 22/22 | point_size_tests.cpp |
| SET_POINT_SIZE inside BEGIN/END | e0f44c1cb9, #3173 | Ignored | a (03b8d57); Point_size 22/22 | point_size_tests.cpp |

### Rasterisation, clipping, primitives

| Fix | xemu commit / issue | Hardware behaviour | Xermu | Test |
|---|---|---|---|---|
| Subpixel precision and pixel centre | 11dcae01b9, a316d74872 | Screen x, y snap to 4 fractional bits by **truncation**, after the fixed function's SET_VIEWPORT_OFFSET (see the invalid-w row). Pixel centres are at n + 0.5 (Vulkan's), so D3D's sub-pixel offset 0.53125 truncates to 0.5 and puts its integer-aligned edges exactly on pixel centres, decided by the top-left rule | a: the vertex shader truncates x, y to 1/16 for programs and the fixed function. Golden (Intel), against main: Combiner Independence / Mux / ColorAlphaIndependence 564 / 1534 / 745 → 0 bad pixels, the checkerboard pages at or below main (TextureDestination 7354 → 5818); Depth Clamp 8 → 40 of 40, Material alpha 2 → 24 of 24, Point sprite 4 → 5 of 5, Point params 22 → 24 of 25, Lighting spotlight 17 → 22, Lighting control 16 → 20, Specular 10 → 14, Specular back 2 → 4, Lighting range 1 → 3, Fog gen 58 → 60, Texture render target 40 → 42; Texture format unchanged (52 identical). **Tie rule:** where an attribute's value at a pixel centre falls exactly on a texel boundary (D3D's unprojected checkerboards, texel n at pixel n), the hardware picks one side per triangle in y (not modelled) and the larger texel in x. Xermu evaluates attributes exactly at the pixel centres and makes point-sampled y ties of interpolated coordinates take the larger texel (up to 1/2048 of the coordinate's change per pixel, at most 1/2048 texel, below the boundary counts as on it: Vulkan's interpolation rounding scales with that change, and a coordinate constant over the primitive, as on Texgen normal map's flat faces, gets no tie; not for bump / dot-product computed coordinates). This replaced a 1/128 pixel nudge of fixed-function vertices, which moved every attribute (Pixel shader DotZW and BumpEnvMap BAD → ok, the Combiner and Point params pages unchanged); see "Settled by hardware" | three_d_primitive_tests.cpp (ProjAdjacentGeometry) |
| Perspective-correct interpolation | — (golden images) | `CONTROL0` TEXTURE_PERSPECTIVE_ENABLE [20] off interpolates **every** attribute, the colours too, linearly in screen space; the w-buffer still stores w | a: the vertex shader draws with w = 1 and passes 1 / w in a noperspective varying for the fragment shader's w-buffer and polygon offset. W_param 78 → 83 / 110: ff_w_zero bitri / quad, w_gaps, w_pos_strip and w_neg_strip (their pages without "_tex_persp") match | w_param_tests.cpp |
| Top-left fill rule | 11dcae01b9 | Top-left | a: Vulkan with y down is top-left | — |
| ZMIN_MAX_CONTROL | 875c0659d6, b3fc80b3a8, 191f927517 | `ZCLAMP_EN` [7:4]: CULL discards outside [CLIP_MIN, CLIP_MAX], CLAMP clamps to it, per pixel, in zeta units (w with w-buffering). `CULL_NEAR_FAR_EN` [0]: a primitive whose vertices all lie before CLIP_MIN or all beyond it (screen z, also with w-buffering) is culled whole. `CULL_IGNORE_W` [8] changes no golden page | a where the device has `depthClamp` (else Vulkan clips the normalised z, as before): no Vulkan depth clipping; the fragment shader culls or clamps, the vertex shader culls near / far primitives | ZMinMaxControl 1 match / 4 close / 28 mismatch → 1 / 16 / 16 (all Ctrl_* close; CtrlFixed_* keep fixed-function edge pixels); W buffering (59-page subset) 16 / 6 / 96 → 24 / 20 / 74; Depth Clamp depth_equal_WBuf mean 39.8 → 0.13. Depth Clamp 40/40 by cmp3; its ~500 residual pixels per page are one checker row of the perspective floor (row 304: the texel boundary falls between rows 303 / 304 in Xermu, 304 / 305 on hardware) plus single boundary pixels, a texture-coordinate interpolation tie at float precision, not the clamp |
| Polygon fill mode | b2ded13f6b, 594f787343 | LINE / POINT fill; strip and fan inner edges are drawn twice | a: each polygon's edges / corners as line / point quads; facing (culling, two-sided colours) from the polygon; POINT fill draws sprites | Shade model ProgLM_* (mean 11–38 → < 1) |
| Flat shading | 4132845336, b2ded13f6b, 36e4772996 | `SET_SHADE_MODE` FLAT: the colours (D0, D1, B0, B1) of the provoking vertex (`SET_PROVOKING_VERTEX`): triangles / strips their first or last vertex, fans never the hub, polygons their first vertex and quads / quad strips their last either way; lines in LINE fill mode their own end | a: the vertex shader transforms the provoking vertex too | Shade model (flat pages mean 4–39 → < 1; QuadStrip pages: the strip's diagonal is 1–2) |
| Window clip | 2497e2d7c4, 910dadc5ab, ebcc77c6c8, 989dbcc76d | Up to 8 window-clip rectangles (inclusive min [11:0], max [27:16]), inclusive or exclusive (`SET_WINDOW_CLIP_TYPE`); writing rectangle i sets i..7 | a | Window clip (8 → 92/92 match) |
| Surface clip as scissor | 860bccb722 | The clip origin applies | a: stores only inside the clip rectangle | surface_clip (likely) |
| Line / polygon smoothing | a34cab69dd | AA lines and polygons | **b** (low) | antialiasing (likely) |
| SET_SMOOTHING_CONTROL (0x1D7C) | 5cd1e3cbca, bb05a4f181, #1162 | Sample mask / alpha-to-coverage / multisample control | **b**: golden suite Smoothing_control (22 pages): sample points of anti-aliased triangles fitted exactly (MultisampleEdges); Xermu matches the MS rows of SQUARE_OFFSET_4 / CENTER_1, the CENTER_CORNER_2 corner sample and the multisample-off rows are held (cost), the NoMS PS row (polygon smoothing) differs | smoothing_tests.cpp |
| Empty BEGIN/END | 546fe068de, 3eff3370f6 | No-op | a | degenerate_begin_end_tests.cpp |

### Depth, stencil, zeta

| Fix | xemu commit / issue | Hardware behaviour | Xermu | Test |
|---|---|---|---|---|
| Depth interpolation precision | d6cb7536a2, #2041 (Riddick), #2191 (Battlefront II) | z interpolated precisely in zeta units, then **floored** | partly: `uint()` floors, but z comes from the driver-interpolated, normalised `gl_FragCoord.z` × range (fp32, ±1 LSB at 24 bits, vendor-dependent) | — |
| Polygon offset | d6cb7536a2 | `POLY_OFFSET_{POINT,LINE,FILL}_ENABLE` per the polygon's fill mode, `POLYGON_OFFSET_SCALE_FACTOR / BIAS`; slope term; in w mode scaled by w² | a: bias + factor × max(\|dz/dx\|, \|dz/dy\|) from the derivatives, polygons only (as xemu). **W mode:** the slope is constant per triangle: w(R)² · max(\|d(1/w)/dx\|, \|d(1/w)/dy\|), the w gradient at one reference point R (not the plane through the vertex w values, which gives the same slope for both triangles of the W buffering quads). R is the lower right corner of the triangle's first pixel: its first row of pixel centres inside the window clip, at the end of that row nearer the top vertex. The vertex shader transforms the triangle's other two vertices for it (only for w-buffered draws with POLY_OFFSET_FILL and a non-zero factor) and passes the slope flat. Golden W buffering *_ZS1 (Z = w + 65536 · slope printed on the page): RoofQuad / WallQuad / FloorQuad / LargeZ within 1–5 units of offsets of 2^12..2^18 (16D, 16F, 24D checked; Xermu printed 0xFFFF / 0xFFFFFF before). Clip* and TriH / TriV still differ: their R lies on a 4-pixel grid (see "Settled by hardware") | Depth Clamp depth_equal_*; W buffering *_ZS1 (the Z values printed on the page) |
| W-buffer depth | 798ad30819 | Perspective-correct w stored in zeta units | a: `1 / gl_FragCoord.w` (the TEXTURE_PERSPECTIVE_ENABLE-off path: a noperspective 1 / w). W buffering, all 265 pages on main cc01ebd: 449 / 530 images (colour + _ZB) ok by cmp3; compare.py match / close / mismatch 102 / 76 / 352, the mismatches being mostly the printed Z text. What is left: Z-buffer 24-bit pages one LSB low (ZBuf24D FloorQuad / WallQuad / RoofQuad: `gl_FragCoord.z` × range in fp32, floored; LargeZ shows 0xFFFF57 / 58 where hardware keeps 0xFFFF56 for z 16777046 → 16777047), LineStrip one sample where hardware wrote nothing (line end coverage), and the ZS1 Clip* / TriH / TriV reference point (see "Settled by hardware"). Exact depth for vertex programs: the triangle's first vertex gives a reference z (floored, flat) and each vertex passes its z minus that (noperspective); the fragment shader adds the integer part and the floored remainder. Measured: ZBuf24D *_V1_* pages (with their _ZB dumps) 73 → 80 of 96 ok, LargeZ and FloorQuad / WallQuad ZS0 print the golden Z, no page from ok to BAD; Texture shadow comparator 24-bit pages unchanged (identical); the FF regression groups pixel-identical. Not applied to the fixed function: its own screen z prints 1–2 low (FloorQuad_V0), and exact interpolation moved those pages further off. Costs one more vertex transform for two of three vertices of each program-drawn triangle with a fixed-point Z-buffer (performance not measured) | W buffering |
| Float zeta | 0cdcdde70c, 1c6e75885c, #322, #60 | `CONTROL0` Z_FORMAT [12] float for Z16 (e4m12, bias 7, max 511.9375) / Z24S8 (fp32 >> 7) | a: depths are encoded (truncated) and compared as their bits | Texture format DepthFmt_*_FLOAT, Texture shadow comparator *F16f* |
| Invalid depth function | 9732026aca | Values outside 0x200..0x207 are ignored (the old one stays) | a: the parser drops the method | — |
| Clear ignores masks | 440f4c53ec | CLEAR_SURFACE ignores the colour and depth masks | a: uses the clear flags only | clear (likely) |
| Clear of X1A7 / X8 formats | 5c6c5501c7, #2426 #2427 | The clear forces the X bits (X8: the alpha byte, X1A7: bit 31, X1R5G5B5: bit 15) to 0 (Z) or 1 (O). 16-bit formats take the value's low 16 bits as they are (already in the surface format) | a (196ce29; 32-bit X bits 0ded88a) | Clear SCF_* / SFC_* (32/32) |

### Blending, surfaces, colour output

| Fix | xemu commit / issue | Hardware behaviour | Xermu | Test |
|---|---|---|---|---|
| Alpha test on the rounded value | f701573d44 | `round(a × 255)` compared with the 8-bit reference | a | alpha_func (likely) |
| Vertex colour precision | — (golden images) | A vertex program's colour outputs (oD0 / oD1 / oB0 / oB1) reach the rasteriser rounded to 8 bits: Alpha_func's 0.495 → 0.505 alpha ramp passes EQUAL 0x7F exactly where 126 → 129 interpolates to [126.5, 127.5) | a: the vertex shader rounds a program's colours. Alpha_func 12 → 14 / 16 (Equal / NotEqual keep a 1–2 pixel boundary offset). Rounding the fixed function's lit colours too moved Shade_model Fixed_*_Smooth gradients away from golden (while the Specular pages came closer), so it is left out (see "Settled by hardware") | alpha_func_tests.cpp |
| Unknown blend factor / equation / front face | 21718399f2, 5622af4981, dcad9d62b3 | The method is discarded and the old state stays | c: unknown values map to defaults | — |
| Surface formats B8 (9), G8B8 (0xA) | — | 1 and 2 bytes per pixel: B8 holds blue, G8B8 green (high) and blue (low) | a | Surface format Fmt_B8 match, Fmt_G8B8 close (mean 5.3 / 9.9 → 0) |
| X8 / X1A7 alpha on store | 6e2446e91b, 5c6c5501c7 | Z / O variants write 0 / 1, but only in the pixels drawn: pixels no draw touched keep their memory | a (0ded88a; drawn mask): formats without stored alpha (X1R5G5B5, R5G6B5, X8R8G8B8, B8, G8B8) mark drawn pixels in the render target's alpha, which the blender reads as one; the store writes exactly those. X1A7 keeps a real alpha, so there the store skips unchanged pixels | Surface format (3 → 5 match; X1R5G5B5_O mean 30.7 → 1.2) |
| 16-bit surface quantisation | — (golden images) | With `DITHER_ENABLE` off, R5G6B5 / X1R5G5B5 keep the top bits of the 8-bit colour (truncation, not rounding). When blending, the blender sees the source colour with the bits below the surface depth cleared (`c & 0xF8`, green `& 0xFC` in R5G6B5), blends in 8 bits with rounding, then truncates. 32-bit surfaces blend the full colour, round(c·a / 255) | a | Surface format: R5G6B5 mean 0.97 → 0, X1R5G5B5_Z 0.86 → 0 (match), X1R5G5B5_O 1.22 → 0 (close; with the drawn mask, pixels drawn with colour 0 get the X bit) |
| 32-bit blend result rounding | — (golden images) | A 32-bit surface stores the blend result rounded to nearest 8-bit value, also when its remainder is 127/255 (199 + 127/255 → 200) | a (2026-12-05): `surface_quantize()` rounds 32-bit colours to 8 bits itself. The storage image write on an Intel Xe (Mesa ANV) had stored such values one low. Found by comparing with Vulkan's fixed-function blend, which matched the hardware there | Blend_tests: 19 pages change, 5932 pixels become exact (#spot_srcA_ADD, #spot_1-dstA_ADD, the REVSUB pages, …); Surface_format +745, Color_mask_blend +6, Blend_surface −2 exact pixels; page verdicts unchanged |
| Dithering | — | `DITHER_ENABLE` on 16-bit surfaces | a for opaque colours (nv2a_dither.glsl: the hardware's 16 × 16 masks from the Surface_format Dither_* goldens): Dither_Opaque_Ranges BAD → ok; blended colours are dithered with the 8-bit blend result's low bits, which hardware does not do (see "Settled by hardware") | surface_format_tests.cpp |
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
    polygon smoothing. SET_SMOOTHING_CONTROL (0x1D7C) is implemented; its
    MultisampleEdges pages match on CENTER_1 and SQUARE_OFFSET_4 with
    multisample on. CENTER_CORNER_2's corner sample and the multisample-off
    rows are held for cost, and the polygon smoothing row (NoMS PS) differs.
15. **Smaller format and surface gaps.** *(Done.)* YUV textures 0x24 / 0x25,
    B8 and G8B8 render targets, the scanout gamma ramp, invalid depth
    functions; also A8 and YB16YA16 texels (Texture format).
16. **To confirm with a test (status c).** Combiner write order when AB and
    CD target one register, or blue-to-alpha meets an alpha-portion write
    (Xermu and xemu disagree; no golden page tells them apart, so Xermu's
    order stays). The FOG register when fog is off. Anisotropy. Dithering
    of blended colours on 16-bit surfaces (opaque colours are done, see
    the dithering row).

The best follow-up for all of these is the golden-image comparison: every
item marked with a test above should show as a diff in that suite before and
after the fix.

## Settled by hardware

Questions from "Needs hardware" that nxdk_pgraph_tests pages now answer with
hardware goldens (the pages and their `@tc` notes are upstream). "Xermu"
gives the state against those goldens (Intel, golden harness, BAD = more
than 20 mismatching core pixels).

- **Combiner: AB, CD and SUM outputs to the same register.** *Hardware*
  (Combiner SameDestination): the CD value survives in every combination,
  RGB and alpha, including AB + SUM where CD itself is discarded. *Xermu:*
  matches (0 mismatching pixels).
- **16-bit dithering.** *Hardware* (Surface format Dither_R5G6B5_On /
  Dither_X1R5G5B5_On): each field stores the truncated value or one more;
  for dropped bits n, exactly n/8 of each 4 × 4 tile's pixels are
  incremented in 5-bit fields (n/4 in R5G6B5's 6-bit green). The patterns
  repeat every 16 pixels in x and y, half coverage is a one-pixel
  checkerboard, and they are not nested from one level to the next. Red and
  blue share a pattern, green has its own (also X1R5G5B5's 5-bit green).
  Blending is dithered too. With dithering off the store truncates
  (the _Off pages). Dither_Opaque_Ranges / Dither_Anchor: the masks depend
  only on the dropped bits and are anchored to the surface origin;
  R5G6B5's 6-bit green at level k uses green's 5-bit pattern at level 2k.
  Blended colours (Dither_Blend_Model, the blended rows): the pixels
  incremented rise by one eighth per source grey step (alpha 0x80 over
  0x00: none for 0x80-0x84, 1/8 at 0x85 .. all at 0x8C in red and blue),
  not with the blended value; no rule found yet. *Xermu:*
  (nv2a_dither.glsl) _Off pages, Dither_Opaque_Ranges and the opaque rows
  of the _On pages match; the _On pages' blended LSB rows, Dither_Blend_Model
  and Dither_Anchor's blended sections stay BAD.
- **Destination expansion of 16-bit surfaces when blending.** *Hardware*
  (DstExpand_R5G6B5 / _X1R5G5B5): the stored words of the page, e.g.
  DST_COLOR, ZERO with source 0x80 stores 7, 8, 3, 0, 16 from 5-bit fields
  15, 16, 7, 1, 31. *Xermu:* matches with its bit-replicated destination.
- **W-buffer polygon offset: the slope's reference point.** *Hardware*
  (W buffering OffsetRef_ClipTop0..3, OffsetRef_ClipLeft0..3, printed
  DIFF): with the window clip top edge at rows 100..103 the gradient is
  evaluated at row 103 for all four (a 4-row tile, as Xermu's fit R.y =
  103 with k = 1 shows). With the clip left edge at columns 440..443 the
  fit gives R.x = 441 for 440 / 441 and 443 for 442 / 443, but only with
  an x gradient scaled by about 0.918, which no rule explains yet.
  *Xermu:* OffsetRef_ClipTop2_ZB and ClipTop3 ok, the other 14 pages BAD
  (18 to 393 pixels); open.
- **Infinite attenuation times a small spot factor.** *Hardware*
  (Lighting spotlight AttenSpotEdge_C0, AttenSpotScale_*): with attenuation
  (0, 0, 0) every lit pixel is saturated with no gradient at the edge;
  falloffs {0, 1, 0}, D3D 0.5 and 1.0 light out to the outer cone, D3D 2.0
  is black where the normalised cone factor is at or below 0.17 (minus its
  first falloff coefficient). Attenuation 2^k with the spot factor divided
  by 2^k gives the same ramp for k = 0, 24, 64, 120 and black for k = 126.
  *Xermu:* AttenSpotScale_Inf ok; AttenSpotEdge_C0 (336 pixels at the
  edges) and AttenSpotScale_Finite (1386) BAD.
- **Rasterising corners with w ≤ 0 or tiny w.** *Hardware* (W param
  corner_w_*, each picture described in its `@tc`): with the third
  corner's clip x, y scaled with its w, so that its screen position stays
  the same, and w = 2^-20, no red, green or checkerboard shows: bright blue
  (0, 1, 254) on the left, dark blue (0, 1, 127) on the right, a jagged
  boundary near x = 320; with w = 2^-40 every pixel is (0, 0, 128). A
  program gives the same pictures as the fixed function. *Xermu:* the
  six ff_fixed pages (w = ±1, ±2^-20, 2^-40, 2^-64 with the clip
  position fixed) and prog_w1 match; ff_scaled / prog w2^-20 (4341 pixels)
  and w2^-40 (852) BAD.
- **Fixed-function colour precision.** *Hardware* (Lighting accumulation
  ColorPrecision-*): the lit colour is rounded to the nearest 1/255
  (k / 1024 gives 0x00 for k = 0..2, 0x01 for 3..6, 0x02 for 7..8), with no
  finer steps after the combiner scales it by 4 or 16. *Xermu:* matches
  (3 / 3).
- **DOT_ZW on Z16, float zeta and HILO formats.** *Hardware* (Pixel shader
  DotZW_Z16, _Z16F, _Z24, _Z24F, DotZW_HILO_*): on fixed-point zeta the
  quotient is stored in zeta units with the fraction truncated (Z16:
  1.5 → 0x0001, 65535 and larger → 0xFFFF); on float zeta it is stored as
  the float-zeta encoding of the quotient (Z16F 1.0 → 0x7000, Z24F 1.0 →
  0x7F0000). The HILO mappings take HI from the alpha and red bytes and LO
  from green and blue for every 32-bit texel format. *Xermu:* matches
  (18 / 18).
- **Fog factor quantisation.** *Hardware* (Fog exceptional value
  FogQuant-linear): factors k / 255 + 0.75 / 255 read back k: the factor is
  truncated to 8 bits. *Xermu:* matches.
- **Fog with an infinite or NaN distance times a zero multiplier.**
  *Hardware* (InfNaNMul-fog_x, bias 1.375): in the four exponential modes
  +inf · 0, -inf · 0 and signalling NaN · 0 give the factor of 0 · 0; in
  both linear modes they give 255. Quiet NaN · 0 and ±inf · 1 give 255, 0,
  0, 0, 255, 255 across exp, exp2, exp_abs, exp2_abs, linear, linear_abs.
  *Xermu:* BAD (2298 pixels); not yet changed.
- **Attribute value exactly on a texel boundary.** *Hardware* (Texture
  perspective enable TexelTies_*): every pixel samples the higher-indexed
  of the two texels at its centre, in s and in t, whatever the diagonal,
  starting vertex, winding, coordinate direction or perspective setting.
  *Xermu:* matches (4 / 4) with its tie rule (sample_level()).
- **Convolution kernel footprint.** *Hardware* (Texture filter
  Convolution2DKernel*): the kernel is centred on the texel that contains
  the sample point (an edge selects the texel to its right or below) and
  does not move with the fraction. *Xermu:* matches (4 / 4).

### Round 2 (nxdk_pgraph_tests #401-#422, hardware results 2026-12-13)

"Xermu" gives main (8898c0ba's NV2A code) → this change, on the e7644d50e
disc against the published goldens.

- **Fixed-function w.** *Hardware* (FF_w_exceptional): denormal w of
  either sign draws as w = +2^-64; |w| is clamped to [2^-64, 2^64]; a
  negative or NaN w draws nothing. *Xermu:* 3/4 → 4/4 (FF_W_NaN: a NaN w
  is made negative). With the round's changes together, W_param
  ff_w_zero_inf_* (12 pages) went BAD → ok; which change fixed them was
  not isolated.
- **Fixed-function composite transform rounding.** *Hardware*
  (FF_composite_rounding): the composite matrix runs on the vertex
  programs' MAC (products truncated, the 2^-28 sum window), row vector
  convention; points, quads and triangles at one z store one depth word.
  *Xermu:* 7/8 → 8/8 (PrimitiveDepth: z = 2^24 - 2 stored FFFFFF until the
  fixed function and points took the exact-depth path).
- **Huge screen x, y.** *Hardware* (Huge_screen_xy): finite coordinates up
  to 2^127 are used as they are; FLT_MAX and infinity saturate per axis to
  2^127; a program draws the same. *Xermu:* 0/2 → 2/2 (saturation at 2^127
  instead of 2^40; the 1/16-pixel snap no longer overflows from 2^124).
- **Polygon offset slope** (Polygon_offset_slope): offset = factor ×
  max(|dz/dx|, |dz/dy|), added before the depth is truncated. *Xermu:*
  4/4 on main already.
- **Screen z precision and viewport z** (Screen_z_precision): z is stored
  one word per unit up to FFFFFF and saturates above, fractions truncate,
  the same for programs and the fixed function; the fixed function adds
  SET_VIEWPORT_OFFSET x, y and z (xemu's vsh-ff.c adds only x and y) but
  not SET_VIEWPORT_SCALE; float zeta is
  z interpolated at the pixel centre with the mantissa truncated to 16
  bits. *Xermu:* 7/8 → 8/8 (the viewport z offset).
- **DOT_ZW precision** (DotZW_gradient): z and w are interpolated to the
  pixel centre, divided per pixel and the quotient truncated. *Xermu:* 8/8
  on main already.
- **UB attribute fill** (UB_attribute_fill): missing UB_OGL components
  read (0, 0, 0, 1). *Xermu:* 1/1 on main already. UB_D3D with fewer than
  4 components raises a PGRAPH error on hardware (PR #410 discussion).
- **ABS_PLANAR fog and the fog plane's w** (Fog_eye_space_W): see the fog
  distance row. *Xermu:* 34/38 → 38/38 (MVZeroW-abs_planar-*, ConstEyePos-lin,
  ConstEyePosSign-lin).
- **Thin aliased lines** (ZPassLineWidth, PRs #460 and #463, `@tc` per
  line): no 1-pixel minimum. A line covers the pixels whose centres lie
  less than width / 2 away, plus those exactly width / 2 above it
  (horizontal) or to its right (vertical); widths 1/8 and 1/2 off a pixel
  centre draw nothing, and every ZPASS report equals the pixels drawn.
  *Xermu* (c6750896): 144 of 144 lines, all 3 legs (main 517ea738: 128,
  its 16 misses all multisampled widths 1/8 and 1/2 drawing one pixel).
  The six goldens with these lines (c7efad4, colour and depth images) are
  pixel-exact on f828f7b8 (CPU parser; 0 core pixels on the other legs).
  Line_width Line_0000.1-.7: 1761-3304 → 194-1152 px off, the rest one
  colour level (interpolated-colour rounding, a fit) and about 15 isolated
  pixels per page on sloped lines.
- **Unsmoothed line coverage** (Smoothing UnsmoothedLineCoverage, PR #462):
  vertices floored to 1/16 pixel; a centre on the edge is covered only
  when the line lies to its left or directly below it; multisample off:
  per major-axis step, the width measured along the minor axis, start
  pixel drawn, end pixel not; multisample on: a rectangle with
  perpendicular ends, thickness width × (major + minor / 2) / length.
  *Xermu:* 48 of 48 cells on main already (truncation to 1/16 equals the
  floor for positive screen coordinates). Against the golden (c7efad4, on
  f828f7b8): 0 core pixels on all 3 legs; on the CPU parser 46 pixels
  differ, each by one colour level.
- **Smoothed line coverage** (Smoothed_line_coverage, raw samples): per
  pixel (every sample of a pixel alike), n/8 coverage stores 32n - 1, a
  one-pixel box filter across the line, vertical lines centred 1/8 pixel
  right of horizontal ones. The line's ends cut whole pixels too (Line_width
  @tc AntiAliasedSurfaceLS_*: the three AA panels identical). *Xermu:*
  0/3 → 3/3; Line_width AntiAliasedSurfaceLS_0001.4 BAD → ok,
  AntiAliasedSurfaceLS_0002.0 ok → BAD (core pixels 7 → 24, differing
  pixels 6563 → 2136; the remaining error is on the diagonal line, whose
  coverage model is open); AntiAliasedSurfaceLS_0001.0 stays BAD.
  **Diagonals (later):** the coverage is a count of eight points per pixel,
  one per eighth column and row, ((2i + 1) / 16, (2 (3i mod 8) + 1) / 16);
  for axis-aligned lines that equals the box filter. A y-major line takes
  its distance 1/8 pixel further up as well, the ends cut points (start in,
  end out) and a point on an edge is covered. Fitted on the four
  AntiAliasedSurfaceLS pages' Center1 panels: all 1772 coverages of both
  diagonals and the vertical lines, one row order out of 8!, while no box
  filter fits. *Xermu:* AntiAliasedSurfaceLS_0001.0 and 0002.0 BAD → ok
  (Line_width 69/69), differing pixels 1340-2640 → 24 per LS page (one
  point at the steep diagonal's first and last pixel); Smoothing_control
  and the 3D_primitive *-ls pages 20-35 % closer.
- **DOT_STR_3D on cube and volume textures** (Dot_STR_3D_cube_q): a cube
  map is read as its +X face at ((1 + s) / 2, (1 - t) / 2) whatever r and
  q (q = 0, 1, -1 alike); a volume texture is read at (s, t, r), q
  ignored. The cube_q pages have |s| = 1 and can't tell (1 + s) / 2 from
  (1 - s) / 2; Texture_cubemap DotSTR3D_* (small s and t, clamp-to-edge)
  read column 32, which only (1 + s) / 2 gives. *Xermu:* 1/3 → 3/3, and
  the six Texture_cubemap DotSTR3D_* pages stay ok (the q = 0 fit they
  matched before is gone).
- **Window clip and occlusion counts** (ZPass_pixel_count ZPassClip*):
  window clip right and bottom edges are inclusive; clipped pixels are not
  counted. *Xermu:* the four ZPassClip pages match on main already.
- **2D blend and lines on 16-bit surfaces** (2D_Blend_Formats
  Blend_16bit_Line_Pack): solid line colours are truncated, X1R5G5B5's X
  bit is written as 1 (84F0 / C270 for 0x00879F87); BLEND_AND on 16-bit
  formats stores R5G6B5 39E7 / 01E0 (beta 0x3C) and 7BEF / 0400 (0x80),
  X1R5G5B5 9D07 / 80E0 and BDEF / 8200 for white / green over black: the
  same source green differs by one in its second pixel, as a dither would
  give. BLEND_AND with NV062 A8R8G8B8 raises a PGRAPH format exception.
  *Xermu:* BAD on main and here: the page reads 0000 for every word, also
  the line's, so the operations on the test's own system-memory buffers
  are not seen by the CPU; 16-bit BLEND_AND is not implemented.
  envytools (docs/hw/graph/2d/intro.rst) orders the 2D pipeline blend,
  then dither, which fits the dither-like difference; its blending and
  dithering sections are empty, and xemu's image blit has no BLEND_AND
  for 16-bit formats, so neither settles the values.
- **States the hardware rejects.** Combiner blue-to-alpha with an
  alpha-portion write to the same register (PR #374 / #407) and undefined
  blend factors / equations (#409) raise PGRAPH exceptions; lighting with
  a vertex program (#379 / #408) carries state over from earlier draws and
  is not deterministic. No test can settle what a title would see, and no
  title is known to do it.

### Rounds 3-5 (nxdk_pgraph_tests #427-#443, hardware results 2026-12-17)

Round 3 has goldens (nxdk_pgraph_tests_golden_results e656559), rounds 4/5
since 5624015f (FactorCurves, ExplicitQ_UnitRatio, VertexSide,
tiny_w_readout, OffsetSetup_*, huge_z_vertex). "Xermu" is main 40648c55, CPU
and GPU parser (the round 4/5 pages are byte-identical on both); the later
entries give main fc1dee17 and the change.

- **Projective divide s / q.** *Hardware* (Texture_projective_2D
  ExplicitQ_UnitRatio): c = q reads just below 1 except for a power-of-two
  q; 3EEDB6DB needs c = q + 2 ulps. Around whole ratios the hardware reads
  N from 1.02 ulps past N (q 3C64703D, N -31) but only from 3.9-4.4 ulps
  (q BD89FF6B, 3D649DCC, BC981F1E). *Xermu:* 5 → 2 mismatching cells. The
  divide is s times the vertex unit's RCP (hw_rcp1), rounded toward zero.
  The rows N ±31 at +1.02 ulps are still wrong: the model reads them before
  N. The q-gradient row (hardware MM up to k = 3, Xermu up to k = 1) is
  also still wrong.
  With the product truncated to 24 bits, each cell bounds the error of
  1 / q (in ulps of its magnitude): q 3C64703D needs [0, +0.625], above the
  exact value, while the vertex unit's RCP gives -0.908. q 3D649DCC, almost
  the same significand, needs [-1.75, -0.5]. No reciprocal built from a
  5- to 8-bit seed and two Newton-Raphson steps of any tried width fits
  every row (best: 2 rows off). So either the texture unit's reciprocal is
  not the vertex unit's, or c and q reach the divide already changed by the
  interpolator (the q-gradient row points to the interpolator). Open.
- **Two-sided lighting side.** *Hardware* (Lighting_Two_Sided VertexSide):
  the side comes from the triangle's winding, not per vertex. Back lighting
  uses -N and -N.H. A side gets specular only where its own N.L and N.H
  are both > 0. *Xermu:* matches every readout except the specular at
  N.H 0.6: 0x5E against the hardware's 0x5D. That value is 93.5 / 255,
  exactly on the rounding tie. The exact specular is
  (0.6 - 0.170208) / (1.68563 - 0.855843 · 0.6) = 93.5027 / 255. The
  fixed-function colours take 0.002 of a step off (ColorPrecision-HalfStep,
  which allows up to 0.0625). 0.004 makes VertexSide match (1204 → 0 px)
  but was not adopted: on the CPU golden sweep it moves Material_alpha
  MatA_SVSpec_* (+42 px each) and Specular_back ControlFlags_FF (+211) away
  from their goldens while SpecParams_FF_* move closer (net -86 exactly
  matching pixels). A constant offset is not the mechanism (open).
- **Huge z vertex.** *Hardware* (Depth_Clamp huge_z_vertex): a clamped depth
  is reproduced exactly by a second clamped pass (equal# 1024 in every cell;
  equalZ 040094 800000 x5). *Xermu:* matches every readout.
- **Fog factor curves.** *Hardware* (Fog_eye_space_W FactorCurves, partial
  lists in the `@tc`):
  - LINEAR steps first at k 10 and reads 0 from k 2033.
  - EXP2 steps first at k 33 and reads 1 from k 1953.
  - EXP never reads 0. Its last steps sit on a coarse grid: k 1377, 1441,
    1505, 1569, 1697, and 1 from k 1889.

  *Xermu:* LINEAR first at k 9 and 0 from k 2032. EXP2 first at k 39 and 1
  from k 1971. EXP reads 0 at k 2047.

  The golden image gives every k. LINEAR fits f truncated to 12 fraction
  bits, plus one of them, times 255, truncated: 0.0625 reads 15, not 16.
  The same rule fits Fog_param's FogParam*-lin quads (0.01 steps, off the
  1/4096 grid) in all but 2 of 2560 quads; f + 2^-12 without the
  truncation does not (it fits FactorCurves but misses 3 to 4 quads per
  page, and moves Fog_gen further away, as the Emusyne probe's
  floor(255 f + 63/1024) did). *Xermu (this change):* LINEAR 123 → 0 of
  2048 cells. On the golden sweep of the Fog suites (both parsers) the
  exactly matching pixels grow by 119084: Fog_gen's FogGen_VS-linear*,
  -fog_x and Fog_eye_space_W's MVScale / MVZeroW / VertexW planar pages and
  FogZeroBias-lin(_abs) now match exactly; the radial and Fog_param
  -0.25 / -0.50 pages keep a few quads (no page changes status).
  EXP (516 cells off by 1) and EXP2 (399) are not changed: both are within
  1.5 of the reference curve, with an error that drifts in smooth segments
  and jumps between them. For small factors the steps lie on a grid of k:
  EXP2 every 16 k from 1369 to 1529, every 32 to 1713 and every 64 from 1761
  (offsets 9, 17, 33); EXP every 32 from 1105 and every 64 from 1249 (1313,
  1377, ..., 1889). The step positions point to a coarse input to a table
  with interpolation; no tried quantization of the exponent fits.
- **Tiny w interpolation.** *Hardware* (W_param tiny_w_readout):
  - The texture rows c and -16u match Xermu.
  - +1u reads 2048 from k 28 (Xermu from k 32).
  - -1u reads 2048 from k 28 (Xermu 2047 at k 28-40).
  - rgb reads 08CF 01FB 01FE x4 00FF x3 (Xermu 07CF 01FB 00FF x7).
  - ramp reads 90CF 81FB 80FE x4 80FF x3 (Xermu 91CF 81FB 80FF x7).

  Not changed. The golden image shows the rgb k = 16 cell (0, 1, 254)
  everywhere, even at the tiny-w tip, where exact interpolation gives
  (0, 0, 255): the hardware's perspective weights do not reach 0 and 1 there,
  while they do for k >= 32. Xermu takes these weights from the host GPU's
  interpolation; matching needs a model of the hardware's (open).
- **W-buffer polygon offset.** *Hardware* (W_buffering OffsetSetup_*):
  - The offset depends on the vertex order.
  - The X-plane rows read 65536 · w² · d(1/w)/dx at an absolute x.
    FTS, TSF, C, B, and H/R in y, take x 163.0 (y 3.0) for every shift p.
    That is Xermu's 4 floor(L / 4) + 2 column rule without the
    60152/65536 scale.
  - SFT reads exactly 60152/65536 of that (403283 421475 440927 461755).
  - The reversed windings STF and FST take the right-end rule, x =
    2 floor(R / 2) + 1 (15782 15652 15782 15652). TFS reads 17079 16938,
    about 10 px left of that.
  - Sub-pixel shifts change nothing beyond ±3. ZS0 reads 0x144 one row
    below S in Subpixel rows k 0, 3 and 5.
  - RoofSplit: with clip left 0, T1/T3 read 6510 and T2/T4 31938. With
    clip 150, T1c/T3c read 6466 (6467 at s1), T2c 44202 (44201 at s7) and
    T4c 31938.

  *Xermu (before):* every X-plane row read the SFT values; RoofSplit clip 0
  read 6466 / 30999 and T4c 30999.
  - The values are 65536 (w(x - ½) - w(x + ½)) at absolute centres. FTS,
    TSF, C and B take x 163, STF and FST x 2 floor(R / 2) + 1. RoofSplit
    reads row 2 for T1 (6510), row 0 for T1c (6466), row 326 for T2 and T4
    (31938) and row 366 for T2c (44202).
  - Of two top vertices, the one the winding leaves the top edge from
    picks the end: left for the SFT winding, right for STF.
  - The scale goes with the vertex order, not the plane. SFT and TFS are
    the only rows whose first and third vertex share w. SFT reads 1 -
    5384/65536 of the left-end value, TFS 1 + 5384/65536 of the right-end
    value (17079 16938). The scale's origin is not known.
  - The first row of centres is ceil(top - 0.5), not floor: T2's clipped
    top 324.4 gives row 4 · 81 + 2. A window clip edge at column 0 does not
    count as a cut (T1 row 2). A cut by a window clip edge c > 0 takes
    row 2 floor(s / 2) with column 2 floor(c / 2) (T1c row 0).

  *Xermu (this change):* OffsetSetup_Shape matches every value (B +1).
  The Subpixel values are within 3. RoofSplit reads 6510 / 31936, and T2c
  44201. Still open: ZS0 0x144 below S in Subpixel k 0, 3, 5 (Xermu: none)
  and B's ZS0 0x144 (hardware 0x145). Both are the interpolated w at a
  pixel centre that lies on an edge of constant w = 325 (Xermu: the host
  GPU's 1 / gl_FragCoord.w). RoofSplit's T2 and T4 at row 326 give 31935.98
  in exact arithmetic (Xermu 31936), the hardware 31938: 6 · 10^-5 more,
  about 2^-14. The VertexSide specular (above) also lands about 2^-15 below
  the exact value, so the setup may compute with fewer bits than fp32.
  - An empty reference quad. The _ZB dumps give each triangle's offset
    exactly (ZS1 minus ZS0 at every pixel, against the exact plane w;
    intervals about 10^-8 wide). In WBuf24D_ClipF-150-032 the quad's upper
    triangle, cut by clip top 32, reads 75289.22: the gradient at row 32,
    not 34. Its reference column pair (294, 295) holds no pixel centre of
    the triangle in rows 34-35, only (295, 32). *Xermu:* when
    none of the reference quad's four centres is covered, it moves up one
    quad. ClipF-150-032_ZB goes from 15924 core pixels to 0. No other
    documented value moves (model check).
  - Precision. Away from the constant-w edge, the per-triangle offsets
    differ from exact arithmetic by -7 · 10^-6 to +6 · 10^-5. They differ
    per triangle of one plane (FloorQuad T1 -1.0 · 10^-6, T2 -5.6 · 10^-6)
    and are exact within about 1 px of the edge. No reduced-mantissa
    variant (16 to 24 bits, any stage) fits. LargeZ reads exactly 255/256
    of the exact 65536 / 480. Open; the hardware tests proposed are in the
    wbuf agent's hw-questions.md.
- **Long immediate primitives.** *Hardware* (High_vertex_count
  LongPrimitives-*): a strip, fan or line loop of more than 65536 vertices
  is drawn whole. *Xermu:* inlinearrays and inlineelements are ok.
  inlinebuffers goes BAD (143413) → ok: an immediate strip or fan now goes
  on from its last vertices when the records run out. The line loop is
  still cut at the end of the records: thin lines, under the BAD rule.
  *Xermu (this change):* a line loop is drawn in open parts (line strips)
  that go on from the last vertex, and the last part ends at the loop's
  first vertex: inlinebuffers 2607 → 0 px.
- **VS point size with point params.** *Hardware* (Point_size
  VSPointSize_Clamp): oPts 3, 31, 33 and 63 draw 4, 32, 34 and 64 wide
  centred on a pixel corner, and 3, 31, 33 and 63 wide centred on a pixel
  centre. 62.5 draws 62 / 63, and 64 and 100 draw 64 / 63. First fitted
  as oPts + 1/16, capped at 63.9375 (BAD 192 → 0 px). Since 2026-12-29
  (2f5a9a6f) the point edge rule below explains it instead: oPts acts as
  SET_POINT_SIZE, capped at 63.9375, and the +1/16 is gone.
- **Point edges.** *Hardware* (Point_size PointSmoothOff_* `@tc`, PR
  #461): without point smoothing a pixel centre exactly on the square's
  edge is covered on all four sides, except for power-of-two sizes (left
  and top only); size 0 covers the one pixel holding the point; the fixed
  function's +0.53125 acts as +0.5. *Xermu:* the square grows (or, for a
  power of two, moves up-left) by 1/256 pixel in `nv2a_draw.vert.glsl`;
  the 8 PointSmoothOff pages 2-5354 px → 0 px off.
- **Fixed-function point size precision.** *Hardware* (PointParams_FF,
  mean width over 16 sub-pixel phases):
  - 16, 8, 4, 10, 14 and 6 read 1/16 less.
  - 18 reads 18.0625.
  - The clamped sizes read 63.5625 and 63.9375.

  Every row fits this model: the attenuation goes to the multiple of 1/128
  below it, then times the range plus the min size. That is clamped to
  [min, min + range]. Add 1/16 when the range is not 0, and cap at 63.9375.
  Range 0 with min 8 reads 8.0000. *Xermu:* BAD 146 → 0 px. The model is
  fitted, not derived.
- **16-bit blit dither.** *Hardware* (Blend_16bit_Dither_R5G6B5 /
  _X1R5G5B5): the 4 x 4 tiles are the 3D dither table read one row down,
  except for 1 and 5 eighths, which take it three rows down. *Xermu:* 96 /
  64 → 0 / 0 px (Op_BLENDAND and Op_*PRE matched both rows already).
- **BLEND_AND_PREMULT destination weight.** *Hardware*
  (PremultBeta4Channels): each channel adds the source times its beta4
  byte to the destination times 1 - beta4's alpha, saturating at FF.
  *Xermu:* 194 → 0 px. The 16-bit formats take the same weight; that path
  is untested with unequal beta4 bytes.
- **Alpha ramp placement.** *Hardware* (Alpha_func AlphaRampPlacement): the
  N band's 0.495 → 0.505 gives 170 px of 0x7F, not 200: the vertex alphas
  act as if rounded to 8 bits (126 → 129) before they are interpolated. A
  rising ramp reads one step higher than the rounded exact value (0x7F two
  pixels left) in the triangles TL TR BR and TR BR BL, the falling ramp
  there reads the rounded value; TR BL TL is the other way round. The quad's
  second triangle TL BR BL moves the 0x7F columns by 0, 1 or 2 pixels from
  row to row, in the same direction for both ramps (a position, not a
  value, error), and the falling ramp skips 0x7F in row 12, at x 318 - 321,
  next to x 320. *Xermu:* colours are the host GPU's interpolation, rounded:
  68 px (both ramps on the rounded value, no row jitter). Matching needs a
  model of the rasteriser's attribute setup and stepping (open; it is the
  same question as tiny w and the w-buffer ZS0 rows above).
- **Not yet compared in detail** (BAD on main): none of rounds 3-5.
  Color_zeta_overlap ZetaIntoColor / ColorIntoZeta_ZB print
  "Nondeterministic". AnisoTaps-1/2/4/8, DXT1_GreenTopEnd,
  QuantizationPoint and PerspectiveOff_W are ok.

### Round 7 (nxdk_pgraph_tests #464, specular, hardware results 2026-12)

abaire's console runs, written up in the Specular `@tc` notes (upstream
b7f2e3890). HalfVectorAttenuation and Limits have no published goldens yet:
"Xermu" compares their readouts with the notes, on a disc built at that
commit (CPU parser, GPU parser and uber shader byte-identical). The goldens
came later (golden results c7efad4): on f828f7b8 both pages are pixel-exact
against them, the three legs byte-identical.

- **Half vector and attenuation share a register.** *Hardware*
  (HalfVectorAttenuation): a light's SET_LIGHT_INFINITE_HALF_VECTOR and
  SET_LIGHT_LOCAL_ATTENUATION are one register; dwords 0 and 1 of either are
  latched and the write of dword 2 of either stores all three, so the last
  completed write is both the half vector and the attenuation. Other lights
  and the other light registers do not touch it. *Xermu:* the parser
  (`kelvin_method()`) latches and stores the same way; every readout of the
  page equals the note (main: the half vector never changed, the point
  light read its own attenuation).
- **Specular limits.** *Hardware* (Limits, SpecParams_FF): an infinite light
  under an infinite viewer gives (x + p0) / (p1 x + p2) on x = N.H, a
  negative N.H too, params 3-5 unused, not clamped to 1; with LOCALEYE (and
  for local lights) x = (N.H)^2 on params 3-5, 0 for N.H < 0. N.L = 0 is
  lit, N.L < 0 not. A local light's half vector without LOCALEYE is
  normalize(L + SET_EYE_DIRECTION), the eye direction as given (0 for
  N.H < 0); with LOCALEYE the eye direction has no effect. *Xermu:* all
  readouts follow these rules (main: N.L = 0 rows black, the LOCALEYE
  N.H < 0 row lit, the eye direction ignored).
- **Negative denominator.** The notes give 0 where the numerator or the
  denominator is negative. The pages show it with one light under
  SEPARATE_SPECULAR, where a negative factor also reads 0 (the colour
  clamps). Xermu keeps the negative factor for a positive numerator over a
  negative denominator: making it 0 turned (CPU parser) 12 Lighting_control pages
  without SEPARATE_SPECULAR (the darkened diffuse), Specular
  SpecParams_FF_InvMechAssault and five Specular_back SpecParams_FF pages
  (the other light's sum) from ok to BAD. A numerator ≤ 0 gives 0.
- **Golden pages.** Specular, Specular_back and the six Lighting suites,
  all three legs, against main a90c71da: Specular_back
  SpecParams_FF_Pow2_0 BAD → ok (37 core pixels → 0); Specular
  SpecParams_FF_Pow0_1 / Pow1_0 2 → 0; no page from ok to BAD.
- **Probe Q2** (Emusyne hardware research, raddad772: tx_spec, tx_twoside,
  tx_lights, the infinite-viewer specular that the console left black):
  tx_spec 27 → 30 of 30 and tx_twoside 16 → 20 of 20 lines match, tx_lights
  48 → 50 of 55 (the rest: the 7F/80 rounding and the FFFFFFFF light cases).
  Which of the rules above it takes was not isolated.

### Emusyne hardware probe (Emusyne hardware research, raddad772, CC-BY-4.0)

Console reference: github.com/raddad772/emusyne-hw-research, xbox/reference
and HARDWARE_NOTES.md; Xermu runs the probe's emulator build under HLE and
compares section by section (differing lines main -> this change).

- **PASS_THROUGH output.** *Hardware* (px_c4, px_r15; notes: "PASS_THROUGH
  outputs floor(255 x + 63/1024)"): 0.25 stores 3F, 0.75 BF. xemu's psh.c
  clamps and lets the output round. *Xermu:* px_c4 1 -> 0, px_r15 26 -> 4;
  Texcoord_carryover, Pixel_shader, Texgen_normal_map and
  Texgen_with_texture_matrix move closer to their goldens (no status change).
- **Final combiner V1 + R0 sum as input A.** *Hardware* (px_c1_final
  f.sum/2.*): unclamped, A reads the 9-bit sum's low 8 bits (256/255 reads
  0); B keeps the full sum (Combiner SpecularR0SumFlags), D saturates.
  *Xermu:* px_c1_final 15 -> 0. Only the unsigned identity mapping of A is
  measured.
- **MUX_SELECT_LSB with a negative alpha.** *Hardware* (px_c5 -texel rows):
  bit 0 of the two's complement byte, -k as k. *Xermu:* px_c5 6 -> 4.
- **Linear fog factor.** The notes give floor(255 f + 63/1024) (tx_fog). Not
  adopted: the probe's linear rows then match, but Fog_gen and Fog_param move
  further from their goldens (one step low where main is one step high), so
  the per-pixel fog distance or the mix is not exact yet. Resolved by
  FactorCurves (Rounds 3-5): f is truncated to 12 fraction bits before the
  1/4096 is added, which keeps Fog_gen's off-grid factors one step lower.
- **Lit colour sum.** *Hardware* (nxdk_pgraph_tests Lighting_accumulation
  ColorPrecision-Threshold, the lowest input giving each byte for 14 colour
  sources): unlit and vertex program colours are truncated to 13 mantissa
  bits; with lighting each input is rounded to 13 mantissa bits, halves up,
  the carry passing through the low 8 of them only; the terms add in order
  from the scene ambient colour, each step truncated to 13 bits, a product
  added exact; the specular curve's output acts as if times 1 - 2^-13; the
  byte is the nearest, halves up. *Xermu:* `lit_in()`, `lit_mad()` and
  `hw_curve()` in `nv2a_xform.glsl`, `nv_trunc13()` / `nv_colour8()` in
  `nv2a_convert.glsl`; test_nv2a_xform reproduces the table (the VS row is
  the unlit one). The spot curve shares `hw_curve()` (untested on its
  own). Interpolated colours are truncated to 15 mantissa bits before
  rounding: a fit to gradient pages, not a known width. The normalised normal and an infinite
  light's N.L and N.H use the MAC's dot and RSQ (Lighting_normals
  RotatedModelView: 0.7 x N.L must read B2h, i.e. N.L just below 1).
- **Open from the probe:** X1A7 X bit on draws that leave the colour unchanged
  (px_r3, px_r9: the surface store skips pixels equal to RAM's decoded colour);
  point-sprite coordinate blue channel (px_r15); interpolated vertex colour
  precision (px_c1_input, px_c5 vertex-alpha rows).

### Anti-aliased sample points (Smoothing_control MultisampleEdges)

Fitted against the hardware images, sample by sample, with the vertices on the
1/16 pixel grid (floor, as `nv2a_xform.glsl` already snaps them). Every sample of
the MS, NoMS and MS PS rows of all three modes matches:

- CENTER_1: the pixel's centre. CENTER_CORNER_2: the corner (0, 0) for the left
  sample in memory, the centre (½, ½) for the right one. SQUARE_OFFSET_4: (0, 0),
  (½, 0), (0, ½), (½, ½) for the top left, top right, bottom left and bottom right
  samples.
- With SET_SMOOTHING_CONTROL's multisample enable off, every sample of a pixel
  takes the centre's coverage. MS PS equals MS (polygon smoothing needs
  multisample off).
- The NoMS PS row (polygon smoothing) is the same on all three surfaces, per
  pixel. Xermu's 8-point pattern for it is fitted, not exact (open, P3).
- Points exactly on an edge occur nowhere in these images, so the tie rule
  (top / left) is still an assumption.

Xermu shifts triangles on anti-aliased surfaces by half a sample, which puts
Vulkan's sample centres on these points. That alone is exact for SQUARE_OFFSET_4
with multisample on, and for CENTER_CORNER_2's x positions and its centre
sample. Lines and points are not shifted: the Line_width AntiAliasedSurface and
Smoothed_line_coverage AA pages move away from hardware with the shift. Their
sample points are P4.

**Held: CENTER_CORNER_2's corner sample and the multisample-off case.** Both need
a test in the fragment shader on a triangle grown so that every sample with a
tested point inside gets a fragment. That version made every MS / NoMS / MS PS
sample of the three pages exact. It was measured on Galleon in game (60 guest s,
3 alternating pairs, AC, clock pinned at 1000 MHz) against main:

| Build | Wall s | GPU s |
|---|---|---|
| main | 95.6 (95.5–95.7) | 48.33 (48.23–48.41) |
| shift only | 96.4 (1 run) | 48.26 (1 run) |
| fragment test, 1 pixel growth | 114.0 (113.9–114.1) | 65.89 (65.82–65.92) |
| fragment test, per-edge growth, discard before the interlock, 32-bit edges (1 run) | 110.3 | 61.43 |
| fragment test, no growth (wrong output; cost isolation only, 1 run) | 106.5 | 55.24 |

Fuzion Frenzy measured the same on main and with the test (within noise). The
held commit and the cheaper variant are kept outside the repository. A design
that rasterizes these surfaces with Vulkan multisampling at custom sample
positions (`VK_EXT_sample_locations`, with a runtime check and a fallback) is
the planned way back. That version also needed the test only for triangles
with all three w positive: Vulkan clips a triangle with a vertex behind the
eye, whose x / w cannot be tested (Galleon in game showed a wrong image in the
top left of the screen without this guard).

Line_width AntiAliasedSurfaceLS_0002.0 (BAD since the smooth line rework, core
24): dropping the diagonal widening for smoothed lines makes it ok. However, it
turns AntiAliasedSurfaceLS_0001.4 BAD and worsens all 24 smoothed-line pages of
3D_primitive, so it is not adopted. (Settled later by the eight-point coverage,
see "Smoothed line coverage": the widening stays, the box filter went.)

## Needs hardware

Cases the existing golden images can't settle. Each entry gives the question,
why no `nxdk_pgraph_tests` page answers it, and what a new test would have to
render. The list is meant to become new tests for abaire's repository.


- **Attribute interpolation precision** (round 6 candidate). AlphaRampPlacement,
  tiny_w_readout and the OffsetSetup ZS0 rows show the rasteriser's colour,
  texture and w interpolation departing from exact values in ways no page
  separates: a per-triangle value error that depends on the ramp's direction
  and the vertex order, a per-row position error in one triangle of a quad,
  and perspective weights that stop short of 0 and 1. A page that reads the
  interpolated alpha (alpha test EQUAL at each reference value, or the
  colour readback) of single triangles with one non-zero vertex, each vertex
  in turn, at several triangle sizes and positions (including across
  x = 320 and other multiples of 32), would show the reference point and the
  step precision.
- **Texture unit reciprocal** (round 6 candidate). ExplicitQ_UnitRatio's
  q 3C64703D needs 1 / q at or above the exact value, unlike the vertex
  unit's RCP. A page of explicit-q quads at c = N q for many significands of
  q (constant across the quad, so that interpolation plays no part, e.g. with
  texture perspective off and w = 1) would map the divide's error per q.
- **Fog EXP / EXP2 tables** (round 6 candidate). FactorCurves gives every
  k for one parameter set. The same curves with the fog coordinate scaled by
  1/2 and 2 (multiplier -1/8192, -1/2048) would show whether the step grid
  belongs to the input or to the output level.
