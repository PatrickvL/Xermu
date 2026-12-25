// ---------------------------------------------------------------------------
// nv2a_fetch.glsl — vertex attribute fetch and decode: the one place vertex
// data is read, shared by the draw vertex shader and the push buffer parser
// (output carryover, see carry_resolve()).  Include after nv2a_vsh.glsl.
//
// The includer defines the current attribute values:
//   vec4 current_attribute(uint i);   // SET_VERTEX_DATA* of attribute i
// ---------------------------------------------------------------------------

// The one place vertex data is decoded.  NV097_SET_VERTEX_DATA_ARRAY_FORMAT:
// [3:0] type (0 = UB_D3D, 1 = S1, 2 = F, 4 = UB_OGL, 5 = S32K, 6 = CMP),
// [7:4] components, [31:8] stride.  Absent attributes take the current
// value (SET_VERTEX_DATA*).

uint attr_bytes(uint fmt) {
    uint type = fmt & 0xFu, comps = (fmt >> 4) & 0xFu;
    if (type == 0u || type == 4u || type == 6u) return 4u;
    if (type == 1u || type == 5u) return comps * 2u;
    return (comps == 7u ? 3u : comps) * 4u;
}

// Vertex data source: guest RAM (byte address) or, for inline vertices,
// the vertex scratch (byte offset into it).  The draws (NV2A_VERTEX_ARENA,
// not the parser): or the batch's copy of its arrays, taken at its parse
// (the vertex arena, nv2a_vertex_arena.hpp; byte offset into its data).
// The parser's own reads (the carryovers) go through FETCH_RAM32: a parser
// that holds a copy of the vertex data as it was at its kick reads that.
#ifndef FETCH_RAM32
#define FETCH_RAM32(addr) ram_read32(addr)
#endif
bool g_from_scratch;
#ifdef NV2A_VERTEX_ARENA
bool g_from_arena = false;
uint varena_mask() { return uint(varena.d.length()) - 1u; }   // (a power of two)
#endif
uint src_read32_aligned(uint addr) {
#ifdef NV2A_VERTEX_ARENA
    if (g_from_arena) return varena.d[(addr >> 2) & varena_mask()];
#endif
    return g_from_scratch ? gpu.data[SCRATCH_DW + ((addr >> 2) & (MAX_SCRATCH - 1u))] : FETCH_RAM32(addr);
}
// Vertex arrays need not be dword aligned (a stride of 18 with a float
// attribute at offset 6, as MatrixPaletteSkinning's blend weights): an
// unaligned dword is put together from the two it straddles.
uint src_read32(uint addr) {
    uint sh = (addr & 3u) * 8u;
    uint lo = src_read32_aligned(addr & ~3u);
    return sh == 0u ? lo : (lo >> sh) | (src_read32_aligned((addr & ~3u) + 4u) << (32u - sh));
}

// CMP's 11:11:10 signed component widened to 16 bits before the S1 decode:
// its magnitude bits repeat below it (11 bits -1 -> FFFFh, 10 bits -512 ->
// 8000h; Emusyne hardware research, raddad772: fetch CMP x1, all 256 words).
int cmp_widen(uint u, uint bits) {
    uint r = (u << (16u - bits)) | ((u & ((1u << (bits - 1u)) - 1u)) >> (2u * bits - 17u));
    return int(r << 16) >> 16;
}

// The console's decodes (Emusyne hardware research, raddad772: fetch, every
// format): UB n / 255 and S1 (2s + 1) / 65535, both toward zero
// (nv_unorm_to_float, nv_s1_to_float); S32K and F as they are; F with size
// 7 reads three floats into x, y and w (z = 0).
vec4 decode_attribute(uint fmt, uint addr) {
    uint type = fmt & 0xFu, comps = (fmt >> 4) & 0xFu;
    // The attribute's words, each read once (F up to four, S1 / S32K two
    // shorts a word, UB and CMP one), at any byte alignment: an odd stride
    // (27 in Turok Evolution's skinned menu meshes, S32K positions and bone
    // indices) puts shorts at odd addresses.
    uint n = min(comps, 4u);
    uint words = type == 2u ? n : type == 1u || type == 5u ? (n + 1u) >> 1 : 1u;
    uvec4 d = uvec4(0u);
    for (uint c = 0u; c < words; c++) d[c] = src_read32(addr + c * 4u);
    vec4 r = vec4(0.0f, 0.0f, 0.0f, 1.0f);
    if (type == 2u) {
        for (uint c = 0u; c < n; c++) r[c] = uintBitsToFloat(d[c]);
        if (comps == 7u) { r.w = r.z; r.z = 0.0f; }
    } else if (type == 0u || type == 4u) {
        vec4 b = vec4(nv_unorm_to_float(d.x, 8u), nv_unorm_to_float(d.x >> 8, 8u),
                      nv_unorm_to_float(d.x >> 16, 8u), nv_unorm_to_float(d.x >> 24, 8u));
        r = type == 0u ? ZYXW(b) : b;   // D3DCOLOR is BGRA in memory
        // Fewer than 4 components: the rest are (0, 0, 1) as for the
        // other types, not the bytes that follow (the next attribute).
        for (uint c = comps; c < 4u; c++) r[c] = c == 3u ? 1.0f : 0.0f;
    } else if (type == 1u || type == 5u) {
        for (uint c = 0u; c < n; c++) {
            int v = int((d[c >> 1] >> ((c & 1u) * 16u)) << 16) >> 16;
            r[c] = type == 1u ? nv_s1_to_float(v) : float(v);
        }
    } else if (type == 6u) {
        r.x = nv_s1_to_float(cmp_widen(d.x & 0x7FFu, 11u));
        r.y = nv_s1_to_float(cmp_widen((d.x >> 11) & 0x7FFu, 11u));
        r.z = nv_s1_to_float(cmp_widen(d.x >> 22, 10u));
    }
    return r;
}

// (One decode_attribute() call: every call is inlined.)
vec4 fetch_attribute(uint draw, uint i, uint vertex, uint kind, uint inline_addr) {
    uint fmt = ds(draw, DS_ATTR_FORMAT + i);
    if (((fmt >> 4) & 0xFu) == 0u) return current_attribute(i);
    uint addr;
    if (kind == 2u) {
        // Inline: enabled attributes packed in order, dword aligned.
        uint stride = 0u, offset = 0u;
        [[dont_unroll]] for (uint j = 0u; j < 16u; j++) {
            uint f = ds(draw, DS_ATTR_FORMAT + j);
            if (((f >> 4) & 0xFu) == 0u) continue;
            uint bytes = (attr_bytes(f) + 3u) & ~3u;
            if (j < i) offset += bytes;
            stride += bytes;
        }
        g_from_scratch = true;
#ifdef NV2A_VERTEX_ARENA
        g_from_arena = false;
#endif
        addr = inline_addr * 4u + vertex * stride + offset;
    } else {
        uint base = ds(draw, DS_ATTR_OFFSET + i) & 0x0FFFFFFFu;
        g_from_scratch = false;
#ifdef NV2A_VERTEX_ARENA
        // (The copy's base maps the same addresses: base + vertex * stride.)
        g_from_arena = ((gpu.data[VARENA_MASK_DW + draw] >> i) & 1u) != 0u;
        if (g_from_arena) base = gpu.data[VARENA_BASE_DW + draw * 16u + i];
#endif
        addr = base + vertex * (fmt >> 8);
    }
    return decode_attribute(fmt, addr);
}

// Fetches stream vertex `s` of a draw into v_regs; with g_fetch_by_index,
// `s` is an indexed draw's vertex index itself (the pre-transform pass over
// an index range, nv2a_vxf.glsl).
bool g_fetch_by_index = false;
// The attributes fetch_vertex() fetches (bit per v register; those left out
// keep their earlier values): a program draw's those its program reads.
uint g_fetch_mask = NV2A_VA_ALL;
// The inputs the fixed function reads (nv2a_xform.glsl), from the state it
// runs under: the position, both colours and the four texture coordinates
// always; the weights when skinning; the normal when lighting or generating
// a texture coordinate (any_texgen: a SET_TEXGEN_* that is not off); the fog
// coordinate when the fog generator takes it (fog_gen above ABS_PLANAR).
// Bit 16 (XF_NO_TEXGEN): no texture coordinate is generated.
CONST uint XF_NO_TEXGEN = 1u << NV097_VERTEX_ATTRIBUTES;
uint fixed_function_reads(uint skin, bool lighting, bool any_texgen, uint fog_gen) {
    return NV2A_VA_BIT(NV2A_VA_POSITION) | NV2A_VA_BIT(NV2A_VA_DIFFUSE) | NV2A_VA_BIT(NV2A_VA_SPECULAR) |
           ((NV2A_VA_BIT(4u) - 1u) << NV2A_VA_TEXTURE0) |
           (skin != 0u ? NV2A_VA_BIT(NV2A_VA_WEIGHT) : 0u) | (lighting || any_texgen ? NV2A_VA_BIT(NV2A_VA_NORMAL) : 0u) |
           (fog_gen > 3u ? NV2A_VA_BIT(NV2A_VA_FOG) : 0u) | (any_texgen ? 0u : XF_NO_TEXGEN);
}
void fetch_vertex(uint draw, uint s) {
    uint kind = ds(draw, DS_DRAW_KIND);
    uint first = ds(draw, DS_FIRST);
    uint vertex = s;
    if (kind == 0u) {
        vertex = first + s;
    } else if (kind == 1u) {
        if (!g_fetch_by_index) vertex = gpu.data[SCRATCH_DW + first + s];   // the index
    }
    if (kind == 3u) {
        // Immediate mode: the attributes as SET_VERTEX_DATA* left them.
        // The record holds those written inside BEGIN/END; the others are
        // the current values of the draw's vertex state.
        uint held = ds(draw, DS_IMM_ATTR_MASK);
        for (uint i = 0u; i < 16u; i++) {
            uint b = IMMEDIATE_DW + (first + s) * 64u + i * 4u;
            v_regs[i] = (held & (1u << i)) == 0u ? current_attribute(i)
                      : vec4(uintBitsToFloat(gpu.data[b]), uintBitsToFloat(gpu.data[b + 1u]),
                             uintBitsToFloat(gpu.data[b + 2u]), uintBitsToFloat(gpu.data[b + 3u]));
        }
    } else {
        [[dont_unroll]] for (uint i = 0u; i < 16u; i++)
            if (((g_fetch_mask >> i) & 1u) != 0u) v_regs[i] = fetch_attribute(draw, i, vertex, kind, first);
    }
}
