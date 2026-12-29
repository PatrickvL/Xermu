// ---------------------------------------------------------------------------
// surface.comp.glsl — colour and zeta surface load / store between guest
// RAM and the render targets (the surface format conversion point).
//
// mode 0 (load):  RAM surface → render target, before a batch's draws.
// mode 1 (store): render target → RAM surface, after them; only inside the
//                 surface clip rectangle (the NV2A clips there).
// mode 4 (store by rows): the same, one workgroup per surface row.
// mode 2 (clear): one of the batch's colour / Z / stencil clears, in RAM
//                 (before the load; see clear_slot), and in the targets
//                 when they are resident (no load).
// mode 3 (cull):  zero the instance count of the draw command slots past
//                 the batch's draw count, for devices that draw a fixed
//                 MAX_DRAWS slots (no drawIndirectCount, or the portable
//                 per-draw path).  One invocation per slot.
// The zeta surface (Z16 or Z24S8, raw words in an R32UI target) is loaded
// and stored only when a draw of the batch depth or stencil tests.
// The store leaves the targets as its load would read them back (at render
// scale 1: the renderer's surface residency then skips the next load of
// the same surfaces): a written pixel's colour converted back from RAM, the
// drawn flag cleared, a Z16 word's upper bits cleared.
// One invocation per surface pixel; the batch's surface comes from the
// control block (written by the parser), the dispatch size too.  With an
// internal render scale s, surface pixel (x, y) covers the render target's
// s × s block at (x·s, y·s); the store takes its top-left sample.
// ---------------------------------------------------------------------------
#version 450
#extension GL_GOOGLE_include_directive : require
#define NV2A_WRITABLE
#include "nv2a_common.glsl"
#include "nv2a_convert.glsl"
#include "nv2a_surface_a7.glsl"
#include "nv2a_surface_word.glsl"

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(set = 2, binding = 0, rgba8) uniform image2D rt;
layout(set = 2, binding = 1, r32ui) uniform uimage2D zt;

layout(push_constant) uniform PushConstants {
    uint mode;     // 0 = load, 1 = store, 2 = clear, 3 = cull, 4 = store by rows
    uint scale;    // internal render scale (1 = native)
    uint clear_slot; // clear: n = the batch's clear n (0: CTL_CLEAR, else CTL_CLEAR_LIST slot n - 1)
    uint targets;  // clear: also the resident targets (clear_pixel()); load: parts it skips (bit 0 colour, 1 zeta)
};

// The clear's parameters (layout of PfifoControlBlock::clear).
uint clear_base() { return clear_slot == 0u ? CTL_CLEAR : CTL_CLEAR_LIST + (clear_slot - 1u) * 16u; }

// Byte address of surface pixel (x, y): pitch-linear, or swizzled (bits of
// x and y interleaved, x first, over the log2 dimensions in the format).
uint pixel_address(uint base, uint pitch, uint format, uint x, uint y, uint bpp) {
    if (!NV_IS(format, NV097_SET_SURFACE_FORMAT_TYPE, SWIZZLE))
        return base + y * pitch + x * bpp;
    uint lw = NV_GET(format, NV097_SET_SURFACE_FORMAT_WIDTH), lh = NV_GET(format, NV097_SET_SURFACE_FORMAT_HEIGHT);
    uint off = 0u, bit = 0u;
    for (uint i = 0u; i < 12u; i++) {
        if (i < lw) { off |= ((x >> i) & 1u) << bit; bit++; }
        if (i < lh) { off |= ((y >> i) & 1u) << bit; bit++; }
    }
    return base + off * bpp;
}

// 16-bit read-modify-write in RAM (two invocations may share a dword).
void ram_write16_masked(uint addr, uint v, uint m) {
    uint word = (addr & ~3u) & ram_mask(), shift = (addr & 2u) * 8u;
    atomicAnd(ram.d[word >> 2], ~(m << shift));
    atomicOr(ram.d[word >> 2], (v & m) << shift);
}

void ram_write8_masked(uint addr, uint v) {
    uint word = addr & ~3u & ram_mask(), shift = (addr & 3u) * 8u;
    atomicAnd(ram.d[word >> 2], ~(0xFFu << shift));
    atomicOr(ram.d[word >> 2], (v & 0xFFu) << shift);
}

// A clear's parameters (the slot's dwords 4-15, three quad loads), decoded
// into what every pixel writes: per surface its value already in the
// surface format, the bits written, the bytes per pixel.  The same for the
// whole dispatch (no per-pixel state).
struct ClearPrep {
    uvec2 origin, end;    // the rectangle, exclusive end
    uint caddr, cpitch, format, cbpp, cvalue, cmask;   // colour (cmask 0: none)
    uint zaddr, zpitch, zbpp, zvalue, zmask;           // zeta (zmask 0: none)
};

// The colour clear's value and mask in the surface format.  CLEAR_SURFACE
// bits 4..7 = R, G, B, A.  A clear with A forces the X bits of X8R8G8B8
// (alpha byte) and X1A7R8G8B8 (bit 31) to 0 (Z) or 1 (O); one without A
// keeps the top byte (xemu 5c6c5501c7; golden: Clear SCF_X8R8G8B8_* /
// SCF_X1A7R8G8B8_*, Surface alpha PartialClear_*).  16 bpp: the clear value
// is already in the surface format (its low 16 bits are written as they
// are; Direct3D converts the colour before it sets it), except that
// X1R5G5B5 forces its X bit to 0 (Z) or 1 (O); per-channel masks on 5 / 6
// bits.  (Golden: Clear SCF_R5G6B5, SCF_X1R5G5B5_O1R5G5B5,
// SFC_X1R5G5B5_Z1R5G5B5.)  B8: the value's low byte, G8B8 its low 16 bits.
void clear_color_prep(uint fmt, uint flags, uint value, inout ClearPrep c) {
    uint mask = ((flags & 0x10u) != 0u ? 0x00FF0000u : 0u) | ((flags & 0x20u) != 0u ? 0x0000FF00u : 0u) |
                ((flags & 0x40u) != 0u ? 0x000000FFu : 0u) | ((flags & 0x80u) != 0u ? 0xFF000000u : 0u);
    c.cvalue = value;
    c.cmask = mask;
    if (c.cbpp == 4u) {
        if (fmt == 4u || fmt == 5u) c.cvalue = fmt == 5u ? value | 0xFF000000u : value & 0x00FFFFFFu;
        if (fmt == 6u || fmt == 7u) c.cvalue = fmt == 7u ? value | 0x80000000u : value & 0x7FFFFFFFu;
        return;
    }
    if (fmt == 9u) { c.cmask = (mask & 0xFFu) != 0u ? 0xFFu : 0u; return; }   // B8
    uint v = value & 0xFFFFu, m = 0u;
    if (fmt == 0xAu) {                                 // G8B8
        m = ((mask & 0x0000FF00u) != 0u ? 0xFF00u : 0u) | ((mask & 0x000000FFu) != 0u ? 0x00FFu : 0u);
    } else if (fmt == 3u) {
        if ((mask & 0x00FF0000u) != 0u) m |= 0xF800u;
        if ((mask & 0x0000FF00u) != 0u) m |= 0x07E0u;
        if ((mask & 0x000000FFu) != 0u) m |= 0x001Fu;
    } else {
        v = fmt == 1u ? v & 0x7FFFu : v | 0x8000u;
        if ((mask & 0x00FF0000u) != 0u) m |= 0x7C00u;
        if ((mask & 0x0000FF00u) != 0u) m |= 0x03E0u;
        if ((mask & 0x000000FFu) != 0u) m |= 0x001Fu;
        if (m != 0u) m |= 0x8000u;
    }
    c.cvalue = v;
    c.cmask = m;
}

ClearPrep clear_prep(uint cb) {
    uvec4 a = uvec4(gpu.data[cb + 4u], gpu.data[cb + 5u], gpu.data[cb + 6u], gpu.data[cb + 7u]);
    uvec4 b = uvec4(gpu.data[cb + 8u], gpu.data[cb + 9u], gpu.data[cb + 10u], gpu.data[cb + 11u]);
    uvec4 z = uvec4(gpu.data[cb + 12u], gpu.data[cb + 13u], gpu.data[cb + 14u], gpu.data[cb + 15u]);
    ClearPrep c;
    c.origin = uvec2(a.w, b.x);
    c.end = b.yz;
    c.caddr = a.x; c.cpitch = a.y; c.format = a.z;
    uint flags = z.x, fmt = a.z & 0xFu;
    c.cbpp = surface_color_bpp(fmt);
    c.cmask = 0u;
    if ((flags & 0xF0u) != 0u) clear_color_prep(fmt, flags, b.w, c);
    // Zeta: Z16 when depth is cleared; Z24S8: Z [31:8], stencil [7:0].
    uint kind = z.z >> 16;
    c.zaddr = z.y; c.zpitch = z.z & 0xFFFFu; c.zvalue = z.w;
    c.zbpp = kind == 1u ? 2u : 4u;
    c.zmask = kind == 1u ? ((flags & 1u) != 0u ? 0xFFFFu : 0u)
            : ((flags & 1u) != 0u ? 0xFFFFFF00u : 0u) | ((flags & 2u) != 0u ? 0xFFu : 0u);
    return c;
}

// One cleared pixel of a surface: v under mask m; returns the pixel's new
// value.  A pixel written whole needs no read.  16 bpp written whole: pixel
// x even writes the dword of pixels x and x + 1 when both are cleared and
// share it (a plain store instead of two atomics each); x + 1 then writes
// nothing.  (Pixels x and x + 1 are adjacent in both layouts: x's bit 0 is
// the swizzle's first.)
uint clear_write(uint addr, uint bpp, uint v, uint m, uint x, ClearPrep c) {
    if (bpp == 4u) {
        uint w = m == 0xFFFFFFFFu ? v : (ram_read32(addr) & ~m) | (v & m);
        ram_write32(addr, w);
        return w;
    }
    if (bpp == 1u) { ram_write8_masked(addr, v); return v & 0xFFu; }
    bool pair = m == 0xFFFFu && ((addr ^ (x << 1)) & 2u) == 0u;   // (x even starts a dword)
    if (pair && (x & 1u) == 0u && x + 1u < c.end.x) { ram_write32(addr, (v & 0xFFFFu) * 0x10001u); return v & 0xFFFFu; }
    if (pair && (x & 1u) != 0u && x > c.origin.x) return v & 0xFFFFu;
    uint w = m == 0xFFFFu ? v & 0xFFFFu : (ram_read16(addr) & ~m) | (v & m);
    ram_write16_masked(addr, v, m);
    return w;
}

// Clear pixel (x, y) of the batch's surfaces; with `targets` (the batch's
// surfaces resident: no load follows, surface_resident()) the targets too,
// as the load reads the cleared pixel (scale 1).
void clear_pixel(bool targets) {
    ClearPrep c = clear_prep(clear_base());
    uint x = gl_GlobalInvocationID.x + c.origin.x;
    uint y = gl_GlobalInvocationID.y + c.origin.y;
    if (x >= c.end.x || y >= c.end.y) return;
    ivec2 p = ivec2(x, y);
    uint za = pixel_address(c.zaddr, c.zpitch, c.format, x, y, c.zbpp);
    uint ca = pixel_address(c.caddr, c.cpitch, c.format, x, y, c.cbpp);
    uint zw = c.zmask != 0u ? clear_write(za, c.zbpp, c.zvalue, c.zmask, x, c) : 0u;
    uint cw = c.cmask != 0u ? clear_write(ca, c.cbpp, c.cvalue, c.cmask, x, c) : 0u;
    if (!targets || any(greaterThanEqual(p, imageSize(rt)))) return;
    // (A zeta pixel on the colour's: RAM holds the colour, written last.)
    if (c.zmask != 0u) imageStore(zt, p, uvec4(c.cmask != 0u && za == ca && c.zbpp == c.cbpp ? cw : zw));
    if (c.cmask != 0u) {
        uint fmt = c.format & 0xFu;
        vec4 f = nv_unorm8(vec4(surface_color_decode(cw, fmt, c.cbpp)));
        if (surface_drawn_flag(fmt)) f.a = 0.0;
        imageStore(rt, p, f);
    }
}

// The colour surface pixel at `addr` as the render target holds it (8-bit
// RGBA): what the load writes, and what the store skips when no draw has
// changed it.
uvec4 load_color(uint addr, uint fmt, uint bpp) {
    uint v = bpp == 1u ? ram_read8(addr) : bpp == 2u ? ram_read16(addr) : ram_read32(addr);
    return surface_color_decode(v, fmt, bpp);
}

// The zeta target's value at p as the store writes it; a 16-bit zeta keeps
// the target as a load would read it back (surface residency).
uint zeta_store_value(uint bpp, ivec2 p) {
    uint v = imageLoad(zt, p).r;
    if (bpp == 2u && v > 0xFFFFu) { v &= 0xFFFFu; imageStore(zt, p, uvec4(v)); }
    return v;
}

void zeta_write(uint addr, uint bpp, uint v) {
    if (bpp == 2u) ram_write16_masked(addr, v, 0xFFFFu);
    else ram_write32(addr, v);
}

// Zeta surface pixel (x, y) ↔ the zeta target's s × s block at p.
void zeta_pixel(bool load, uint format, uint x, uint y, ivec2 p, uint s) {
    if (gpu.data[CTL_BATCH_ZETA + 3u] == 0u) return;
    uint kind = gpu.data[CTL_BATCH_ZETA + 2u];
    uint bpp = kind == 1u ? 2u : 4u;
    uint addr = pixel_address(gpu.data[CTL_BATCH_ZETA + 0u], gpu.data[CTL_BATCH_ZETA + 1u],
                              format, x, y, bpp);
    if (load) {
        uint v = bpp == 2u ? ram_read16(addr) : ram_read32(addr);
        for (uint j = 0u; j < s; j++)
            for (uint i = 0u; i < s; i++)
                imageStore(zt, p + ivec2(i, j), uvec4(v));
        return;
    }
    zeta_write(addr, bpp, zeta_store_value(bpp, p));
}

// The colour target's pixel at p as the store writes it to addr; false
// where the store keeps the RAM.  A pixel no draw wrote keeps its RAM as it
// was: the store's format conversion forces bits (the X of X1R5G5B5 / X8 /
// X1A7 formats) that only the pixels the NV2A writes get.  (Golden: Surface
// format.)  Formats without alpha mark the drawn pixels
// (surface_drawn_flag()), X1A7 the free bit 0 of its alpha (nv_a7_mark()).
bool color_store_value(uint addr, uint fmt, uint bpp, ivec2 p, out uint v) {
    uvec4 c = uvec4(round(clamp(imageLoad(rt, p), 0.0, 1.0) * 255.0));
    v = 0u;
    if (surface_drawn_flag(fmt) ? c.a == 0u : (fmt == 6u || fmt == 7u) ? !nv_a7_marked(c.a)
                                                                     : c == load_color(addr, fmt, bpp)) return false;
    v = surface_color_encode(c, fmt, bpp);
    return true;
}

// Two invocations may share a dword: the narrow writes are atomic.
void color_write(uint addr, uint bpp, uint v) {
    if (bpp == 1u) ram_write8_masked(addr, v);
    else if (bpp == 2u) ram_write16_masked(addr, v, 0xFFFFu);
    else ram_write32(addr, v);
}

// The target as a load would read the stored pixel back (surface residency).
void color_read_back(uint addr, uint fmt, uint bpp, ivec2 p) {
    vec4 f = nv_unorm8(vec4(load_color(addr, fmt, bpp)));
    if (surface_drawn_flag(fmt)) f.a = 0.0;
    imageStore(rt, p, f);
}

// A zeta surface on the colour's RAM (same address, pitch and pixel size:
// Color zeta overlap): RAM keeps whichever of the two the store wrote last,
// so both targets are left as a load reads that back (surface residency:
// a second store of the pixel then writes nothing new).
bool zeta_on_color(uint color, uint pitch, uint bpp) {
    return gpu.data[CTL_BATCH_ZETA + 3u] != 0u && gpu.data[CTL_BATCH_ZETA + 0u] == color &&
           gpu.data[CTL_BATCH_ZETA + 1u] == pitch && (gpu.data[CTL_BATCH_ZETA + 2u] == 1u ? 2u : 4u) == bpp;
}

// The targets after the store of pixel p (written: its colour was).  An
// A8R8G8B8 pixel reads back as the target holds it (no drawn flag, all four
// channels round-trip, nv2a_surface_word.glsl): only the overlap changes it.
void store_read_back(bool overlap, bool written, uint addr, uint fmt, uint bpp, ivec2 p) {
    if (overlap) imageStore(zt, p, uvec4(bpp == 2u ? ram_read16(addr) : ram_read32(addr)));
    if (overlap || (written && fmt != NV097_SET_SURFACE_FORMAT_COLOR_LE_A8R8G8B8)) color_read_back(addr, fmt, bpp, p);
}

// Load / store surface pixel (x, y).
void surface_pixel(uint mode, uint x, uint y) {
    uint color  = gpu.data[CTL_BATCH_SURFACE + 0u];
    uint pitch  = gpu.data[CTL_BATCH_SURFACE + 1u];
    uint format = gpu.data[CTL_BATCH_SURFACE + 2u];
    uint clip_x = gpu.data[CTL_BATCH_SURFACE + 3u];
    uint clip_y = gpu.data[CTL_BATCH_SURFACE + 4u];
    uint clip_w = gpu.data[CTL_BATCH_SURFACE + 5u];
    uint clip_h = gpu.data[CTL_BATCH_SURFACE + 6u];
    if (x >= clip_x + clip_w || y >= clip_y + clip_h) return;
    // Drawn rows (ROWS_DRAWN_DW): the load starts the batch with none; the
    // store skips the rows no fragment reached (it would write nothing).
    if (mode == 0u && x == 0u) gpu.data[ROWS_DRAWN_DW + y % MAX_ROWS] = 0u;
    if (mode == 1u && gpu.data[ROWS_DRAWN_DW + y % MAX_ROWS] == 0u) return;
    uint s = max(scale, 1u);
    ivec2 rt_size = imageSize(rt);
    if (int((x + 1u) * s) > rt_size.x || int((y + 1u) * s) > rt_size.y) return;

    // SET_SURFACE_FORMAT colour: 1/2 = X1R5G5B5 (Z/O), 3 = R5G6B5,
    // 4/5 = X8R8G8B8 (Z/O), 6/7 = X1A7R8G8B8 (Z/O), 8 = A8R8G8B8.
    uint fmt = format & 0xFu;
    uint bpp = surface_color_bpp(fmt);
    uint addr = pixel_address(color, pitch, format, x, y, bpp);
    ivec2 p = ivec2(x * s, y * s);

    if (mode == 0u) {
        // (A part the resident target holds is not loaded: targets.)
        if ((targets & 1u) == 0u) {
            vec4 f = nv_unorm8(vec4(load_color(addr, fmt, bpp)));
            if (surface_drawn_flag(fmt)) f.a = 0.0;          // not drawn yet
            for (uint j = 0u; j < s; j++)
                for (uint i = 0u; i < s; i++)
                    imageStore(rt, p + ivec2(i, j), f);
        }
        if ((targets & 2u) == 0u) zeta_pixel(true, format, x, y, p, s);
        return;
    }

    if (x < clip_x || y < clip_y) return;
    // Whether the colour changed is decided against the RAM before the zeta
    // store: a zeta surface on the colour's address (colour writes masked)
    // stores its depth there, which an unchanged colour then keeps (Color
    // zeta overlap ColorMaskedZetaOntoColor: 0xDC87FC33, depth and the
    // backdrop's stencil byte).
    uint v;
    bool cw = color_store_value(addr, fmt, bpp, p, v);
    zeta_pixel(false, format, x, y, p, s);
    if (cw) color_write(addr, bpp, v);
    if (s == 1u) store_read_back(zeta_on_color(color, pitch, bpp), cw, addr, fmt, bpp, p);
}

// Store by rows, the 16-bit pixel pair x, x + 1 of a pitch-linear surface at
// render scale 1 (x = ~0u: x + 1 only).  Where a pair fills one dword of a
// surface and both its pixels are written, one plain store replaces two
// atomic read-modify-writes: the pair owns that dword.
bool store_inside(uint x, uint y) {
    uint clip_x = gpu.data[CTL_BATCH_SURFACE + 3u], clip_y = gpu.data[CTL_BATCH_SURFACE + 4u];
    ivec2 rt_size = imageSize(rt);
    return x >= clip_x && x < clip_x + gpu.data[CTL_BATCH_SURFACE + 5u]
        && y >= clip_y && y < clip_y + gpu.data[CTL_BATCH_SURFACE + 6u]
        && int(x + 1u) <= rt_size.x && int(y + 1u) <= rt_size.y;
}

void store_pair(uint x, uint y) {
    uint format = gpu.data[CTL_BATCH_SURFACE + 2u];
    bool in0 = store_inside(x, y), in1 = store_inside(x + 1u, y);
    ivec2 p0 = ivec2(int(x), int(y)), p1 = p0 + ivec2(1, 0);
    // (The colour's change is decided before the zeta store, as surface_pixel().)
    uint fmt = format & 0xFu, cbpp = surface_color_bpp(fmt);
    uint c0 = pixel_address(gpu.data[CTL_BATCH_SURFACE + 0u], gpu.data[CTL_BATCH_SURFACE + 1u],
                            format, x, y, cbpp), c1 = c0 + cbpp;
    uint cv0 = 0u, cv1 = 0u;
    bool w0 = in0 && color_store_value(c0, fmt, cbpp, p0, cv0);
    bool w1 = in1 && color_store_value(c1, fmt, cbpp, p1, cv1);
    if (gpu.data[CTL_BATCH_ZETA + 3u] != 0u) {
        uint bpp = gpu.data[CTL_BATCH_ZETA + 2u] == 1u ? 2u : 4u;
        uint a0 = pixel_address(gpu.data[CTL_BATCH_ZETA + 0u], gpu.data[CTL_BATCH_ZETA + 1u],
                                format, x, y, bpp), a1 = a0 + bpp;
        uint v0 = in0 ? zeta_store_value(bpp, p0) : 0u, v1 = in1 ? zeta_store_value(bpp, p1) : 0u;
        if (in0 && in1 && bpp == 2u && (a0 & 3u) == 0u) {
            ram_write32(a0, v0 | (v1 << 16));
        } else {
            if (in0) zeta_write(a0, bpp, v0);
            if (in1) zeta_write(a1, bpp, v1);
        }
    }
    if (w0 && w1 && cbpp == 2u && (c0 & 3u) == 0u) {
        ram_write32(c0, cv0 | (cv1 << 16));
    } else {
        if (w0) color_write(c0, cbpp, cv0);
        if (w1) color_write(c1, cbpp, cv1);
    }
    bool overlap = zeta_on_color(gpu.data[CTL_BATCH_SURFACE + 0u], gpu.data[CTL_BATCH_SURFACE + 1u], cbpp);
    if (in0) store_read_back(overlap, w0, c0, fmt, cbpp, p0);
    if (in1) store_read_back(overlap, w1, c1, fmt, cbpp, p1);
}

void main() {
    if (mode == 2u) { clear_pixel(targets != 0u); return; }
    if (mode == 3u) {
        uint slot = gl_WorkGroupID.x * 64u + gl_LocalInvocationIndex;
        if (slot < MAX_DRAWS && slot >= gpu.data[CTL_DRAW_COUNT])
            gpu.data[DRAW_CMD_DW + slot * 4u + 1u] = 0u;
        return;
    }
    if (mode == 4u) {
        // Store by rows: one workgroup per surface row (a dispatch of
        // (1, rows)); a row no fragment reached costs one check.
        uint y = gl_WorkGroupID.y;
        if (gpu.data[ROWS_DRAWN_DW + y % MAX_ROWS] == 0u) return;
        uint x_end = gpu.data[CTL_BATCH_SURFACE + 3u] + gpu.data[CTL_BATCH_SURFACE + 5u];
        uint format = gpu.data[CTL_BATCH_SURFACE + 2u];
        bool color16 = surface_color_bpp(format & 0xFu) == 2u;
        bool zeta16 = gpu.data[CTL_BATCH_ZETA + 3u] != 0u && gpu.data[CTL_BATCH_ZETA + 2u] == 1u;
        if (scale <= 1u && ((format >> 8) & 0xFu) != 2u && (color16 || zeta16)) {
            // Pairs start on a dword of the (colour, else zeta) row.
            uint row = color16
                ? gpu.data[CTL_BATCH_SURFACE + 0u] + y * gpu.data[CTL_BATCH_SURFACE + 1u]
                : gpu.data[CTL_BATCH_ZETA + 0u] + y * gpu.data[CTL_BATCH_ZETA + 1u];
            uint odd = (row >> 1) & 1u;
            for (uint k = gl_LocalInvocationIndex; 2u * k < x_end + odd; k += 64u)
                store_pair(2u * k - odd, y);
            return;
        }
        for (uint x = gl_LocalInvocationIndex; x < x_end; x += 64u) surface_pixel(1u, x, y);
        return;
    }
    surface_pixel(mode, gl_GlobalInvocationID.x, gl_GlobalInvocationID.y);
}
