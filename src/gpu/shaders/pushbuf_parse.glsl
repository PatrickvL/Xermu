// ---------------------------------------------------------------------------
// pushbuf_parse.glsl — the NV2A PFIFO DMA pusher + PGRAPH method
// processing: one source for the GPU parser (pushbuf_parse.comp.glsl) and
// the CPU parser (nv2a_cpu_pusher.cpp compiles it as C++ with NV2A_CPP, as
// the body of a struct: see nv2a_common.glsl for the macros).
//
// The only consumer of the push buffer: walks [DMA_GET, DMA_PUT) in guest
// RAM (jumps, calls, method headers), performs the side effects the CPU
// polls (SET_REFERENCE, NOTIFY, semaphore release), keeps the Kelvin
// (NV097) state in the PGRAPH register file and emits indirect draws with a
// per-draw state snapshot.
//
// One workgroup per dispatch: invocation 0 parses; the others join it for
// the bulk copies of the per-draw state (see "Cooperative copies").  It
// stops at the end of a batch — before a
// method that would change what the batch's draws see (colour surface,
// clear, vertex program/constants, transform matrices) when the batch has
// draws, or when the draw buffer is nearly full — and leaves the indirect
// arguments for the surface load/store passes.  Mid-command resume state is
// kept in the control block, like the hardware's DMA_STATE.
// ---------------------------------------------------------------------------
#define NV2A_WRITABLE
#define NV2A_CACHED_RAM_MASK
#define NV2A_RAM_QUALIFIER restrict
#include "nv2a_common.glsl"
#include "nv2a_dither.glsl"
#include "nv2a_cost.glsl"

// PARSE_LANES invocations (specialization constant 0, set by the renderer:
// 128, or 1 on llvmpipe); only the bulk copies use more than one.
#ifndef NV2A_CPP   // (C++: PARSE_LANES 1, see nv2a_cpu_pusher.cpp)
layout(local_size_x_id = 0, local_size_y = 1, local_size_z = 1) in;
#define PARSE_LANES gl_WorkGroupSize.x
// Specialization constant 1 (the renderer's XERMU_TEX_EXTENT; C++: the
// Nv2aCpuPusher::tex_extent_by_format member): a texture's RAM extent from
// its format (see tex_extent()).
layout(constant_id = 1) const bool TEX_EXTENT_BY_FORMAT = true;
// Specialization constant 2 (the renderer's XERMU_PROGRAM_SAME; C++: the
// Nv2aCpuPusher::program_same member): a program upload word equal to the
// stored one does not end the batch (see batch_end_reason()).
layout(constant_id = 2) const bool PROGRAM_SAME = true;
#endif

// ===================== Registers in shared memory ==========================
// The register file: the Kelvin registers at their slots (nv2a_slots.h: the
// open draw record, the vertex state, the current attributes, the parser's
// own), then the vertex program constants.  The parser reads and writes it
// all the time, and the per-draw copies read it: in shared memory for the
// dispatch (loaded at its start, stored back at its end).  The walk is
// latency bound, and the copies then need no global memory barrier after
// the parser's register writes.  (7.3 KB, and the 4 KB method table:
// Vulkan guarantees 16 KB of shared memory.)
CONST uint S_ATTR = ATTR_SLOT;            // CUR_ATTR_DW - PGRAPH_DW
CONST uint S_CONST = METHOD_REG_SLOTS;    // VS_CONST_DW: 192 vec4
CONST uint S_REGS = S_CONST + 768u;
shared uint s_reg[S_REGS];
uint pg_slot(uint s) { return s_reg[s]; }
#define pg_read(m) pg_slot(m##_SLOT)
#define pg_read_n(m, n) pg_slot(m##_SLOT + (n))   // entry n of the array at m
uint s_reg_source(uint i) { return i < S_CONST ? PGRAPH_DW + i : VS_CONST_DW + (i - S_CONST); }
// Register writes go to both: llvmpipe's loop limiter (see CTL_LOOP_BUDGET)
// can end every loop after the parse early, so the state buffer must not
// depend on a store loop at the end of the dispatch.  (Without this,
// BumpEarth on llvmpipe lost all register writes: half the draws, none
// drawn.)  The stores need no wait, so the walk stays as fast.
void s_set(uint i, uint v) {
#ifdef NV2A_CPP
    if (s_reg[i] != v && i < REC_SLOTS) cpp_reuse_at = 0u;   // (see Parser::cpp_reuse_texture_records)
#endif
    s_reg[i] = v; gpu.data[s_reg_source(i)] = v;
}

// The state buffer as vec4s, for bulk copies (vertex state snapshots):
// four dwords per access instead of one.  (Aliases binding 0; offsets are
// dword offsets / 4, all 16-byte aligned.)
#ifndef NV2A_CPP
layout(set = 0, binding = 0) buffer StateBuffer4 { uvec4 data4[]; } gpu4;
#endif

// Loop iterations of this dispatch, for drivers that cap a shader
// invocation's total loop iterations (see CTL_LOOP_BUDGET; an estimate,
// counted in the larger loops).  Invocation 0 runs every loop the others
// run (the cooperative copies), so its count bounds theirs.
uint g_work = 0u;

// ===================== Cooperative copies ==================================
// The parser is serial: a draw's state snapshot, copied one dword at a time,
// was a large part of the parse time of titles with many small draws
// (Gauntlet Dark Legacy in-game, ~4600 draws per frame: emit_draw() without
// its copies and bookkeeping parsed in about half the time).  Invocation 0 only queues the bulk copies of a draw (its register
// snapshot, vertex state versions); it yields after the pass of the method
// that queued them, and all PARSE_LANES invocations do them, a dword (or
// four) each.  Their sources (PGRAPH registers, current attributes,
// constants) do not change between the request and the end of the pass, and
// nothing reads the copies before (attr_carry_note_draw() reads the
// registers).  One draw at most per pass.
CONST uint MAX_COPY4 = 24u;
shared uint s_copy4_n;
shared uvec4 s_copy4[MAX_COPY4];    // dst, src, n4 (dword offsets / 4)
shared uint s_done;
bool g_copies_pending = false;

uvec4 s_reg4(uint i4) { return uvec4(s_reg[i4 * 4u], s_reg[i4 * 4u + 1u], s_reg[i4 * 4u + 2u], s_reg[i4 * 4u + 3u]); }

// Copy `n4` × 4 dwords from s_reg[src] to state buffer dword `dst` (both
// multiples of 4).
void copy4(uint dst, uint src, uint n4) {
    uint n = s_copy4_n;
    if (n >= MAX_COPY4) {   // (not reached: 3 per draw)
        g_work += n4;
        [[dont_unroll]] for (uint i = 0u; i < n4; i++) gpu4.data4[dst / 4u + i] = s_reg4(src / 4u + i);
        return;
    }
    g_work += (n4 + PARSE_LANES - 1u) / PARSE_LANES + 1u;
    s_copy4[n] = uvec4(dst / 4u, src / 4u, n4, 0u);
    s_copy4_n = n + 1u;
    g_copies_pending = true;
}

#ifndef NV2A_CPP
layout(push_constant) uniform PushConstants {
    uint frame_id;
    uint pc_pad0, pc_pad1, pc_pad2;
};
#endif

// Kelvin methods (byte offsets).

// Control fields the parse loop reads per method, kept in registers:
// subchannel classes (written back at SET_OBJECT), push buffer limit, and
// the method count (added at the end).
uint g_cls[8];
uint g_kelvin = 0u;   // bit per subchannel: its class is Kelvin (or not known)
uint g_dma_limit, g_stat_methods = 0u;
uint g_data_shadow;   // the last data word fetched (CTL_DATA_SHADOW)
uint g_vstate_count = 0u;   // CTL_VSTATE_COUNT

uint vs_program_write_pos;
uint vs_const_write_pos;
bool batch_has_draws;
bool batch_uses_zeta;   // a draw of the batch depth or stencil tests
bool batch_counts_zpass;   // a draw of the batch counts ZPASS pixels
// RAM the batch's surfaces cover, [lo, hi) (from its first draw; a surface
// change ends the batch): the draws render into the render targets, which
// reach RAM only when the batch ends.
uvec2 batch_color_range, batch_zeta_range;
// The live vertex state differs from the batch's latest version.
bool vstate_regs_dirty, vstate_consts_dirty;
// A current attribute's component (a new vertex state version only when it changes).
void attr_set(uint i, uint v) {
    if (s_reg[i] == v) return;
    vstate_regs_dirty = true;
    s_set(i, v);
}
// The batch's vertex program versions (VPROG_DW), and whether the live
// program differs from the latest.
uint g_vprog_count = 0u;
bool vprog_dirty;
// The constant pages written since the latest constant version (bit p: constants
// 16p .. 16p + 15), and the pages of the batch's versions so far.
uint g_vconst_dirty_pages = 0u;
uint g_vpage_count = 0u;
// Dword dw of the constants (0 .. 767): a new constant version, with a new
// copy of its page, only when the value changes (as attr_set()).
void const_set(uint dw, uint v) {
    if (s_reg[S_CONST + dw] == v) return;
    vstate_consts_dirty = true;
    g_vconst_dirty_pages |= 1u << min(dw >> 6, VCONST_PAGES - 1u);
    s_set(S_CONST + dw, v);
}

// The push buffer dword at GET + 4, read ahead with each dword (the walk is
// latency bound: the read is in flight while the dword before it is
// processed).  Dropped when the parser writes RAM.  (Not in the C++ build.)
uint g_la_get = 0xFFFFFFFFu, g_la_val = 0u;
uint pb_base = 0u;
// The push buffer dword at GET offset g, and the fence writes (semaphore
// releases, notifiers, reports): plain RAM accesses here.  The CPU build
// can take the dwords from what the CPU thread fetched at the input event
// and log the fence writes for their commit (the lag model,
// Nv2aCpuPusher::fetch / fence_log); these macros expand to the same tokens
// as before for the GPU build.
// A timestamp (PTIMER low and high, notifiers and reports) is such a
// write too; the CPU build logs each write with the modelled clock and the
// draws of its batch before it (Nv2aFenceWrite: the GPU time model).
#ifndef NV2A_CPP
#define PB_FETCH32(b, g) ram_read32(b + g)
// (A report of the report list this write overwrites is not written: see
// zpass_resolve.)
void fence_write32(uint a, uint v) {
    uint q = gpu.data[CTL_ZQ_COUNT] & 0xFFu;
    for (uint e = 0u; e < q; e++)
        if (gpu.data[CTL_ZQ_EVENTS + e * 2u] % 256u == ZQ_REPORT && gpu.data[CTL_ZQ_EVENTS + e * 2u + 1u] == (a & ram_mask()))
            gpu.data[CTL_ZQ_EVENTS + e * 2u] -= ZQ_REPORT;
    ram_write32(a, v);
}
void fence_write_time(uint a) {
    fence_write32(a, gpu.data[CTL_PTIMER_LO] & NV_PLACE(NV_PTIMER_TIME_0_NSEC));
    fence_write32(a + 4u, gpu.data[CTL_PTIMER_HI]);
}
#endif
// The report list (the CPU build: Nv2aCpuPusher::ZpassList, resolved at
// the commit).  The GPU build: a report or report clear after a draw of
// the batch that counts ZPASS pixels is an entry in CTL_ZQ_EVENTS (the
// draws before it, its kind, its value's address) instead of the batch's
// end; the counting draws count in their records (EXT_ZPASS_PASSED).  The
// next parse resolves the list before anything else, in order, from those
// counts (zpass_resolve; its batch's raster passes are done then), or at
// the render's end a parse that resolves only (CTL_ZQ_RESOLVE): the same
// values in RAM, and CTL_ZPASS_COUNT, as when the batch ended at each.  (A
// later fence write in the batch to a report's value drops that report's
// write: fence_write32.)
#ifndef NV2A_CPP
bool zpass_list_room() { return (gpu.data[CTL_ZQ_COUNT] & 0xFFu) < ZQ_EVENTS; }
void zpass_event(uint kind, uint a) {
    uint q = gpu.data[CTL_ZQ_COUNT], e = CTL_ZQ_EVENTS + (q & 0xFFu) * 2u;
    gpu.data[e] = kind | gpu.data[CTL_DRAW_COUNT] << 8;
    gpu.data[e + 1u] = a;
    gpu.data[CTL_ZQ_COUNT] = q + 1u;
}
void zpass_resolve() {
    uint q = gpu.data[CTL_ZQ_COUNT];
    if (q == 0u) return;
    uint n = min(gpu.data[CTL_DRAW_COUNT], MAX_DRAWS), c = gpu.data[CTL_ZPASS_COUNT], d = 0u;
    for (uint e = 0u; e <= (q & 0xFFu); e++) {
        uint ev = e < (q & 0xFFu) ? gpu.data[CTL_ZQ_EVENTS + e * 2u] : n << 8;   // (then the batch's end)
        for (uint end = min(ev >> 8, n); d < end; d++)
            if ((dext(d, EXT_TWO_SIDE_LIGHT) & 4u) != 0u) c += dext(d, EXT_ZPASS_PASSED);
        if (ev % 256u == ZQ_CLEAR) c = 0u;
        else if (ev % 256u == ZQ_REPORT) ram_write32(gpu.data[CTL_ZQ_EVENTS + e * 2u + 1u], c);
    }
    gpu.data[CTL_ZPASS_COUNT] = c;
    gpu.data[CTL_ZQ_COUNT] = 0u;
}
#endif
uint pb_read(uint g) {
#ifdef NV2A_CPP
    return PB_FETCH32(pb_base, g);   // (one lane on the CPU: no fetch latency to hide)
#else
    uint v = g == g_la_get ? g_la_val : PB_FETCH32(pb_base, g);
    g_la_get = g + 4u;
    g_la_val = PB_FETCH32(pb_base, g + 4u);
    return v;
#endif
}
void pb_ram_written() { g_la_get = 0xFFFFFFFFu; }

// Derived state kept in registers, recomputed after a register it depends
// on is written (pg_write() clears the flags): whether the batch's next
// draw samples its surfaces (samples_batch_surface()), and the attributes
// that have arrays.
bool g_samples_known = false;   // samples_batch_surface() was false, and still is
bool g_array_mask_ok = false;
uint g_array_mask = 0u;

#include "nv2a_method_code.glsl"

// A Kelvin method's entry (its code and its slot in
// the register file), in shared memory, copied in at the start of each
// dispatch: a large constant array indexed at run time can cost a copy per
// use on some drivers.  Half (m / 4) % 2 of word m / 8.
shared uint s_mcode[1024];
uint method_entry(uint m) { return (s_mcode[(m >> 3) & 1023u] >> ((m & 4u) << 2)) & 0xFFFFu; }
// Its slot (SINK_SLOT for a method whose value nothing reads; an entry with
// a code but MC_ATTR: entry & MC_SLOT_MASK).
uint method_slot(uint m) { uint e = method_entry(m); return e < MC_ATTRS ? SINK_SLOT : e & MC_SLOT_MASK; }

// Stores a method's value (slot: its method_slot()).
void pg_write_at(uint slot, uint method, uint value) {
    s_set(slot, value);
    if ((method & ~0xFFu) == NV097_SET_TEXTURE_OFFSET || method == NV097_SET_SHADER_STAGE_PROGRAM)
        g_samples_known = false;
    if (method - NV097_SET_VERTEX_DATA_ARRAY_FORMAT < 64u) g_array_mask_ok = false;
}
void pg_write(uint method, uint value) { pg_write_at(method_slot(method), method, value); }

// The attributes with an array (SET_VERTEX_DATA_ARRAY_FORMAT size != 0).
uint array_attributes() {
    if (!g_array_mask_ok) {
        uint m = 0u;
        for (uint i = 0u; i < 16u; i++)
            if (NV_GET(pg_read_n(NV097_SET_VERTEX_DATA_ARRAY_FORMAT, i), NV097_SET_VERTEX_DATA_ARRAY_FORMAT_SIZE) != 0u) m |= 1u << i;
        g_array_mask = m;
        g_array_mask_ok = true;
    }
    return g_array_mask;
}

// ===================== State shaders ======================================
// LAUNCH_TRANSFORM_PROGRAM runs the transform program once, on
// SET_TRANSFORM_DATA as v0; what it writes to constant memory stays (D3D's
// RunVertexStateShader).

// Constant memory: the live copy, or a draw's version (carry_resolve()).
uint g_vsh_const_base = 0u;   // a draw version's page table (used while g_vsh_draw)
bool g_vsh_draw = false;   // running a draw's program: no constant writes

vec4 vsh_const(uint i) {
    if (!g_vsh_draw) return uintBitsToFloat(s_reg4(S_CONST / 4u + min(i, 191u)));
    uint b = vconst_dword(g_vsh_const_base, min(i, 191u));
    return vec4(uintBitsToFloat(gpu.data[b]), uintBitsToFloat(gpu.data[b + 1u]),
                uintBitsToFloat(gpu.data[b + 2u]), uintBitsToFloat(gpu.data[b + 3u]));
}
void vsh_const_write(uint i, vec4 v, uint mask) {
    if (i >= 192u || g_vsh_draw) return;
    uint b = i * 4u;
    if ((mask & 8u) != 0u) const_set(b, floatBitsToUint(v.x));
    if ((mask & 4u) != 0u) const_set(b + 1u, floatBitsToUint(v.y));
    if ((mask & 2u) != 0u) const_set(b + 2u, floatBitsToUint(v.z));
    if ((mask & 1u) != 0u) const_set(b + 3u, floatBitsToUint(v.w));
}

#include "nv2a_vsh.glsl"

// Vertex fetch for carry_resolve(): a draw's vertex state version.
uint g_vstate_regs = VSTATE_DW;   // (vstate_base(0))
vec4 current_attribute(uint i) {
    uint b = g_vstate_regs + VSTATE_CUR_ATTR + i * 4u;
    return vec4(uintBitsToFloat(gpu.data[b]), uintBitsToFloat(gpu.data[b + 1u]),
                uintBitsToFloat(gpu.data[b + 2u]), uintBitsToFloat(gpu.data[b + 3u]));
}
#include "nv2a_fetch.glsl"
#include "nv2a_ramht.glsl"
#include "nv2a_method_error.glsl"

// The method entries' copy.
void method_code_init(uint lane) {
    for (uint i = lane; i < 1024u; i += PARSE_LANES) s_mcode[i] = nv_method_code(i);
    g_work += (1024u + PARSE_LANES - 1u) / PARSE_LANES;
    memoryBarrierShared(); barrier();
}


void launch_transform_program(uint start) { PROF_ZONE(PC_CARRY);
    g_work += 4096u;
    for (uint i = 0u; i < 16u; i++) v_regs[i] = vec4(0.0f);
    for (uint c = 0u; c < 4u; c++)
        v_regs[0][c] = uintBitsToFloat(pg_read_n(NV097_SET_TRANSFORM_DATA, c));
    for (uint i = 0u; i < 12u; i++) r_regs[i] = vec4(0.0f);
    for (uint i = 0u; i < 16u; i++) o_regs[i] = vec4(0.0f, 0.0f, 0.0f, 1.0f);
    r_regs[12] = o_regs[0];   // r12 is oPos (nv2a_xform.glsl transform_vertex())
    a0 = 0;
    run_program(min(start, 135u));
}

// Record RAM written by the GPU (copied back when RAM is a mirror).  A
// range equal to the list's last one of this parse is not listed again, but
// for the batch's surface stores at its end (mark_surface_dirty): those are
// the list's last entries then (the renderer's surface residency, which
// takes a list kept across parses from where it left off).
uint g_dirty_floor = 0u;   // the list's length when this parse began
void append_dirty(uint start, uint size) {
    uint n = gpu.data[CTL_DIRTY_COUNT];
    if (n < MAX_DIRTY) {
        gpu.data[CTL_DIRTY + n * 2u] = start;
        gpu.data[CTL_DIRTY + n * 2u + 1u] = size;
    }
    gpu.data[CTL_DIRTY_COUNT] = n + 1u;
}

void mark_dirty(uint start, uint size) {
    uint n = gpu.data[CTL_DIRTY_COUNT];
    if (n > g_dirty_floor && n <= MAX_DIRTY &&
        gpu.data[CTL_DIRTY + (n - 1u) * 2u] == start &&
        gpu.data[CTL_DIRTY + (n - 1u) * 2u + 1u] == size)
        return;
    append_dirty(start, size);
}

void mark_surface_dirty(uint start, uint size) { append_dirty(start, size); }

// ===================== Instance memory (RAMHT, DMA objects) ================

// Instance memory: at a base, or (bit 0 set) the hardware's layout, counted
// down from the RAM top (the base) in 64-byte blocks (Nv2aState::pramin_ptr).
uint pramin_read(uint off) {
    uint base = gpu.data[CTL_PRAMIN_BASE];
    if ((base & 1u) != 0u) return ram_read32((base & ~1u) - (off & ~63u) - 64u + (off & 60u));
    return ram_read32(base + off);
}

// Object handle → instance offset (RAMHT scan; ~0 when absent).  Each entry
// is { handle, context }; context bit 31 = valid, [15:0] = instance / 16.
uint ramht_lookup(uint handle) {   // (nv2a_ramht.glsl)
    uint reg  = gpu.data[CTL_RAMHT];
    uint base = nv_ramht_base(reg), mask = nv_ramht_size(reg) - 1u;
    uint o = nv_ramht_first(reg, handle);
    for (uint i = nv_ramht_search(reg); i != 0u; --i, o = (o + 8u) & mask) {
        g_work++;
        if (pramin_read(base + o) != handle) continue;
        uint ctx = pramin_read(base + o + 4u);
        if (nv_ramht_valid(reg, ctx)) return (ctx & 0xFFFFu) << 4;
    }
    return 0xFFFFFFFFu;
}

// DMA object base: frame[31:12] | flags[31:20] (as xemu).
uint dma_object_base(uint inst) {
    uint flags = pramin_read(inst);
    uint frame = pramin_read(inst + 8u);
    // (In guest RAM: masked to its size, 64 / 128 / 256 MB.)
    return ((frame & 0xFFFFF000u) | ((flags >> 20) & 0xFFFu)) & ram_mask();
}

uint dma_handle_base(uint handle) {
    uint inst = ramht_lookup(handle);
    return dma_object_base(inst != 0xFFFFFFFFu ? inst : (handle & 0xFFFFu) << 4);
}

// RAM address of the colour / zeta surface: the SET_SURFACE_*_OFFSET value is
// relative to the DMA object named by SET_CONTEXT_DMA_COLOR / _ZETA.  Direct3D
// points that object at RAM base 0 and puts the full address in the offset, so
// the base is 0; pbkit (nxdk) points the colour object (DMA channel 9) at the
// current back buffer and uses offset 0, so the base must be added or the
// surface lands at RAM offset 0.
uint color_surface_addr() {
    return (dma_handle_base(pg_read(NV097_SET_CONTEXT_DMA_COLOR)) +
            pg_read(NV097_SET_SURFACE_COLOR_OFFSET)) & ram_mask();
}
uint zeta_surface_addr() {
    return (dma_handle_base(pg_read(NV097_SET_CONTEXT_DMA_ZETA)) +
            pg_read(NV097_SET_SURFACE_ZETA_OFFSET)) & ram_mask();
}

// The surface rectangle in pixels, [x0, x1) × [y0, y1): the clip
// (anti-aliased surfaces hold 2 × 1 / 2 × 2 samples per clip unit), and on a
// swizzled surface no more than its size (SET_SURFACE_FORMAT WIDTH / HEIGHT,
// log2).  Direct3D and pbkit leave the clip as it was when they switch to a
// swizzled surface, often the 640 × 480 framebuffer's: beyond the swizzled
// size the pixel addresses wrap, and storing that part would overwrite the
// surface.  (Golden: Texture render target.)
uvec4 surface_rect(uint format) {
    uint clip_h = pg_read(NV097_SET_SURFACE_CLIP_HORIZONTAL);
    uint clip_v = pg_read(NV097_SET_SURFACE_CLIP_VERTICAL);
    uvec2 aa = aa_factor(format);
    uint x = NV_GET(clip_h, NV097_SET_SURFACE_CLIP_HORIZONTAL_X), w = NV_GET(clip_h, NV097_SET_SURFACE_CLIP_HORIZONTAL_WIDTH);
    uint y = NV_GET(clip_v, NV097_SET_SURFACE_CLIP_VERTICAL_Y), h = NV_GET(clip_v, NV097_SET_SURFACE_CLIP_VERTICAL_HEIGHT);
    uvec4 r = uvec4(x * aa.x, y * aa.y, min((x + w) * aa.x, 4096u), min((y + h) * aa.y, 4096u));
    if (NV_IS(format, NV097_SET_SURFACE_FORMAT_TYPE, SWIZZLE)) {
        r.z = min(r.z, 1u << min(NV_GET(format, NV097_SET_SURFACE_FORMAT_WIDTH) & 0xFu, 12u));
        r.w = min(r.w, 1u << min(NV_GET(format, NV097_SET_SURFACE_FORMAT_HEIGHT) & 0xFu, 12u));
        SET_XY(r, min(XY(r), ZW(r)));
    }
    return r;
}

// Bytes a surface of `r` (from surface_rect) covers from its base address.
uint surface_bytes(uint format, uvec4 r, uint pitch, uint bpp) {
    if (NV_IS(format, NV097_SET_SURFACE_FORMAT_TYPE, SWIZZLE)) return r.z * r.w * bpp;   // (powers of two)
    return r.w == 0u ? 0u : (r.w - 1u) * pitch + r.z * bpp;
}

// ===================== Draws ===============================================

// Triangle-list vertices for an NV2A primitive of `n` stream vertices (the
// vertex shader maps each list vertex back to its stream vertex; points
// and line segments become quads of six).
uint list_vertex_count(uint prim, uint n) {
    // Polygons in LINE / POINT fill mode (SET_FRONT_POLYGON_MODE): a line
    // (edge) or point quad per corner of each polygon.
    uint fill = prim >= 5u ? pg_read(NV097_SET_FRONT_POLYGON_MODE) : NV097_SET_FRONT_POLYGON_MODE_V_FILL;
    if (fill == NV097_SET_FRONT_POLYGON_MODE_V_POINT || fill == NV097_SET_FRONT_POLYGON_MODE_V_LINE) {
        switch (prim) {
        case 5u:  return (n / 3u) * 18u;                          // TRIANGLES
        case 6u: case 7u: return n >= 3u ? (n - 2u) * 18u : 0u;   // STRIP / FAN
        case 8u:  return (n / 4u) * 24u;                          // QUADS
        case 9u:  return n >= 4u ? ((n - 2u) / 2u) * 24u : 0u;    // QUAD_STRIP
        case 10u: return n >= 3u ? n * 6u : 0u;                   // POLYGON
        default:  return 0u;
        }
    }
    switch (prim) {
    case 1u:  return n * 6u;                           // POINTS
    case 2u:  return (n / 2u) * 6u;                    // LINES
    case 3u:  return n >= 2u ? n * 6u : 0u;            // LINE_LOOP
    case 4u:  return n >= 2u ? (n - 1u) * 6u : 0u;     // LINE_STRIP
    case 5u:  return n - n % 3u;                       // TRIANGLES
    case 6u:                                           // TRIANGLE_STRIP
    case 7u:                                           // TRIANGLE_FAN
    case 10u: return n >= 3u ? (n - 2u) * 3u : 0u;     // POLYGON
    case 8u:  return (n / 4u) * 6u;                    // QUADS
    case 9u:  return n >= 4u ? ((n - 2u) / 2u) * 6u : 0u; // QUAD_STRIP
    default:  return 0u;
    }
}

// The versions of the vertex state for a draw: new copies of whatever
// changed since the batch's latest ones.
uint snapshot_vstate() {
    uint n = g_vstate_count;
    uint nr = n & 0xFFFFu, nc = n >> 16;
    // (ends_batch keeps one version of each in reserve)
    if (nr >= MAX_VSTATE) { vstate_regs_dirty = false; gpu.data[CTL_ERROR] += 1u; }
    if (nc >= MAX_VSTATE) { vstate_consts_dirty = false; gpu.data[CTL_ERROR] += 1u; }
    if (vstate_regs_dirty || nr == 0u) {
        // (The vertex state block and the current attributes after it.)
        copy4(vstate_base(nr), VS_FIRST_SLOT, VSTATE_REG_DWORDS / 4u);
        nr++;
        PROF_COUNT(vreg_versions++);
        vstate_regs_dirty = false;
    }
    if (vstate_consts_dirty || nc == 0u) {
        // New pages for the pages written since the previous version (all
        // for the batch's first), the previous version's for the others;
        // consecutive new pages are copied as one run.
        uint tab = VSTATE_PTAB_DW + nc * VSTATE_PTAB_DWORDS;
        uint prev = VSTATE_PTAB_DW + (nc == 0u ? 0u : nc - 1u) * VSTATE_PTAB_DWORDS;
        uint dirty = nc == 0u ? (1u << VCONST_PAGES) - 1u : g_vconst_dirty_pages;
        uint run = 0u, run_src = 0u, run_page = 0u;
        for (uint p = 0u; p < VCONST_PAGES; p++) {
            uint page;
            if ((dirty & (1u << p)) != 0u) {
                page = g_vpage_count++;
                if (run == 0u) { run_src = p; run_page = page; }
                run++;
                PROF_COUNT(vconst_pages++);
            } else {
                page = gpu.data[prev + p];
                if (run != 0u) copy4(VSTATE_CONST_DW + run_page * VCONST_PAGE_DWORDS, S_CONST + run_src * 64u, run * 16u);
                run = 0u;
            }
            gpu.data[tab + p] = page;
        }
        if (run != 0u) copy4(VSTATE_CONST_DW + run_page * VCONST_PAGE_DWORDS, S_CONST + run_src * 64u, run * 16u);
        g_vconst_dirty_pages = 0u;
        nc++;
        PROF_COUNT(vconst_versions++);
        vstate_consts_dirty = false;
    }
    g_vstate_count = nr | (nc << 16);
    gpu.data[CTL_VSTATE_COUNT] = g_vstate_count;
    return (nr - 1u) | ((nc - 1u) << 16);
}

// The program version for a program draw: a new copy of the live program
// when it changed since the batch's latest one (batch_end_reason() keeps
// one in reserve).
uint snapshot_vprog() {
    if (vprog_dirty || g_vprog_count == 0u) {
        uint dst = vprog_base(g_vprog_count) / 4u, src = VS_PROGRAM_DW / 4u;
        g_work += VPROG_DWORDS / 4u;
        [[dont_unroll]] for (uint i = 0u; i < VPROG_DWORDS / 4u; i++) {
            uvec4 w = gpu4.data4[src + i];   // (C++: through the value, not the proxies)
            gpu4.data4[dst + i] = w;
        }
        g_vprog_count++;
        vprog_dirty = false;
    }
    return g_vprog_count - 1u;
}

// ===================== Vertex output carryover ===========================
// An output a vertex program does not write keeps the value of the vertex
// the NV2A processed six vertices earlier: six output buffers used round
// robin across draws, starting at (0, 0, 0, 1) (fog_carryover_tests
// CarryoverVertexSlots: after a marker vertex, vertices 5 and 11 of the
// next draw inherit it, whatever came before).  Only oFog carries
// (CARRY_OUTPUTS; texture coordinates do not, texcoord_carryover_tests).
//
// The parser counts vertices into the buffers (CTL_CARRY_SLOT) and notes
// the batch's last vertex per buffer (CTL_CARRY_OWNER).  At the end of the
// dispatch carry_resolve() runs the vertex program on those (at most six)
// vertices, into the value buffer of the next batch; a draw's vertex shader
// reads the buffer of its batch (CTL_CARRY_PARITY).  A draw that reads
// carried values after a draw of its own batch starts a new batch.
CONST uint CARRY_NONE = 0xFFFFFFFFu;
CONST uint CARRY_READ = 1u, CARRY_FLIP = 2u, CARRY_INIT = 4u, CARRY_IDLE = 8u;
bool g_end_upload = false;   // a program upload after draws that own carried outputs, or the batch ends at one

// The program at `start`: the outputs it writes [15:0] (bit per output
// register) and the inputs it reads [31:16] (bit per v register, any
// operand that selects it), cached per start until the next upload.
uint program_io(uint start) {
    if (gpu.data[CTL_CARRY_PROG] == start) return gpu.data[CTL_CARRY_PROG + 1u];
    uint mask = 0u;
    [[dont_unroll]] for (uint slot = start; slot < 136u; slot++) {
        uint b = VS_PROGRAM_DW + slot * 4u;
        uint w1 = gpu.data[b + 1u], w2 = gpu.data[b + 2u], w3 = gpu.data[b + 3u];
        g_work++;
        if (NV_GET(w3, NV_VSH_W3_OUT_O_MASK) != 0u && NV_GET(w3, NV_VSH_W3_OUT_ORB) != 0u)
            mask |= 1u << (NV_GET(w3, NV_VSH_W3_OUT_ADDRESS) & 0xFu);
        // (temporary r12 is oPos)
        if (NV_GET(w2, NV_VSH_W2_A_MUX) == NV_VSH_MUX_V || NV_GET(w2, NV_VSH_W2_B_MUX) == NV_VSH_MUX_V ||
            NV_GET(w3, NV_VSH_W3_C_MUX) == NV_VSH_MUX_V)
            mask |= 0x10000u << NV_GET(w1, NV_VSH_W1_V);
        if (NV_GET(w3, NV_VSH_W3_FINAL) != 0u) break;
    }
    gpu.data[CTL_CARRY_PROG] = start;
    gpu.data[CTL_CARRY_PROG + 1u] = mask;
    return mask;
}
uint carry_written(uint start) { return program_io(start) & 0xFFFFu; }

// The program at `start` writes constant memory (a destination that is not an output).
bool program_writes_constants(uint start) {
    [[dont_unroll]] for (uint slot = start; slot < 136u; slot++) {
        uint w3 = gpu.data[VS_PROGRAM_DW + slot * 4u + 3u];
        g_work++;
        if (((w3 >> 12) & 0xFu) != 0u && ((w3 >> 11) & 1u) == 0u) return true;
        if ((w3 & 1u) != 0u) break;
    }
    return false;
}

bool carry_program() { return (pg_read(NV097_SET_TRANSFORM_EXECUTION_MODE) & 3u) == 2u; }
// The inputs a fixed-function draw reads under the current state.
uint fixed_reads() {
    uint gen = 0u;
    for (uint i = 0u; i < 4u * NV097_TEXTURE_STAGES; i++) gen |= pg_read_n(NV097_SET_TEXGEN_S, i);
    return fixed_function_reads(pg_read(NV097_SET_SKIN_MODE), pg_read(NV097_SET_LIGHTING_ENABLE) != 0u, gen != 0u,
                                pg_read(NV097_SET_FOG_GEN_MODE_P));
}

// The carried outputs the current program leaves unwritten (its draws take
// them from the value buffer), and those of them the state reads: oFog with
// fog on.
uint carry_unwritten() {
    if (!carry_program()) return 0u;
    return CARRY_OUTPUTS & ~carry_written(min(pg_read(NV097_SET_TRANSFORM_PROGRAM_START), 135u));
}
uint carry_reads() { return pg_read(NV097_SET_FOG_ENABLE_P) != 0u ? carry_unwritten() : 0u; }

// Some CTL_CARRY_OWNER entry is set (they are set by carry_note_draw() and
// cleared at the start of each dispatch only).
bool g_carry_pending = false;
bool carry_pending() { return g_carry_pending; }

void carry_begin_dispatch() {
    uint f = gpu.data[CTL_CARRY_FLAGS];
    if ((f & CARRY_INIT) == 0u) {
        for (uint i = 0u; i < 2u * 6u * 16u; i++)
            for (uint c = 0u; c < 4u; c++)
                gpu.data[CTL_CARRY_VALUES + i * 4u + c] = floatBitsToUint(c == 3u ? 1.0f : 0.0f);
        gpu.data[CTL_CARRY_SLOT] = 0u;
        gpu.data[CTL_CARRY_PARITY] = 0u;
        gpu.data[CTL_CARRY_PROG] = CARRY_NONE;
        f = CARRY_INIT;
    }
    if ((f & CARRY_FLIP) != 0u) gpu.data[CTL_CARRY_PARITY] ^= 1u;
#ifdef NV2A_CPP
    // (The lag model: the last dispatch reached PUT, but in emulated time
    // the GPU is still busy with it; Nv2aCpuPusher::carry_busy.)
    if (cpp_carry_busy) f &= ~CARRY_IDLE;
#endif
    // The round robin starts over after the pusher ran idle (CarryoverNopDraw:
    // with idle waits around a draw, the next draw inherits from it alone).
    if ((f & CARRY_IDLE) != 0u) gpu.data[CTL_CARRY_SLOT] = 0u;
    gpu.data[CTL_CARRY_FLAGS] = f & ~(CARRY_FLIP | CARRY_IDLE);
    for (uint k = 0u; k < 6u; k++) gpu.data[CTL_CARRY_OWNER + k] = CARRY_NONE;
}

// At each draw: its first buffer, the batch's value buffer and the outputs
// its program leaves unwritten that the state reads (the draw's vertices
// take those from the buffers).  If it writes oFog, its last six vertices
// own their buffers (a vertex that does not write it leaves its buffer as
// it was; the fixed function writes it, but is only modelled for the
// SPEC_ALPHA / FOG_X generators).
void carry_note_draw(uint draw_idx, uint stream_count) {
    bool program = carry_program();
    uint unwritten = carry_unwritten(), reads = carry_reads();
    if (reads != 0u) gpu.data[CTL_CARRY_FLAGS] |= CARRY_READ;
    // SET_TRANSFORM_PROGRAM_CXT_WRITE_EN: the draw's program writes constants (what the
    // vertex shader tests read back through PGRAPH RDI): noted for cxt_write_resolve().
    if (program && pg_read(NV097_SET_TRANSFORM_PROGRAM_CXT_WRITE_EN) != 0u &&
        program_writes_constants(min(pg_read(NV097_SET_TRANSFORM_PROGRAM_START), 135u))) {
        uint k = gpu.data[CTL_CXT_COUNT];
        if (k < CXT_LIST_MAX) {
            gpu.data[CTL_CXT_LIST + k * 2u] = draw_idx;
            gpu.data[CTL_CXT_LIST + k * 2u + 1u] = stream_count;
            gpu.data[CTL_CXT_COUNT] = k + 1u;
        }
    }
    uint base = gpu.data[CTL_CARRY_SLOT];
    gpu.data[DRAW_CARRY_DW + draw_idx] = base | (gpu.data[CTL_CARRY_PARITY] << 3) | (reads << 16);
    uint n = stream_count;
    uint gen = pg_read(NV097_SET_FOG_GEN_MODE_P);
    if (program ? unwritten == 0u : gen == 0u || gen > 3u)
        for (uint i = n > 6u ? n - 6u : 0u; i < n; i++) {
            gpu.data[CTL_CARRY_OWNER + (base + i) % 6u] = draw_idx | (min(i, 0x3FFFFFu) << 10);
            g_carry_pending = true;
        }
    gpu.data[CTL_CARRY_SLOT] = (base + n) % 6u;
}

// Runs stream vertex `s` of draw `draw` (its program, or for the fixed
// function its fog coordinate / specular alpha) on the carried values at
// `dst`, writing them back.
void carry_resolve_vertex(uint draw, uint s, uint dst) {
    uint v = dext(draw, EXT_VSTATE);
    g_vstate_regs = vstate_base(v & 0xFFFFu);
    if ((dext(draw, EXT_TRANSFORM_MODE) & 3u) != 2u) {
        // The fixed function: only its fog output, from the one attribute it takes.
        bool spec = gpu.data[g_vstate_regs + NV097_SET_FOG_GEN_MODE_P_VS] == 0u;
        g_fetch_mask = NV2A_VA_BIT(spec ? NV2A_VA_SPECULAR : NV2A_VA_FOG);
        fetch_vertex(draw, s);
        g_fetch_mask = NV2A_VA_ALL;
        gpu.data[dst + 5u * 4u] = floatBitsToUint(spec ? clamp(v_regs[NV2A_VA_SPECULAR].w, 0.0f, 1.0f) : v_regs[NV2A_VA_FOG].x);
        return;
    }
    g_fetch_mask = dext(draw, EXT_VREADS);   // (the inputs the program reads)
    fetch_vertex(draw, s);
    g_fetch_mask = NV2A_VA_ALL;
    for (uint i = 0u; i < 13u; i++) r_regs[i] = vec4(0.0f);
    for (uint o = 0u; o < 16u; o++) {
        uint b = dst + o * 4u;
        o_regs[o] = vec4(uintBitsToFloat(gpu.data[b]), uintBitsToFloat(gpu.data[b + 1u]),
                         uintBitsToFloat(gpu.data[b + 2u]), uintBitsToFloat(gpu.data[b + 3u]));
    }
    a0 = 0;
    g_vsh_const_base = VSTATE_PTAB_DW + (v >> 16) * VSTATE_PTAB_DWORDS;
    g_vsh_draw = true;
    g_vsh_program = vprog_base(dext(draw, EXT_VPROG));
    g_work += 1024u;
    run_program(min(dext(draw, EXT_PROGRAM_START), 135u));
    g_vsh_program = VS_PROGRAM_DW;
    g_vsh_draw = false;
    for (uint o = 0u; o < 16u; o++) {
        if ((CARRY_OUTPUTS & (1u << o)) == 0u) continue;
        for (uint c = 0u; c < 4u; c++) gpu.data[dst + o * 4u + c] = floatBitsToUint(o_regs[o][c]);
    }
}

// End of the dispatch: the draws noted by carry_note_draw() with constant writes run their
// program on every stream vertex, in order, on the live constants (reads and writes).
void cxt_write_resolve() {
    uint n = gpu.data[CTL_CXT_COUNT];
    for (uint k = 0u; k < n; k++) {
        uint draw = gpu.data[CTL_CXT_LIST + k * 2u], count = min(gpu.data[CTL_CXT_LIST + k * 2u + 1u], 4096u);
        uint v = dext(draw, EXT_VSTATE);
        g_vstate_regs = vstate_base(v & 0xFFFFu);
        g_vsh_program = vprog_base(dext(draw, EXT_VPROG));
        for (uint s = 0u; s < count; s++) {
            fetch_vertex(draw, s);
            for (uint i = 0u; i < 13u; i++) r_regs[i] = vec4(0.0f);
            for (uint o = 0u; o < 16u; o++) o_regs[o] = vec4(0.0f, 0.0f, 0.0f, 1.0f);
            a0 = 0;
            g_work += 1024u;
            run_program(min(dext(draw, EXT_PROGRAM_START), 135u));
        }
    }
    g_vsh_program = VS_PROGRAM_DW;
    gpu.data[CTL_CXT_COUNT] = 0u;
}

// End of the dispatch: the next batch's carried values.  Only while some
// draw reads them (or a program upload followed them, as before a draw
// with a program that leaves outputs unwritten): at most six program runs.
void carry_resolve() { PROF_ZONE(PC_CARRY); PROF_COUNT(carry_resolves++);
    if (!carry_pending()) return;
#ifdef NV2A_CPP
    // (The lag model: Nv2aCpuPusher::carry_resolve_all.)
    if (!cpp_carry_resolve_all)
#endif
    if ((gpu.data[CTL_CARRY_FLAGS] & CARRY_READ) == 0u && !g_end_upload) return;
    uint p = gpu.data[CTL_CARRY_PARITY];
    for (uint k = 0u; k < 6u; k++) {
        uint src = CTL_CARRY_VALUES + (p * 6u + k) * 64u;
        uint dst = CTL_CARRY_VALUES + ((p ^ 1u) * 6u + k) * 64u;
        for (uint i = 0u; i < 64u; i++) gpu.data[dst + i] = gpu.data[src + i];
        uint own = gpu.data[CTL_CARRY_OWNER + k];
        if (own != CARRY_NONE) carry_resolve_vertex(own & 0x3FFu, own >> 10, dst);
    }
    gpu.data[CTL_CARRY_FLAGS] |= CARRY_FLIP;
}

// ===================== Attribute carryover ================================
// After an array draw (arrays, indices or inline vertices), an attribute it
// fetched from an array keeps the value of the draw's last vertex as its
// current value, in the order the program sees it (D3DCOLOR as BGRA;
// attribute_carryover_tests, also SquashedDrawArrays: the last vertex sent,
// not the highest index).  Read from the vertex only when needed: before the
// attribute is set or a draw takes the current value, and at the end of the
// dispatch (the draw records are per batch).
void attr_carry_resolve(uint mask) { PROF_ZONE(PC_ATTR);
    uint pending = gpu.data[CTL_ATTR_CARRY_MASK];
    mask &= pending;
    if (mask == 0u) return;
    gpu.data[CTL_ATTR_CARRY_MASK] = pending & ~mask;
    [[dont_unroll]] for (uint i = 0u; i < 16u; i++) {
        if ((mask & (1u << i)) == 0u) continue;
        uint src = gpu.data[CTL_ATTR_CARRY + i];
        uint draw = src & 0x3FFu, s = src >> 10;
        uint kind = ds(draw, DS_DRAW_KIND), first = ds(draw, DS_FIRST);
        uint vertex = kind == 0u ? first + s : kind == 1u ? gpu.data[SCRATCH_DW + first + s] : s;
        g_work += 16u;
        vec4 v = fetch_attribute(draw, i, vertex, kind, first);
        for (uint c = 0u; c < 4u; c++) attr_set(S_ATTR + i * 4u + c, floatBitsToUint(v[c]));
    }
}

// The active general combiner stages' outputs make a DRAW_ARRAYS trap
// (nv2a_method_error.glsl): taken at each parse's start and at each BEGIN.
bool g_comb_invalid;
void comb_check() {
    uint n = min(NV_GET(pg_read(NV097_SET_COMBINER_CONTROL), NV097_SET_COMBINER_CONTROL_ITERATION_COUNT), 8u), ns = 0u;
    for (uint s = 0u; s < n; s++) ns |= nv_combiner_output_error(pg_read_n(NV097_SET_COMBINER_COLOR_OCW, s), pg_read_n(NV097_SET_COMBINER_ALPHA_OCW, s));
    g_comb_invalid = ns != 0u;
}

// A draw's attributes without an array take the current values.
void attr_carry_begin() {
    attr_carry_resolve(~array_attributes() & 0xFFFFu);
}

void attr_carry_note_draw(uint draw_idx, uint kind, uint stream_count) {
    if (kind > 2u || stream_count == 0u) return;
    uint arrays = array_attributes();
    uint src = draw_idx | (min(stream_count - 1u, 0x3FFFFFu) << 10);
    for (uint m = arrays; m != 0u; m &= m - 1u) gpu.data[CTL_ATTR_CARRY + uint(findLSB(m))] = src;
    gpu.data[CTL_ATTR_CARRY_MASK] |= arrays;
}

// ===================== 2D objects ==========================================
// The NV04-style 2D classes beside Kelvin: surfaces 2D (0x42 / 0x62: the
// source / destination DMA objects, offsets, pitches and colour format),
// image blit (0x9F), clip rectangle (0x19), beta (0x12), beta4 (0x72),
// solid line (0x5C) and memory to memory format (0x39).  One state for
// each (CTL_2D, written by their methods whichever object is bound).  The
// operations work on guest RAM, between batches: a method that starts one
// ends the batch first when the batch has draws, a pending draw or a clear
// (ends_batch()), so the surfaces the operation reads or writes are in RAM.
// Image blits and memory copies run on every invocation (queued like the
// cooperative copies), lines on invocation 0.
CONST uint S2D_SRC_DMA = 0u, S2D_DST_DMA = 1u, S2D_FORMAT = 2u, S2D_PITCH = 3u,
           S2D_OFF_SRC = 4u, S2D_OFF_DST = 5u,
           BLT_OP = 6u, BLT_IN = 7u, BLT_OUT = 8u, BLT_CLIP = 9u, CLIP_POINT = 10u, CLIP_SIZE = 11u,
           BETA1 = 12u, BETA4 = 13u, BLT_BETA = 14u,
           LIN_OP = 16u, LIN_FORMAT = 17u, LIN_COLOR = 18u, LIN_START = 19u, LIN_CLIP = 20u,
           M2M_IN_DMA = 21u, M2M_OUT_DMA = 22u, M2M_OFF_IN = 23u, M2M_OFF_OUT = 24u,
           M2M_PITCH_IN = 25u, M2M_PITCH_OUT = 26u, M2M_LEN = 27u, M2M_COUNT = 28u, M2M_FORMAT = 29u,
           LIN32_X0 = 15u, LIN32_Y0 = 30u, LIN32_X1 = 31u;
uint s2d(uint f) { return gpu.data[CTL_2D + f]; }
void s2d_set(uint f, uint v) { gpu.data[CTL_2D + f] = v; }

bool two_d_class(uint cls) {
    return cls == NV04_CONTEXT_SURFACES_2D || cls == NV10_CONTEXT_SURFACES_2D || cls == NV15_IMAGE_BLIT ||
           cls == NV01_CONTEXT_CLIP_RECTANGLE || cls == NV01_CONTEXT_BETA || cls == NV04_CONTEXT_BETA ||
           cls == NV04_RENDER_SOLID_LIN || cls == NV03_MEMORY_TO_MEMORY_FORMAT;
}
// Methods that read or write RAM: image blit SIZE, solid line END (LIN)
// and the last coordinate of LIN32, M2MF BUFFER_NOTIFY.
bool two_d_operation(uint cls, uint method) {
    return (cls == NV15_IMAGE_BLIT && method == NV09F_SIZE) ||
           (cls == NV04_RENDER_SOLID_LIN && method >= NV05C_LIN && method < NV05C_LIN32 && (method & 4u) != 0u) ||
           (cls == NV04_RENDER_SOLID_LIN && method >= NV05C_LIN32 && method < NV05C_LIN32_END && (method & 0xCu) == 0xCu) ||
           (cls == NV03_MEMORY_TO_MEMORY_FORMAT && method == NV039_BUFFER_NOTIFY);
}

// Bytes per pixel of a surfaces 2D colour format (Y8 1; X1R5G5B5, R5G6B5,
// Y16 2; the 32-bit ones 4).
uint s2d_bpp(uint fmt) { return fmt == 1u ? 1u : fmt <= 5u ? 2u : 4u; }

// Does the object `handle` names exist with class `cls`?  (The null object,
// class 0x30, unbinds a clip rectangle or a beta.)
bool object_is(uint handle, uint cls) {
    uint inst = ramht_lookup(handle);
    return inst != 0xFFFFFFFFu && NV_GET(pramin_read(inst), NV_PGRAPH_CTX_SWITCH1_GRCLASS) == cls;
}

// A pixel of 1, 2 or 4 bytes.  Narrow writes are two atomics on disjoint
// bits of the dword, so neighbouring invocations do not lose each other's.
uint ram_read_px(uint addr, uint bpp) {
    return bpp == 4u ? ram_read32(addr) : bpp == 2u ? ram_read16(addr) : ram_read8(addr);
}
void ram_write_px(uint addr, uint v, uint bpp) {
    if (bpp == 4u) { ram_write32(addr, v); return; }
    uint a = addr & ram_mask(), sh = (a & 3u) * 8u;
    uint m = (bpp == 2u ? 0xFFFFu : 0xFFu) << sh;
    atomicAnd(ram.d[a >> 2], ~m);
    atomicOr(ram.d[a >> 2], (v << sh) & m);
}

// The queued operation: kind, then { source, destination, source pitch,
// destination pitch }, { width (pixels, or bytes for a copy), height,
// bytes per pixel, operation | format << 8 }, { beta, serial, 0, 0 }.
CONST uint OP2D_NONE = 0u, OP2D_BLIT = 1u, OP2D_COPY = 2u, OP2D_COPY_STRIDED = 3u;
shared uint s_op2d;
shared uvec4 s_op2d_a, s_op2d_b, s_op2d_c;
shared uint s_op2d_limit;   // last destination byte written (a tile's limit)

// One blit pixel.  SRCCOPY copies; BLEND_AND is source × beta +
// destination × (1 − beta) with the 8-bit beta, SRCCOPY_PREMULT source ×
// beta4 and BLEND_AND_PREMULT source × beta4 + destination × (1 − beta4's
// alpha), beta4 per channel (ARGB): (s·b + d·(255 − b) + 127) / 255 on
// 8-bit channels, at most 255 (golden Image_blit ImgBlt_BLENDAND_*,
// Op_SRCCOPYPRE, Op_BLENDANDPRE, PremultBeta4Channels match all pixels;
// the source's alpha does not scale them; the 16-bit formats' destination
// weight with unequal beta4 channels is untested).
// The 16-bit formats work on their 5 / 6-bit fields and dither the
// fraction, see blit_field().  The X8R8G8B8 formats write alpha 0 (Z8) or
// 255 (O8: X8R8G8B8_X8R8G8B8) (ImgBlt_*_ZRGB / _XRGB), X1R5G5B5 bit 15 0
// (Z1) or 1 (X1) (Op_SRCCOPY).  (The 32-bit alpha byte with the PREMULT
// operations and the beta4 channel weighting the destination are untested:
// the pages use 0x80808080.)
uint blit_mix8(uint s, uint d, uint b, uint db) { return min((s * b + d * (255u - db) + 127u) / 255u, 255u); }

// A 16-bit field of `bits` (5, or 6 for R5G6B5's green) blended in its own
// precision, rounded to eighths (quarters for 6 bits) and the fraction
// dithered with the 3D surface dither's table read one row down, three
// rows down for 1 and 5 eighths (fitted, not derived: Op_BLENDAND,
// Op_SRCCOPYPRE and Op_BLENDANDPRE Z1R5G5B5, X1R5G5B5 and R5G6B5 match all
// pixels with rows y + 1 or y + 3, Blend_16bit_Dither_R5G6B5 and
// _X1R5G5B5 only with this rule, at x of the 16-bit pixels).
uint blit_field(uint s, uint d, uint b, uint db, uint bits, uint set, uint x, uint y) {
    uint steps = bits == 5u ? 8u : 4u;
    uint t = ((s * b + d * (255u - db)) * steps + 127u) / 255u;
    uint n = (t % steps) * (8u / steps);
    uint inc = nv_dither_inc(set, n, x, y + ((n & 3u) == 1u ? 3u : 1u)) ? 1u : 0u;
    return min(t / steps + inc, (1u << bits) - 1u);
}

uint blit_pixel(uint s, uint daddr, uint op, uint fmt, uint bpp, uint beta, uint x, uint y) {
    uint v = s;
    bool pre = op == 4u || op == 5u;
    if (op == 2u || pre) {
        uint d = op == 4u ? 0u : ram_read_px(daddr, bpp);
        uint bb = pre ? beta : beta * 0x01010101u;
        uint db = pre ? beta >> 24 : beta;   // the destination's weight: 1 - beta4's alpha
        if (bpp == 4u) {
            v = pre ? 0u : d & 0xFF000000u;
            for (uint c = 0u; c < (pre ? 32u : 24u); c += 8u)
                v |= blit_mix8((s >> c) & 0xFFu, (d >> c) & 0xFFu, (bb >> c) & 0xFFu, db) << c;
        } else if (bpp == 2u) {
            uint gb = fmt == 4u ? 6u : 5u, rs = gb + 5u;
            v = blit_field(s & 31u, d & 31u, bb & 0xFFu, db, 5u, 0u, x, y)
              | blit_field((s >> 5) & ((1u << gb) - 1u), (d >> 5) & ((1u << gb) - 1u), (bb >> 8) & 0xFFu, db, gb, 1u, x, y) << 5
              | blit_field((s >> rs) & 31u, (d >> rs) & 31u, (bb >> 16) & 0xFFu, db, 5u, 0u, x, y) << rs;
        }
    }
    if (fmt == 2u) v &= 0x7FFFu;
    if (fmt == 3u) v |= 0x8000u;
    if (fmt == 6u) v &= 0x00FFFFFFu;
    if (fmt == 7u) v |= 0xFF000000u;
    return v;
}

void two_d_run(uint lane) { PROF_ZONE(PC_2D);
    uint kind = s_op2d;
    if (kind == OP2D_NONE) return;
    uvec4 a = s_op2d_a, b = s_op2d_b, c = s_op2d_c;
    uint w = b.x, h = b.y, bpp = b.z, op = b.w & 0xFFu, fmt = b.w >> 8;
    uint n = w * h + c.z;   // (c.z: pixels of a cut last row, see image_blit())
    // Overlapping source and destination: one invocation, in the order that
    // reads every source pixel before it is overwritten (as memmove).
    bool serial = c.y != 0u;
    if (serial && lane != 0u) return;
#ifdef NV2A_CPP
    // (C++: plain copies and SRCCOPY blits a row at a time, Parser::cpp_copy_rows.)
    if (!serial && s_op2d_limit == 0xFFFFFFFFu && (kind == OP2D_COPY || (kind == OP2D_BLIT && op == 3u)) &&
        cpp_copy_rows(a.x, a.y, a.z, a.w, w, h, c.z, bpp, fmt == 2u ? 0x7FFFu : fmt == 6u ? 0x00FFFFFFu : 0xFFFFFFFFu,
                      fmt == 3u ? 0x8000u : fmt == 7u ? 0xFF000000u : 0u))
        return;
#endif
    bool back = serial && a.y > a.x;
    uint step = serial ? 1u : PARSE_LANES;
    [[dont_unroll]] for (uint k = serial ? 0u : lane; k < n; k += step) {
        uint i = back ? n - 1u - k : k;
        uint x = i % w, y = i / w;
        // (OP2D_COPY_STRIDED: bytes, `op` the source's and `fmt` the destination's distance between them.)
        bool strided = kind == OP2D_COPY_STRIDED;
        uint sa = a.x + y * a.z + x * (strided ? op : bpp), da = a.y + y * a.w + x * (strided ? fmt : bpp);
        if (da + bpp - 1u > s_op2d_limit) continue;
        uint s = ram_read_px(sa, bpp);
        ram_write_px(da, kind == OP2D_BLIT ? blit_pixel(s, da, op, fmt, bpp, c.x, (c.w & 0xFFFFu) + x, (c.w >> 16) + y) : s, bpp);
    }
}

// Queue an operation over w × h units of bpp bytes (invocation 0).
// `tail`: pixels of row h after the h whole rows.
// `org`: the destination's first pixel (x | y << 16, for the dither).
void queue_op2d(uint kind, uint src, uint dst, uint sp, uint dp, uint w, uint h, uint tail, uint bpp,
                uint opfmt, uint beta, uint org) {
    if (w == 0u || (h == 0u && tail == 0u)) return;
    uint rows = h + (tail != 0u ? 1u : 0u);
    uint slo = src, shi = src + (rows - 1u) * sp + w * bpp;
    uint dlo = dst, dhi = dst + (rows - 1u) * dp + w * bpp;
    s_op2d = kind;
    s_op2d_a = uvec4(src, dst, sp, dp);
    s_op2d_b = uvec4(w, h, bpp, opfmt);
    s_op2d_c = uvec4(beta, (slo < dhi && dlo < shi) ? 1u : 0u, tail, org);
    g_work += (w * h + tail + PARSE_LANES - 1u) / PARSE_LANES + 1u;
    g_copies_pending = true;
    mark_dirty(dlo & ram_mask(), dhi - dlo);
}

// A memory to memory format copy with strides: `w` bytes per line, byte x of
// line y from src + y * sp + x * sin to dst + y * dp + x * sout (the bytes
// between stay as they were).
void queue_copy_strided(uint src, uint dst, uint sp, uint dp, uint w, uint h, uint sin_, uint sout) {
    if (w == 0u || h == 0u) return;
    uint slo = src, shi = src + (h - 1u) * sp + (w - 1u) * sin_ + 1u;
    uint dlo = dst, dhi = dst + (h - 1u) * dp + (w - 1u) * sout + 1u;
    s_op2d = OP2D_COPY_STRIDED;
    s_op2d_a = uvec4(src, dst, sp, dp);
    s_op2d_b = uvec4(w, h, 1u, sin_ | (sout << 8));
    s_op2d_c = uvec4(0u, (slo < dhi && dlo < shi) ? 1u : 0u, 0u, 0u);
    g_work += (w * h + PARSE_LANES - 1u) / PARSE_LANES + 1u;
    g_copies_pending = true;
    mark_dirty(dlo & ram_mask(), dhi - dlo);
}

// Image blit SIZE: the rectangle from POINT_IN on the source surface to
// POINT_OUT on the destination, within the clip rectangle when one is
// bound (golden ImgBlt_Clip_*: [x, x + w) × [y, y + h); size 0 draws
// nothing).
void image_blit(uint size) {
    uint fmt = s2d(S2D_FORMAT), bpp = s2d_bpp(fmt);
    uint pitch = s2d(S2D_PITCH), sp = NV_GET(pitch, NV062_SET_PITCH_SOURCE), dp = NV_GET(pitch, NV062_SET_PITCH_DESTIN);
    uint pin = s2d(BLT_IN), pout = s2d(BLT_OUT);
    int sx = int(NV_GET(pin, NV09F_CONTROL_POINT_IN_X)), sy = int(NV_GET(pin, NV09F_CONTROL_POINT_IN_Y));
    int dx0 = int(NV_GET(pout, NV09F_CONTROL_POINT_OUT_X)), dy0 = int(NV_GET(pout, NV09F_CONTROL_POINT_OUT_Y));
    int dx1 = dx0 + int(NV_GET(size, NV09F_SIZE_WIDTH)), dy1 = dy0 + int(NV_GET(size, NV09F_SIZE_HEIGHT));
    if (object_is(s2d(BLT_CLIP), NV01_CONTEXT_CLIP_RECTANGLE)) {
        uint cp = s2d(CLIP_POINT), cs = s2d(CLIP_SIZE);
        int cx = int(NV_GET(cp, NV019_SET_POINT_X)), cy = int(NV_GET(cp, NV019_SET_POINT_Y));
        int nx0 = max(dx0, cx), ny0 = max(dy0, cy);
        sx += nx0 - dx0; sy += ny0 - dy0;
        dx0 = nx0; dy0 = ny0;
        dx1 = min(dx1, cx + int(NV_GET(cs, NV019_SET_SIZE_WIDTH)));
        dy1 = min(dy1, cy + int(NV_GET(cs, NV019_SET_SIZE_HEIGHT)));
    }
    if (dx1 <= dx0 || dy1 <= dy0) return;
    uint op = s2d(BLT_OP);
    if (op < 2u || op > 5u) { gpu.data[CTL_ERROR] += 1u; return; }   // (no SRCCOPY_AND / ROP_AND)
    uint beta = s2d(BETA1);
    beta = op >= 4u ? s2d(BETA4) : NV_TEST(beta, NV012_SET_BETA_NEGATIVE) ? 0u : NV_GET(beta, NV012_SET_BETA_VALUE);
    uint src = (dma_handle_base(s2d(S2D_SRC_DMA)) + s2d(S2D_OFF_SRC)) + uint(sy) * sp + uint(sx) * bpp;
    uint dst = ((dma_handle_base(s2d(S2D_DST_DMA)) + s2d(S2D_OFF_DST)) + uint(dy0) * dp + uint(dx0) * bpp) & ram_mask();
    uint w = uint(dx1 - dx0), h = uint(dy1 - dy0), tail = 0u;
    // A destination that starts in a tile (NV_PFB_TILE) and runs past its
    // end writes nothing beyond the tile's limit (Image_blit
    // BlitBeyondWidth: the guard after the tile keeps 0xCCCCCCCC; rows
    // wider than the pitch overlap).
    uint len = (h - 1u) * dp + w * bpp;
    s_op2d_limit = 0xFFFFFFFFu;
    for (uint t = 0u; t < 8u; t++) {
        uint tb = gpu.data[CTL_PFB_TILES + t * 2u], tl = gpu.data[CTL_PFB_TILES + t * 2u + 1u];
        if ((tb & 1u) != 0u && dst >= (tb & ~0x3FFFu) && dst <= tl && dst + len > tl + 1u) { s_op2d_limit = tl; break; }
    }
    queue_op2d(OP2D_BLIT, src & ram_mask(), dst, sp, dp, w, h, tail, bpp, op | (fmt << 8), beta, uint(dx0) | (uint(dy0) << 16));
}

// Memory to memory format BUFFER_NOTIFY: LINE_COUNT lines of
// LINE_LENGTH_IN bytes, then the notifier: the PTIMER time at +0x10 / +0x14,
// the error at +0x18 and the status at +0x1C (0 = completed; pbkit's gpu_m2m
// polls the status).  FORMAT: the input stride in bits 7:0 and the output
// stride in bits 15:8, each in bytes between the copied bytes; 0x0101 is a
// plain copy.
void m2m_copy(uint subch) {
    uint fmt = s2d(M2M_FORMAT), sin_ = NV_GET(fmt, NV039_FORMAT_IN), sout = NV_GET(fmt, NV039_FORMAT_OUT);
    if (sin_ == 0u || sout == 0u || (fmt >> 16) != 0u) { gpu.data[CTL_ERROR] += 1u; }
    else {
        uint src = (dma_handle_base(s2d(M2M_IN_DMA)) + s2d(M2M_OFF_IN)) & ram_mask();
        uint dst = (dma_handle_base(s2d(M2M_OUT_DMA)) + s2d(M2M_OFF_OUT)) & ram_mask();
        uint len = s2d(M2M_LEN), count = s2d(M2M_COUNT);
        uint sp = s2d(M2M_PITCH_IN), dp = s2d(M2M_PITCH_OUT);
        if (fmt == 0x101u) {
            // Whole dwords when everything is aligned.
            bool words = ((src | dst | sp | dp | len) & 3u) == 0u;
            s_op2d_limit = 0xFFFFFFFFu;
            queue_op2d(OP2D_COPY, src, dst, sp, dp, words ? len / 4u : len, count, 0u, words ? 4u : 1u, 0u, 0u, 0u);
        } else {
            s_op2d_limit = 0xFFFFFFFFu;
            queue_copy_strided(src, dst, sp, dp, len, count, sin_, sout);
        }
    }
    uint handle = gpu.data[CTL_NOTIFIER + subch];
    if (handle != 0u) {
        uint entry = (dma_handle_base(handle) + 16u) & ram_mask();
        fence_write_time(entry);
        fence_write32(entry + 8u, 0u);
        fence_write32(entry + 12u, 0u);   // status 0 = completed
        mark_dirty(entry, 16u);
        pb_ram_written();
    }
}

// A colour in the solid line's COLOR_FORMAT (1 X16R5G6B5, 2 X17R5G5B5,
// 3 X8R8G8B8) as A8R8G8B8: 5 / 6-bit channels by bit replication, alpha
// 255 (golden 2D_Lines: 0x3E0 / 0x7E0 draw 0, 255, 0; 0x0000FF00 has
// alpha 255).
uint line_color_argb() {
    uint c = s2d(LIN_COLOR), f = s2d(LIN_FORMAT);
    if (f == 1u) return 0xFF000000u | (expand5((c >> 11) & 31u) << 16) | (expand6((c >> 5) & 63u) << 8) | expand5(c & 31u);
    if (f == 2u) return 0xFF000000u | (expand5((c >> 10) & 31u) << 16) | (expand5((c >> 5) & 31u) << 8) | expand5(c & 31u);
    return 0xFF000000u | (c & 0x00FFFFFFu);
}
// A8R8G8B8 in a surfaces 2D colour format: the 16-bit ones truncate the
// 8-bit channels (hardware, 2D_Blend_Formats Blend_16bit_Line_Pack:
// 0x00879F87 stores R5G6B5 84F0 and X1R5G5B5 C270, X bit 1; Xermu's
// readback of that page is still 0000, so this code is not checked by it).
uint pack_s2d(uint argb, uint fmt) {
    if (fmt == 4u) return ((argb >> 8) & 0xF800u) | ((argb >> 5) & 0x07E0u) | ((argb >> 3) & 0x001Fu);
    if (fmt == 2u || fmt == 3u) return (fmt == 3u ? 0x8000u : 0u) | ((argb >> 9) & 0x7C00u) | ((argb >> 6) & 0x03E0u) | ((argb >> 3) & 0x001Fu);
    if (fmt == 1u) return argb & 0xFFu;
    if (fmt == 6u) return argb & 0x00FFFFFFu;
    return argb;
}

// One solid line, start to end, the end pixel excluded: along the major
// axis, the minor coordinate rounded from the exact slope (golden 2D_Lines:
// 0,0 - 639,479 and back, vertical lines, one-pixel lines, a zero-length
// line drawing nothing all match).  Within the clip rectangle when one is
// bound; SRCCOPY only.
void solid_line(int x0, int y0, int x1, int y1) {
    int dx = x1 - x0, dy = y1 - y0;
    int adx = abs(dx), ady = abs(dy), n = max(adx, ady);
    if (n == 0) return;
    uint fmt = s2d(S2D_FORMAT), bpp = s2d_bpp(fmt), dp = NV_GET(s2d(S2D_PITCH), NV062_SET_PITCH_DESTIN);
    uint base = dma_handle_base(s2d(S2D_DST_DMA)) + s2d(S2D_OFF_DST);
    uint v = pack_s2d(line_color_argb(), fmt);
    bool clip = object_is(s2d(LIN_CLIP), NV01_CONTEXT_CLIP_RECTANGLE);
    uint cp = s2d(CLIP_POINT), cs = s2d(CLIP_SIZE);
    int cx0 = int(NV_GET(cp, NV019_SET_POINT_X)), cy0 = int(NV_GET(cp, NV019_SET_POINT_Y));
    int cx1 = cx0 + int(NV_GET(cs, NV019_SET_SIZE_WIDTH)), cy1 = cy0 + int(NV_GET(cs, NV019_SET_SIZE_HEIGHT));
    bool xmajor = adx >= ady;
    int sx = dx < 0 ? -1 : 1, sy = dy < 0 ? -1 : 1;
    uint lo = 0xFFFFFFFFu, hi = 0u;
    g_work += uint(n);
    [[dont_unroll]] for (int k = 0; k < n; k++) {
        int m = (2 * k * (xmajor ? ady : adx) + n) / (2 * n);
        int x = xmajor ? x0 + sx * k : x0 + sx * m;
        int y = xmajor ? y0 + sy * m : y0 + sy * k;
        if (x < 0 || y < 0) continue;
        if (clip && (x < cx0 || x >= cx1 || y < cy0 || y >= cy1)) continue;
        uint a = (base + uint(y) * dp + uint(x) * bpp) & ram_mask();
        ram_write_px(a, v, bpp);
        lo = min(lo, a); hi = max(hi, a + bpp);
    }
    if (hi > lo) mark_dirty(lo, hi - lo);
    pb_ram_written();
}

// A method of a 2D class (from process_method_tail()).
void two_d_method(uint subch, uint cls, uint method, uint d) { PROF_ZONE(PC_2D);
    if (cls == NV04_CONTEXT_SURFACES_2D || cls == NV10_CONTEXT_SURFACES_2D) {
        if (method == NV062_SET_CONTEXT_DMA_IMAGE_SOURCE) s2d_set(S2D_SRC_DMA, d);
        else if (method == NV062_SET_CONTEXT_DMA_IMAGE_DESTIN) s2d_set(S2D_DST_DMA, d);
        else if (method == NV062_SET_COLOR_FORMAT) s2d_set(S2D_FORMAT, NV_GET(d, NV062_SET_COLOR_FORMAT_VALUE));
        else if (method == NV062_SET_PITCH) s2d_set(S2D_PITCH, d);
        else if (method == NV062_SET_OFFSET_SOURCE) s2d_set(S2D_OFF_SRC, d);
        else if (method == NV062_SET_OFFSET_DESTIN) s2d_set(S2D_OFF_DST, d);
    } else if (cls == NV15_IMAGE_BLIT) {
        if (method == NV09F_SET_CONTEXT_CLIP_RECTANGLE) s2d_set(BLT_CLIP, d);
        else if (method == NV09F_SET_CONTEXT_BETA1) s2d_set(BLT_BETA, d);
        else if (method == NV09F_SET_OPERATION) s2d_set(BLT_OP, d);
        else if (method == NV09F_CONTROL_POINT_IN) s2d_set(BLT_IN, d);
        else if (method == NV09F_CONTROL_POINT_OUT) s2d_set(BLT_OUT, d);
        else if (method == NV09F_SIZE) image_blit(d);
    } else if (cls == NV01_CONTEXT_CLIP_RECTANGLE) {
        if (method == NV019_SET_POINT) s2d_set(CLIP_POINT, d);
        else if (method == NV019_SET_SIZE) s2d_set(CLIP_SIZE, d);
    } else if (cls == NV01_CONTEXT_BETA) {
        if (method == NV012_SET_BETA) s2d_set(BETA1, d);
    } else if (cls == NV04_CONTEXT_BETA) {
        if (method == NV072_SET_BETA_FACTOR) s2d_set(BETA4, d);
    } else if (cls == NV04_RENDER_SOLID_LIN) {
        if (method == NV05C_SET_CONTEXT_CLIP_RECTANGLE) s2d_set(LIN_CLIP, d);
        else if (method == NV05C_SET_OPERATION) s2d_set(LIN_OP, d);
        else if (method == NV05C_SET_COLOR_FORMAT) s2d_set(LIN_FORMAT, d);
        else if (method == NV05C_COLOR) s2d_set(LIN_COLOR, d);
        else if (method >= NV05C_LIN && method < NV05C_LIN32) {        // LIN[16]: start, end (16-bit x, y)
            if ((method & 4u) == 0u) s2d_set(LIN_START, d);
            else {
                uint s = s2d(LIN_START);
                solid_line(int(s << 16) >> 16, int(s) >> 16, int(d << 16) >> 16, int(d) >> 16);
            }
        } else if (method >= NV05C_LIN32 && method < NV05C_LIN32_END) {      // LIN32[16]: x0, y0, x1, y1
            uint f = (method >> 2) & 3u;
            if (f == 0u) s2d_set(LIN32_X0, d);
            else if (f == 1u) s2d_set(LIN32_Y0, d);
            else if (f == 2u) s2d_set(LIN32_X1, d);
            else solid_line(int(s2d(LIN32_X0)), int(s2d(LIN32_Y0)), int(s2d(LIN32_X1)), int(d));
        }
    } else if (cls == NV03_MEMORY_TO_MEMORY_FORMAT) {
        if (method == NV039_SET_CONTEXT_DMA_BUFFER_IN) s2d_set(M2M_IN_DMA, d);
        else if (method == NV039_SET_CONTEXT_DMA_BUFFER_OUT) s2d_set(M2M_OUT_DMA, d);
        else if (method == NV039_OFFSET_IN) s2d_set(M2M_OFF_IN, d);
        else if (method == NV039_OFFSET_OUT) s2d_set(M2M_OFF_OUT, d);
        else if (method == NV039_PITCH_IN) s2d_set(M2M_PITCH_IN, d);
        else if (method == NV039_PITCH_OUT) s2d_set(M2M_PITCH_OUT, d);
        else if (method == NV039_LINE_LENGTH_IN) s2d_set(M2M_LEN, d);
        else if (method == NV039_LINE_COUNT) s2d_set(M2M_COUNT, d);
        else if (method == NV039_FORMAT) s2d_set(M2M_FORMAT, d);
        else if (method == NV039_BUFFER_NOTIFY) m2m_copy(subch);
    }
}

// All invocations: the queued copies.
void cooperative_copies(uint lane) { PROF_ZONE(PC_SNAPSHOT);
    uint n = s_copy4_n;
    for (uint k = 0u; k < n; k++) {
        uvec4 q = s_copy4[k];
#ifdef NV2A_CPP
        cpp_copy4(q.x, q.y, q.z);   // (the loop below as two block copies)
#else
        [[dont_unroll]] for (uint i = lane; i < q.z; i += PARSE_LANES) gpu4.data4[q.x + i] = s_reg4(q.y + i);
#endif
    }
    two_d_run(lane);
}

// The texture format sets and layout (a texture's RAM extent, the draws'
// texture records).
#include "nv2a_texlayout.glsl"

// ===================== GPU time (XERMU_GPU_MODEL=cost) ======================

// The modelled GPU clock (CTL_PTIMER_LO / HI, PTIMER nanoseconds; the
// renderer starts each run at the later of its input's PTIMER and the last
// run's end) advanced by `ns`: reports and notifiers write it.
void cost_add(uint ns) {
    uint lo = gpu.data[CTL_PTIMER_LO] + ns;
    if (lo < ns) gpu.data[CTL_PTIMER_HI] += 1u;
    gpu.data[CTL_PTIMER_LO] = lo;
}

// Whether `addr` lies in an enabled NV_PFB_TILE region.
bool cost_tiled(uint addr) {
    for (uint t = 0u; t < 8u; t++) {
        uint tb = gpu.data[CTL_PFB_TILES + t * 2u], tl = gpu.data[CTL_PFB_TILES + t * 2u + 1u];
        if ((tb & 1u) != 0u && addr >= (tb & ~0x3FFFu) && addr <= tl) return true;
    }
    return false;
}

// A draw's modelled time (nv2a_cost.glsl nv_cost_draw_ns): its stream
// vertices, and its pixels at the cost of the colour format, tiling,
// blending and the texture stages the shader samples.  The pixels: the
// surface clip's estimate, or (GPU_COST_COUNTS) those the fragment shader
// counts into the draw's extension record (the next draw slot's), which
// the renderer prices once the batch's GPU work is done (the lag model's
// commit adds them to the run's times: Nv2aLagModelT::resolve).
void cost_draw(uint prim, uint stream_count, uint list_count) {
    uint fmt = pg_read(NV097_SET_SURFACE_FORMAT);
    uint stages = pg_read(NV097_SET_SHADER_STAGE_PROGRAM), units = 0u;
    for (uint t = 0u; t < NV097_TEXTURE_STAGES; t++)
        if (((stages >> (t * 5u)) & 0x1Fu) != 0u) units++;
    uint rop = nv_cost_rop_q10(surface_color_bpp(NV_GET(fmt, NV097_SET_SURFACE_FORMAT_COLOR)) <= 2u,
                               cost_tiled(color_surface_addr()), pg_read(NV097_SET_BLEND_ENABLE) != 0u);
    uint tex = nv_cost_tex_q10(units), pixels = 0u;
    if (gpu.data[CTL_GPU_COST] == GPU_COST_COUNTS) {
        s_reg[REC_EXT_SLOT + EXT_COST_TEX] = tex;   // (the open record's: emit_draw() copies it)
        s_reg[REC_EXT_SLOT + EXT_COST_ROP] = rop;
        s_reg[REC_EXT_SLOT + EXT_COST_KILLED] = 0u;
        s_reg[REC_EXT_SLOT + EXT_COST_PASSED] = 0u;
    } else {
        uvec4 r = surface_rect(fmt);
        uint area = r.z > r.x && r.w > r.y ? (r.z - r.x) * (r.w - r.y) : 0u;
        pixels = nv_cost_draw_pixels(area, prim >= NV097_SET_BEGIN_END_OP_TRIANGLES ? list_count / 3u : 0u);
    }
    cost_add(nv_cost_ns(stream_count, NV_COST_VERTEX_Q10) + nv_cost_ns(pixels, rop + tex));
}

// The batch's draw counts per raster mode (CTL_DRAW_COUNT_MODE), and its
// mode (set by its first draw).
void draw_counts_clear() {
    for (uint m = 0u; m < 3u; m++) gpu.data[CTL_DRAW_COUNT_MODE + m] = 0u;
    gpu.data[CTL_RASTER_MODE] = MSAA_OFF;
}

void emit_draw(uint kind, uint first, uint stream_count, bool loop_part) { PROF_ZONE(PC_SNAPSHOT); PROF_COUNT(draws++);
    uint prim = loop_part ? NV097_SET_BEGIN_END_OP_LINE_STRIP : pg_read(NV097_SET_BEGIN_END);
    uint list_count = list_vertex_count(prim, stream_count);
    if (list_count == 0u) return;
    if (gpu.data[CTL_GPU_COST] != 0u) cost_draw(prim, stream_count, list_count);
    uint draw_idx = gpu.data[CTL_DRAW_COUNT];
    if (draw_idx >= MAX_DRAWS) { gpu.data[CTL_ERROR] += 1u; return; }
    g_work += 128u;
    gpu.data[CTL_DRAW_COUNT] = draw_idx + 1u;
    gpu.data[CTL_STAT_DRAWS] += 1u;
    if (!batch_has_draws) {
        g_samples_known = false;
        gpu.data[CTL_RASTER_MODE] = msaa_raster_mode(pg_read(NV097_SET_SURFACE_FORMAT), prim, pg_read(NV097_SET_FRONT_POLYGON_MODE),
                                                     gpu.data[CTL_MSAA_MODES]);
        uint fmt = pg_read(NV097_SET_SURFACE_FORMAT);
        uvec4 r = surface_rect(fmt);
        uint pitch = pg_read(NV097_SET_SURFACE_PITCH);
        uint c = color_surface_addr(), z = zeta_surface_addr();
        batch_color_range = uvec2(c, c + surface_bytes(fmt, r, NV_GET(pitch, NV097_SET_SURFACE_PITCH_COLOR), 4u));
        batch_zeta_range = uvec2(z, z + surface_bytes(fmt, r, NV_GET(pitch, NV097_SET_SURFACE_PITCH_ZETA), 4u));
    }
    batch_has_draws = true;
    gpu.data[CTL_DRAW_COUNT_MODE + gpu.data[CTL_RASTER_MODE]] = draw_idx + 1u;

    uint cmd = DRAW_CMD_DW + draw_idx * 4u;
    gpu.data[cmd + 0u] = list_count;
    gpu.data[cmd + 1u] = 1u;
    gpu.data[cmd + 2u] = 0u;
    gpu.data[cmd + 3u] = draw_idx;

    // The draw's records are the open record (the register file's first
    // REC_SLOTS slots: the registers the records hold, where the methods
    // stored them) with the draw's own fields filled in, copied as it is.
    s_reg[REC_EXT_SLOT + EXT_VSTATE] = snapshot_vstate();
    s_reg[REC_EXT_SLOT + EXT_VPROG]  = carry_program() ? snapshot_vprog() : 0u;
    s_reg[REC_EXT_SLOT + EXT_VREADS] = carry_program() ? program_io(min(pg_read(NV097_SET_TRANSFORM_PROGRAM_START), 135u)) >> 16 : fixed_reads();
    s_reg[DS_STREAM_COUNT] = stream_count;
    s_reg[DS_PRIMITIVE]    = prim;
    s_reg[DS_DRAW_KIND]    = kind;
    s_reg[DS_FIRST]        = first;
    s_reg[DS_IMM_ATTR_MASK] = kind == 3u ? gpu.data[CTL_IMM_ATTR_MASK] : 0u;   // KIND_IMMEDIATE
    bool indexed = kind == 1u;                                                // KIND_INDEXED
    // Indexed: the index range it reads (the pending state's, which the
    // next append overwrites), for the RAM page watch
    // (Nv2aTexCache::watch_sources).
    s_reg[REC_EXT_SLOT + EXT_INDEX_MIN] = indexed ? gpu.data[CTL_PENDING_MIN_INDEX] : 0u;
    s_reg[REC_EXT_SLOT + EXT_INDEX_MAX] = indexed ? gpu.data[CTL_PENDING_MAX_INDEX] : 0u;
    uint zk = zeta_kind(pg_read(NV097_SET_SURFACE_FORMAT));
    s_reg[REC_EXT_SLOT + EXT_ZETA_KIND]      = zk;
    s_reg[REC_EXT_SLOT + EXT_TWO_SIDE_LIGHT] = (pg_read(NV097_SET_TWO_SIDE_LIGHT_EN) != 0u ? 1u : 0u) |
                                               (pg_read(NV097_SET_ZPASS_PIXEL_COUNT_ENABLE) != 0u ? 2u : 0u);
    if (pg_read(NV097_SET_ZPASS_PIXEL_COUNT_ENABLE) != 0u) {
        batch_counts_zpass = true;
#ifdef NV2A_CPP
        if (cpp_zq) {   // (the report list: the draw counts in its own record)
            s_reg[REC_EXT_SLOT + EXT_TWO_SIDE_LIGHT] |= 4u;
            s_reg[REC_EXT_SLOT + EXT_ZPASS_SEQ] = cpp_zpass_draw();
            s_reg[REC_EXT_SLOT + EXT_ZPASS_PASSED] = 0u;
        }
#else
        s_reg[REC_EXT_SLOT + EXT_TWO_SIDE_LIGHT] |= 4u;
        s_reg[REC_EXT_SLOT + EXT_ZPASS_PASSED] = 0u;
        gpu.data[CTL_ZQ_COUNT] |= ZQ_DUE;
#endif
    }
    copy4(DRAW_STATE_DW + draw_idx * DRAW_STATE_DWORDS, 0u, DRAW_STATE_DWORDS / 4u);
    copy4(DRAW_EXT_DW + draw_idx * DRAW_EXT_DWORDS, REC_EXT_SLOT, DRAW_EXT_DWORDS / 4u);
    // The texture records of the stages the fragment shader samples (shader
    // stage mode not NONE): the layout of each stage's texture.
#ifdef NV2A_CPP
    // (C++: the previous draw's, while no register of the open record changed.)
    bool reuse = cpp_reuse_texture_records(draw_idx);
#else
    const bool reuse = false;
#endif
    if (!reuse && (gpu.data[CTL_OPT_OFF] & 1u) == 0u) {
        uint stages = pg_read(NV097_SET_SHADER_STAGE_PROGRAM);
        for (uint t = 0u; t < NV097_TEXTURE_STAGES; t++) {
            if (((stages >> (t * 5u)) & 0x1Fu) == 0u) continue;
            NvTexRec r = nv_texrec(nv_tex_setup(pg_slot(TEX_SLOT(NV097_SET_TEXTURE_FORMAT, t)), pg_slot(TEX_SLOT(NV097_SET_TEXTURE_OFFSET, t)),
                                                pg_slot(TEX_SLOT(NV097_SET_TEXTURE_CONTROL1, t)), pg_slot(TEX_SLOT(NV097_SET_TEXTURE_PALETTE, t)),
                                                pg_slot(TEX_SLOT(NV097_SET_TEXTURE_IMAGE_RECT, t))));
            uint dst = TEXREC_DW + (draw_idx * 4u + t) * TEXREC_DWORDS;
            uint n = TEXREC_LEVEL + ((r.w[0] >> 8) & 0xFu);
            for (uint i = 0u; i < n; i++) gpu.data[dst + i] = r.w[i];
        }
    }
    carry_note_draw(draw_idx, stream_count);
    attr_carry_note_draw(draw_idx, kind, stream_count);
    if (zk != 0u && (pg_read(NV097_SET_DEPTH_TEST_ENABLE) != 0u ||
                     pg_read(NV097_SET_STENCIL_TEST_ENABLE) != 0u) && !batch_uses_zeta) {
        batch_uses_zeta = true;
        g_samples_known = false;
    }
}

// The vertices of one BEGIN/END accumulate into a pending draw: contiguous
// DRAW_ARRAYS ranges, or indices / inline vertex dwords, which are copied
// into the vertex scratch (D3D splits long primitives over several method
// commands; a strip or list must not break where a command ends).
CONST uint KIND_NONE = 0xFFFFFFFFu, KIND_ARRAYS = 0u, KIND_INDEXED = 1u, KIND_INLINE = 2u,
           KIND_IMMEDIATE = 3u;

void flush_pending() {
    uint kind = gpu.data[CTL_PENDING_KIND];
    if (kind == KIND_NONE) return;
    uint first = gpu.data[CTL_PENDING_FIRST];
    uint count = gpu.data[CTL_PENDING_COUNT];
    uint stream = count;
    if (kind == KIND_INLINE) {
        // Inline vertices: packed enabled attributes, in attribute order.
        uint stride = 0u;
        for (uint i = 0u; i < 16u; i++) {
            uint fmt = pg_read_n(NV097_SET_VERTEX_DATA_ARRAY_FORMAT, i);
            uint type = fmt & 0xFu, comps = (fmt >> 4) & 0xFu;
            if (comps == 0u) continue;
            uint bytes = (type == 0u || type == 4u) ? 4u          // UB: 4 bytes
                       : (type == 1u || type == 5u) ? comps * 2u  // shorts
                       : (type == 6u) ? 4u : comps * 4u;          // CMP / float
            stride += (bytes + 3u) / 4u;
        }
        stream = stride != 0u ? count / stride : 0u;
    }
    // A line loop drawn in parts (immediate_vertex_now()): each part is a
    // line strip; the last one (no carry pending) ends at the loop's first
    // vertex, record 0.
    bool loop_part = kind == KIND_IMMEDIATE && gpu.data[CTL_IMM_LOOP] != 0u;
    if (loop_part && gpu.data[CTL_IMM_CARRY] == 0u) {
        uint n = gpu.data[CTL_IMM_COUNT];
        for (uint w = 0u; w < 64u; w++) gpu.data[IMMEDIATE_DW + n * 64u + w] = gpu.data[IMMEDIATE_DW + w];
        gpu.data[CTL_IMM_COUNT] = n + 1u;
        stream += 1u;
        gpu.data[CTL_IMM_LOOP] = 0u;
    }
    emit_draw(kind, first, stream, loop_part);
    gpu.data[CTL_PENDING_KIND]  = KIND_NONE;
    gpu.data[CTL_PENDING_COUNT] = 0u;
}

// Draw emission is requested by the methods and done in one place,
// draw_requests() after each method: emit_draw() is large, and the driver
// inlines every call site.
bool g_flush_req = false;   // flush the pending draw
bool g_imm_req = false;     // an immediate-mode vertex is complete
uint g_start_kind = 0xFFFFFFFFu, g_start_first = 0u, g_start_count = 0u;

// Start a new pending draw (after flushing the current one).
void start_pending(uint kind, uint first, uint count) {
    g_start_kind = kind; g_start_first = first; g_start_count = count;
}

// Append `n` (1 or 2) dwords to the vertex scratch as part of a pending
// indexed / inline draw.
void scratch_append(uint kind, uint a, uint b, uint n) {
    uint pos = gpu.data[CTL_SCRATCH_COUNT];
    if (pos + n > MAX_SCRATCH) { gpu.data[CTL_ERROR] += 1u; return; }
    gpu.data[SCRATCH_DW + pos] = a;
    if (n > 1u) gpu.data[SCRATCH_DW + pos + 1u] = b;
    gpu.data[CTL_SCRATCH_COUNT] = pos + n;
    bool continuing = gpu.data[CTL_PENDING_KIND] == kind &&
                      gpu.data[CTL_PENDING_FIRST] + gpu.data[CTL_PENDING_COUNT] == pos;
    if (continuing)
        gpu.data[CTL_PENDING_COUNT] += n;
    else
        start_pending(kind, pos, n);
    // The indices the draw reads (Nv2aTexCache::watch_sources).  A new
    // pending draw starts its range here, the deferred pending state below.
    if (kind == KIND_INDEXED) {
        uint lo = n > 1u ? min(a, b) : a, hi = n > 1u ? max(a, b) : a;
        gpu.data[CTL_PENDING_MIN_INDEX] = continuing ? min(gpu.data[CTL_PENDING_MIN_INDEX], lo) : lo;
        gpu.data[CTL_PENDING_MAX_INDEX] = continuing ? max(gpu.data[CTL_PENDING_MAX_INDEX], hi) : hi;
    }
}

// Within one primitive, vertices from DRAW_ARRAYS and ARRAY_ELEMENT join
// into one vertex sequence (Overlapping_draw_modes ArrElm_DrwArr_ArrElm: a
// strip of indices 0-3, DRAW_ARRAYS 4-6, index 7 is one strip): a pending
// DRAW_ARRAYS range that another run does not extend becomes the indices
// of a pending indexed draw.
void arrays_to_indexed() {
    uint first = gpu.data[CTL_PENDING_FIRST], count = gpu.data[CTL_PENDING_COUNT];
    uint pos = gpu.data[CTL_SCRATCH_COUNT];
    if (pos + count > MAX_SCRATCH) { gpu.data[CTL_ERROR] += 1u; return; }
    g_work += count;
    for (uint i = 0u; i < count; i++) gpu.data[SCRATCH_DW + pos + i] = first + i;
    gpu.data[CTL_SCRATCH_COUNT] = pos + count;
    gpu.data[CTL_PENDING_KIND] = KIND_INDEXED;
    gpu.data[CTL_PENDING_FIRST] = pos;
    gpu.data[CTL_PENDING_MIN_INDEX] = first;
    gpu.data[CTL_PENDING_MAX_INDEX] = first + count - 1u;
}

void immediate_vertex() { g_imm_req = true; }

// Immediate record n's edge flag (IMM_EDGE_DW: set where SET_EDGE_FLAG is 0).
void imm_edge_store(uint n, bool off) {
    uint w = IMM_EDGE_DW + n / 32u, b = 1u << (n % 32u);
    gpu.data[w] = off ? gpu.data[w] | b : gpu.data[w] & ~b;
}

// Immediate mode: snapshot the current attributes as one vertex.
void immediate_vertex_now() {
    if (pg_read(NV097_SET_BEGIN_END) == 0u) return;
    g_work += 80u;
    uint n = gpu.data[CTL_IMM_COUNT];
    if (n >= MAX_IMMEDIATE) { gpu.data[CTL_ERROR] += 1u; return; }
    // Only the attributes written since SET_BEGIN_END: the draw takes the
    // others from its vertex state snapshot (unchanged through the
    // primitive, so the same for every vertex).
    uint mask = gpu.data[CTL_IMM_ATTR_MASK];
    [[dont_unroll]] while (mask != 0u) {
        uint a = uint(findLSB(mask));
        mask &= mask - 1u;
        for (uint c = 0u; c < 4u; c++)
            gpu.data[IMMEDIATE_DW + n * 64u + a * 4u + c] = s_reg[S_ATTR + a * 4u + c];
    }
    imm_edge_store(n, gpu.data[CTL_EDGE_OFF] != 0u);
    gpu.data[CTL_IMM_COUNT] = n + 1u;
    if (gpu.data[CTL_PENDING_KIND] == KIND_IMMEDIATE &&
        gpu.data[CTL_PENDING_FIRST] + gpu.data[CTL_PENDING_COUNT] == n) {
        uint c = gpu.data[CTL_PENDING_COUNT] + 1u;
        gpu.data[CTL_PENDING_COUNT] = c;
        // A primitive longer than the immediate records (hardware takes tens
        // of thousands of vertices: High_vertex_count HighVtxCount- and
        // LongPrimitives-inlinebuffers) is drawn in parts: where the records
        // run out at a whole primitive, the vertices so far are drawn and the
        // batch ends (batch_end_reason()); the next one starts the records
        // over.  A strip goes on from its last two vertices (one for a line
        // strip), split after an even count so that the winding stays; a fan
        // or polygon from its first and last.  A line loop is drawn in open
        // parts (line strips) that go on from the last vertex; the loop's
        // first vertex stays in record 0 and closes the last part
        // (flush_pending()).
        uint prim = pg_read(NV097_SET_BEGIN_END);
        bool fan = prim == NV097_SET_BEGIN_END_OP_TRIANGLE_FAN || prim == NV097_SET_BEGIN_END_OP_POLYGON;
        bool strip = prim == NV097_SET_BEGIN_END_OP_TRIANGLE_STRIP || prim == NV097_SET_BEGIN_END_OP_QUAD_STRIP;
        bool loop = prim == NV097_SET_BEGIN_END_OP_LINE_LOOP;
        uint per = prim == NV097_SET_BEGIN_END_OP_POINTS ? 1u : prim == NV097_SET_BEGIN_END_OP_LINES ? 2u
                 : prim == NV097_SET_BEGIN_END_OP_TRIANGLES ? 3u : prim == NV097_SET_BEGIN_END_OP_QUADS ? 4u
                 : strip ? 2u : fan || loop || prim == NV097_SET_BEGIN_END_OP_LINE_STRIP ? 1u : 0u;
        if (per != 0u && n + 1u + max(per, 2u) > MAX_IMMEDIATE && c % per == 0u && (c >= 4u || !(strip || fan))) {
            g_flush_req = true;
            uint first = strip ? n - 1u : fan ? gpu.data[CTL_PENDING_FIRST]
                       : loop && gpu.data[CTL_IMM_LOOP] == 0u ? gpu.data[CTL_PENDING_FIRST] : loop ? 0u : n;
            if (strip || fan || loop || prim == NV097_SET_BEGIN_END_OP_LINE_STRIP)
                gpu.data[CTL_IMM_CARRY] = (first + 1u) | (strip || fan || loop ? (n + 1u) << 16 : 0u);
            if (loop) gpu.data[CTL_IMM_LOOP] = 1u;
        }
    } else
        start_pending(KIND_IMMEDIATE, n, 1u);
}

// Attribute `a` is about to be written.  Inside BEGIN/END, its first
// write adds it to the immediate-vertex attribute mask; the vertices of
// the pending immediate draw recorded before get its value until now.
void imm_attr_touch(uint a) {
    attr_carry_resolve(1u << a);
    uint mask = gpu.data[CTL_IMM_ATTR_MASK];
    if ((mask & (1u << a)) != 0u || pg_read(NV097_SET_BEGIN_END) == 0u) return;
    gpu.data[CTL_IMM_ATTR_MASK] = mask | (1u << a);
    if (gpu.data[CTL_PENDING_KIND] != KIND_IMMEDIATE) return;
    uint first = gpu.data[CTL_PENDING_FIRST], end = gpu.data[CTL_IMM_COUNT];
    g_work += (end - first) * 4u;
    [[dont_unroll]] for (uint v = first; v < end; v++)
        for (uint c = 0u; c < 4u; c++)
            gpu.data[IMMEDIATE_DW + v * 64u + a * 4u + c] = s_reg[S_ATTR + a * 4u + c];
}

// Word k of a current-attribute method.  Its first word sets the components
// after it to (0, 0, 1), its other words leave the rest (Emusyne hardware
// research, raddad772: tx_current, 4F_M given two of its words reads (x, y,
// 0, 1), the other two then complete it; 2F_M given one, (x, 0, 0, 1)).
void set_attribute_dword(uint a, uint kind, uint comps, uint k, uint d) {
    imm_attr_touch(a);
    uint b = S_ATTR + a * 4u;
    if (k == 0u)
        for (uint c = 1u; c < 4u; c++) attr_set(b + c, floatBitsToUint(c == 3u ? 1.0f : 0.0f));
    uint last;
    if (kind == 0u) {
        attr_set(b + k, d);
        last = comps - 1u;
    } else if (kind == 1u || kind == 3u) {
        // NORMAL3S (kind 3) decodes as S1, the other shorts as they are
        // (Emusyne hardware research, raddad772: tx_current).
        int lo = int(d << 16) >> 16, hi = int(d) >> 16;
        attr_set(b + 2u * k, floatBitsToUint(kind == 3u ? nv_s1_to_float(lo) : float(lo)));
        if (2u * k + 1u < comps) attr_set(b + 2u * k + 1u, floatBitsToUint(kind == 3u ? nv_s1_to_float(hi) : float(hi)));
        last = (comps + 1u) / 2u - 1u;
    } else {
        for (uint c = 0u; c < 4u; c++)
            attr_set(b + c, floatBitsToUint(nv_unorm_to_float(d >> (c * 8u), 8u)));
        last = 0u;
    }
    if (k == last && a == 0u) immediate_vertex();
}

// A current-attribute method's word as set_attribute_dword() takes it
// (attribute, kind, components, word); x = ~0 for any other method (and
// SET_VERTEX_DATA4UB, kelvin_method()).  me: its method entry.
uvec4 attribute_word(uint me, uint method) {
    if (me < MC_ATTRS) {   // a named one (NAMED_ATTRIBUTE)
        uvec4 e = nv_named_attribute(me);
        return uvec4(e.y, e.z, e.w, (method - e.x) / 4u);
    }
    uint i = (method - NV097_SET_VERTEX_DATA2F_M) / 4u;
    if (i < 32u) return uvec4(i / 2u, 0u, 2u, i & 1u);
    i = (method - NV097_SET_VERTEX_DATA2S) / 4u;
    if (i < 16u) return uvec4(i, 1u, 2u, 0u);
    i = (method - NV097_SET_VERTEX_DATA4S_M) / 4u;
    if (i < 32u) return uvec4(i / 2u, 1u, 4u, i & 1u);
    i = (method - NV097_SET_VERTEX_DATA4F_M) / 4u;
    if (i < 64u) return uvec4(i / 4u, 0u, 4u, i & 3u);
    return uvec4(~0u);
}

// ===================== Clear ===============================================

// Record a clear for the clear pass (parallel compute, before the batch's
// surface load): colour channels (flags [7:4]) and Z / stencil ([1:0]).
void clear_surface(uint flags) {
    gpu.data[CTL_STAT_CLEARS] += 1u;
    uint zk = zeta_kind(pg_read(NV097_SET_SURFACE_FORMAT));
    if (zk == 0u) flags &= ~NV_PLACE(NV097_CLEAR_SURFACE_ZETA);
    if ((flags & (NV_PLACE(NV097_CLEAR_SURFACE_COLOR) | NV_PLACE(NV097_CLEAR_SURFACE_ZETA))) == 0u) return;
    uint fb_offset  = color_surface_addr();
    uint pitch      = NV_GET(pg_read(NV097_SET_SURFACE_PITCH), NV097_SET_SURFACE_PITCH_COLOR);
    uint format     = pg_read(NV097_SET_SURFACE_FORMAT);
    uint rect_h     = pg_read(NV097_SET_CLEAR_RECT_HORIZONTAL);
    uint rect_v     = pg_read(NV097_SET_CLEAR_RECT_VERTICAL);
    uvec2 aa = aa_factor(format);
    uvec4 sr = surface_rect(format);
    uint surf_w = sr.z, surf_h = sr.w;
    // Clear rectangle: inclusive x1..x2 / y1..y2 (in pixels: scaled by the
    // anti-aliasing factors), clipped to the surface clip rectangle, its
    // origin too (Surface_clip rt_x320y240_w320h240: a full-screen clear
    // keeps the texture memory outside the clip).
    uint x0 = max(NV_GET(rect_h, NV097_SET_CLEAR_RECT_HORIZONTAL_XMIN) * aa.x, sr.x);
    uint x1 = min((NV_GET(rect_h, NV097_SET_CLEAR_RECT_HORIZONTAL_XMAX) + 1u) * aa.x, surf_w);
    uint y0 = max(NV_GET(rect_v, NV097_SET_CLEAR_RECT_VERTICAL_YMIN) * aa.y, sr.y);
    uint y1 = min((NV_GET(rect_v, NV097_SET_CLEAR_RECT_VERTICAL_YMAX) + 1u) * aa.y, surf_h);
    uint fmt = NV_GET(format, NV097_SET_SURFACE_FORMAT_COLOR);
    if (x1 > 4096u || y1 > 4096u || x0 >= x1 || y0 >= y1) return;
    if (pitch == 0u || fmt == 0u || fmt > 8u) flags &= ~NV_PLACE(NV097_CLEAR_SURFACE_COLOR);
    if (NV_GET(pg_read(NV097_SET_SURFACE_PITCH), NV097_SET_SURFACE_PITCH_ZETA) == 0u) flags &= ~NV_PLACE(NV097_CLEAR_SURFACE_ZETA);
    if ((flags & (NV_PLACE(NV097_CLEAR_SURFACE_COLOR) | NV_PLACE(NV097_CLEAR_SURFACE_ZETA))) == 0u) return;
    if (gpu.data[CTL_GPU_COST] != 0u)
        cost_add(nv_cost_clear_ns((x1 - x0) * (y1 - y0), NV_TEST(flags, NV097_CLEAR_SURFACE_COLOR),
                                  NV_TEST(flags, NV097_CLEAR_SURFACE_ZETA)));
    // The batch's next clear slot (ends_batch keeps one free): clear[]
    // first, then the clear list; CTL_CLEAR + 0 counts them.
    uint n = gpu.data[CTL_CLEAR];
    uint cb = n == 0u ? CTL_CLEAR : CTL_CLEAR_LIST + (n - 1u) * 16u;
    gpu.data[cb + 0u] = 1u;
    gpu.data[cb + 1u] = (x1 - x0 + 7u) / 8u;
    gpu.data[cb + 2u] = (y1 - y0 + 7u) / 8u;
    gpu.data[cb + 3u] = 1u;
    gpu.data[cb + 4u] = fb_offset;
    gpu.data[cb + 5u] = pitch;
    gpu.data[cb + 6u] = format;
    gpu.data[cb + 7u] = x0;
    gpu.data[cb + 8u] = y0;
    gpu.data[cb + 9u] = x1;
    gpu.data[cb + 10u] = y1;
    gpu.data[cb + 11u] = pg_read(NV097_SET_COLOR_CLEAR_VALUE);
    gpu.data[cb + 12u] = flags;
    bool swz = NV_IS(format, NV097_SET_SURFACE_FORMAT_TYPE, SWIZZLE);   // (swizzled: the whole surface)
    if (NV_TEST(flags, NV097_CLEAR_SURFACE_COLOR)) {
        uint bpp = surface_color_bpp(fmt);
        if (swz) mark_dirty(fb_offset, surface_bytes(format, sr, pitch, bpp));
        else     mark_dirty(fb_offset + y0 * pitch, (y1 - y0 - 1u) * pitch + x1 * bpp);
    }
    if (NV_TEST(flags, NV097_CLEAR_SURFACE_ZETA)) {
        uint zoff = zeta_surface_addr();
        uint zpitch = NV_GET(pg_read(NV097_SET_SURFACE_PITCH), NV097_SET_SURFACE_PITCH_ZETA);
        gpu.data[cb + 13u] = zoff;
        gpu.data[cb + 14u] = zpitch | (zk << 16);
        gpu.data[cb + 15u] = pg_read(NV097_SET_ZSTENCIL_CLEAR_VALUE);
        uint zbpp = zk == 1u ? 2u : 4u;
        if (swz) mark_dirty(zoff, surface_bytes(format, sr, zpitch, zbpp));
        else     mark_dirty(zoff + y0 * zpitch, (y1 - y0 - 1u) * zpitch + x1 * zbpp);
    }
    gpu.data[CTL_CLEAR + 0u] = n + 1u;
}

// ===================== Kelvin methods ======================================

// ---- The evaluator (higher-order patches) ----
// D3D's DrawRectPatch sends a patch as BEGIN_PATCH0..3, then curves: each
// SET_BEGIN_END_CURVE(kind) .. (0) holds SET_CURVE_COEFFICIENTS vec4s.  A
// kind 1 curve is one row of the patch's vertex grid as forward
// differences: per attribute its value at the row's first vertex and its
// differences of order 1..degree (Patch sample: position degree 3, then
// the auto normal degree 5, as BEGIN_PATCH0's nibbles 0 and 2 say).  The
// rows are stitched into triangles in one TRIANGLES primitive, from
// BEGIN_PATCH0 to END_PATCH.  Fitted to the XDK Patch sample's pushbuffer
// (rows end on the patch's corner control points); the hardware's own
// stepping and the kind 2 / 3 / 6 / 7 curves (left out; 2 and 3 run along
// the rows' two ends, 6 and 7 are single corner vertices) are not known.
// A patch edge may come as a transition instead of a row: see
// eval_transition_curve().
#ifdef NV2A_CPP   // (the CPU parser only: see evaluator_method())
CONST uint EVAL_MAX_STEPS = 16u;
// The evaluator's working set, in host memory (eval_mem[]: the CPU
// pusher's, Nv2aCpuPusher::eval_scratch; the GPU never reads it): the
// curve's coefficients (32 vec4), two row buffers of 17 x {position,
// normal} (the previous row and this one, by turns: EV_TURN's bit 0 says
// which is this row's, so a row is never copied) and the turn.
CONST uint EV_COEF = 0u, EV_ROWS = 128u, EV_ROW_DW = 136u, EV_TURN = 128u + 2u * 136u, EV_DWORDS = EV_TURN + 1u;

// The steps along a row: BEGIN_PATCH2 holds the segment counts in bits
// 30:26 and 25:21 (Patch sample: 0x21110000 at 8 segments, 0x14B10000 at
// 5, with as many rows + 1; the two are equal there, so which one counts
// along a row is not known).
uint eval_steps() {
    return (pg_read(NV097_SET_BEGIN_PATCH2) >> 21) & 0x1Fu;
}

vec4 eval_load4(uint at) {
    return vec4(uintBitsToFloat(eval_mem[at]), uintBitsToFloat(eval_mem[at + 1u]), uintBitsToFloat(eval_mem[at + 2u]),
                uintBitsToFloat(eval_mem[at + 3u]));
}

void eval_store4(uint at, vec4 v) {
    for (uint c = 0u; c < 4u; c++) eval_mem[at + c] = floatBitsToUint(v[c]);
}

// One immediate-mode vertex from a stored {position, normal} (eval_mem[at]).
void eval_put_vertex(uint at) {
    uint n = gpu.data[CTL_IMM_COUNT];
    if (n >= MAX_IMMEDIATE) { gpu.data[CTL_ERROR] += 1u; return; }
    for (uint c = 0u; c < 4u; c++) {
        gpu.data[IMMEDIATE_DW + n * 64u + c] = eval_mem[at + c];
        gpu.data[IMMEDIATE_DW + n * 64u + 8u + c] = c < 3u ? eval_mem[at + 4u + c] : floatBitsToUint(1.0f);
    }
    imm_edge_store(n, false);
    gpu.data[CTL_IMM_COUNT] = n + 1u;
    if (gpu.data[CTL_PENDING_KIND] == KIND_IMMEDIATE &&
        gpu.data[CTL_PENDING_FIRST] + gpu.data[CTL_PENDING_COUNT] == n)
        gpu.data[CTL_PENDING_COUNT] += 1u;
    else {
        gpu.data[CTL_PENDING_KIND]  = KIND_IMMEDIATE;
        gpu.data[CTL_PENDING_FIRST] = n;
        gpu.data[CTL_PENDING_COUNT] = 1u;
    }
}

// The curve's vertices into a row buffer (eval_mem[dst]), stepping the
// forward differences in place.  False: the coefficient count does not
// match the degrees.
bool eval_curve(uint dst, uint steps) {
    uint p0 = pg_read(NV097_SET_BEGIN_PATCH0);
    uint dp = p0 & 0xFu, dn = (p0 >> 8) & 0xFu;
    if (dp + 1u + dn + 1u > 32u || gpu.data[CTL_EVAL + 1u] != (dp + 1u + dn + 1u) * 4u) { gpu.data[CTL_ERROR] += 1u; return false; }
    uint nb = EV_COEF + (dp + 1u) * 4u;   // the normal's differences
    [[dont_unroll]] for (uint k = 0u; k <= steps; k++) {
        eval_store4(dst + k * 8u, eval_load4(EV_COEF));
        eval_store4(dst + k * 8u + 4u, eval_load4(nb));
        [[dont_unroll]] for (uint i = 0u; i < dp; i++)
            eval_store4(EV_COEF + i * 4u, eval_load4(EV_COEF + i * 4u) + eval_load4(EV_COEF + i * 4u + 4u));
        [[dont_unroll]] for (uint i = 0u; i < dn; i++)
            eval_store4(nb + i * 4u, eval_load4(nb + i * 4u) + eval_load4(nb + i * 4u + 4u));
    }
    return true;
}

// The triangles between two rows a and b (b the next one after a): each
// quad (a's k-1, k; b's k-1, k) as two triangles, for k from first + 1 to
// steps.  a_rev / b_rev: that row's buffer runs the other way over
// a_n / b_n steps (its vertex k is at n - k).  A row one step longer than
// `steps` gets the corner triangle to its last vertex (mitre).
uint eval_at(uint row, uint k, bool rev, uint n) { return row + (rev ? n - k : k) * 8u; }
void eval_stitch(uint a, uint b, uint first, uint steps, bool a_rev, uint a_n, bool b_rev, uint b_n) {
    gpu.data[CTL_IMM_ATTR_MASK] |= 0x5u;   // position, normal
    [[dont_unroll]] for (uint k = first + 1u; k <= steps; k++) {
        uint a0 = eval_at(a, k - 1u, a_rev, a_n), a1 = eval_at(a, k, a_rev, a_n);
        uint b0 = eval_at(b, k - 1u, b_rev, b_n), b1 = eval_at(b, k, b_rev, b_n);
        eval_put_vertex(a0); eval_put_vertex(b0); eval_put_vertex(a1);
        eval_put_vertex(a1); eval_put_vertex(b0); eval_put_vertex(b1);
    }
    if (a_n > steps) {
        eval_put_vertex(eval_at(a, steps, a_rev, a_n)); eval_put_vertex(eval_at(b, steps, b_rev, b_n));
        eval_put_vertex(eval_at(a, steps + 1u, a_rev, a_n));
    } else if (b_n > steps) {
        eval_put_vertex(eval_at(a, steps, a_rev, a_n)); eval_put_vertex(eval_at(b, steps, b_rev, b_n));
        eval_put_vertex(eval_at(b, steps + 1u, b_rev, b_n));
    }
}

// The patch edges that come as transitions, from BEGIN_PATCH3 (fitted to
// the Patch sample, which sends 0x05 / 0x06 / 0x28 / 0x30 / 0x36 in its
// low bits): bit 0 the first row's side, bit 1 the last row's, bit 3 the
// rows' start, bit 4 the rows' end (bits 2 and 5: a row / a column side
// is among them).
CONST uint EVT_ROW_FIRST = 0x01u, EVT_ROW_LAST = 0x02u, EVT_COL_FIRST = 0x08u, EVT_COL_LAST = 0x10u;
uint eval_edges() { return pg_read(NV097_SET_BEGIN_PATCH3) & 0x1Bu; }

// A kind 1 curve ended: its row's vertices, and the triangles to the
// previous row (not the first quad where the rows' start side is a
// transition: the rows are still sent from the edge).
void eval_row() {
    uint steps = min(eval_steps(), EVAL_MAX_STEPS);
    uint turn = eval_mem[EV_TURN] & 1u;
    uint cur = EV_ROWS + turn * EV_ROW_DW, prev = EV_ROWS + (turn ^ 1u) * EV_ROW_DW;
    if (!eval_curve(cur, steps)) return;
    uint row = gpu.data[CTL_EVAL + 2u];
    if (row > 0u)
        eval_stitch(prev, cur, (eval_edges() & EVT_COL_FIRST) != 0u ? 1u : 0u, steps, false, steps, false, steps);
    eval_mem[EV_TURN] = turn ^ 1u;   // (this row is the next one's previous)
    gpu.data[CTL_EVAL + 2u] = row + 1u;
}

// A transition's curve ended (SET_BEGIN_TRANSITION0..2 to
// SET_END_TRANSITION, after the swatch's rows): the strip from a patch
// edge to the swatch, which stops one segment short of that edge.  Kind 5
// is the swatch's line next to the edge, kind 4 (sent after it) the edge
// itself, running the other way.  The row buffers are free by then: kind
// 5 goes to the first, kind 4 to the second, and kind 4 stitches the two.
// Fitted to the Patch sample (all edges 8 segments), not known from the
// hardware:
//  - which edge the patch's n-th transition is: the n-th set bit of
//    eval_edges() (the sample's one patch with two sends the last row's
//    side, then the rows' end);
//  - the edge's steps: BEGIN_TRANSITION2's low 10 bits (0x0A002008 there:
//    8 in bits 9:0 and in 19:10);
//  - the inner line's steps: the swatch's along it (BEGIN_PATCH2 bits
//    25:21 along the rows, 30:26 across them).  With two transitions the
//    swatch is a step short both ways, each inner line is a step shorter
//    than its edge, and the corner is closed by a triangle from each.
// Other step differences are left out (a warning, once).
void eval_transition_curve(uint kind) {
    if (kind == 5u) {
        // (stepped to the most it may need: the count is known at kind 4)
        gpu.data[CTL_EVAL + 4u] = eval_curve(EV_ROWS, EVAL_MAX_STEPS) ? 1u : 0u;
        return;
    }
    uint held = gpu.data[CTL_EVAL + 4u], nth = gpu.data[CTL_EVAL + 5u];
    gpu.data[CTL_EVAL + 4u] = 0u;
    gpu.data[CTL_EVAL + 5u] = nth + 1u;
    uint edges = eval_edges(), edge = 0u;
    [[dont_unroll]] for (uint bit = 1u; bit <= EVT_COL_LAST; bit <<= 1) {
        if ((edges & bit) == 0u) continue;
        if (nth == 0u) { edge = bit; break; }
        nth -= 1u;
    }
    uint outer = pg_read(NV097_SET_BEGIN_TRANSITION2) & 0x3FFu;
    bool along_rows = edge == EVT_ROW_FIRST || edge == EVT_ROW_LAST;
    uint inner = along_rows ? eval_steps() : (pg_read(NV097_SET_BEGIN_PATCH2) >> 26) & 0x1Fu;
    if (held != 1u || edge == 0u || outer == 0u || outer > EVAL_MAX_STEPS || (inner != outer && inner + 1u != outer)) {
        cpp_note_curve_kind(4u);
        return;
    }
    uint in_row = EV_ROWS, out_row = EV_ROWS + EV_ROW_DW;
    if (!eval_curve(out_row, outer)) return;
    // (the first of the two rows is the one before the other, across the
    // rows, or the one after it, along them: the same winding as a swatch)
    if (edge == EVT_ROW_FIRST || edge == EVT_COL_LAST)
        eval_stitch(out_row, in_row, 0u, inner, true, outer, false, inner);
    else
        eval_stitch(in_row, out_row, 0u, inner, false, inner, true, outer);
}

#endif

// The evaluator's methods (kelvin_method(); BEGIN_PATCH0 / END_PATCH also
// open / close the primitive as SET_BEGIN_END does, in the method loop).
// The GPU parser does not evaluate (its pipeline took minutes to build
// with it on Intel's driver): it flags the patch, and the renderer moves
// to the CPU parser (Nv2aVkRenderer::choose_pusher()).
bool evaluator_method(uint method, uint d) {
    if (method < NV097_SET_BEGIN_PATCH0 || method >= NV097_SET_CURVE_COEFFICIENTS_END) return false;
    pg_write(method, d);
#ifndef NV2A_CPP
    gpu.data[CTL_EVAL + 3u] = 1u;
    return true;
#else
    if (method == NV097_SET_BEGIN_PATCH0) { gpu.data[CTL_EVAL] = 0u; gpu.data[CTL_EVAL + 2u] = 0u; gpu.data[CTL_EVAL + 4u] = 0u; gpu.data[CTL_EVAL + 5u] = 0u; }
    else if (method == NV097_SET_BEGIN_END_CURVE) {
        uint kind = gpu.data[CTL_EVAL];
        if (d == 0u && kind == 1u) eval_row();
        if (d == 0u && (kind == 4u || kind == 5u)) eval_transition_curve(kind);
        if (d > 1u && d != 4u && d != 5u) cpp_note_curve_kind(d);
        gpu.data[CTL_EVAL] = d;
        gpu.data[CTL_EVAL + 1u] = 0u;
    } else if (method >= NV097_SET_CURVE_COEFFICIENTS) {
        uint n = gpu.data[CTL_EVAL + 1u];
        if (n < 128u) eval_mem[EV_COEF + n] = d;
        gpu.data[CTL_EVAL + 1u] = n + 1u;
    }
    return true;
#endif
}

void kelvin_method(uint method, uint d, uint addr) {
    // (One set_attribute_dword() call: every call is inlined.)
    uint me = method_entry(method), mc = me >> MC_SHIFT;
    uvec4 w = attribute_word(me, method);
    if (w.x != ~0u) {
        set_attribute_dword(w.x, w.y, w.z, w.w, d);
        pg_write(method, d);
        return;
    }
    if (evaluator_method(method, d)) return;
    // Window clip rectangles: writing rectangle i sets rectangles i..7.
    if (method >= NV097_SET_WINDOW_CLIP_HORIZONTAL && method < NV097_SET_WINDOW_CLIP_VERTICAL_END) {
        uint first = method & ~0x1Fu;
        for (uint m = method; m < first + 32u; m += 4u) {
            uint slot = method_slot(m);
            if (pg_slot(slot) != d) vstate_regs_dirty = true;
            pg_write_at(slot, m, d);
        }
        return;
    }
    // A light's INFINITE_HALF_VECTOR and LOCAL_ATTENUATION share their
    // storage: dwords 0 and 1 of either are latched, dword 2 of either
    // stores the latch and itself as both, the last written (hardware,
    // abaire's console runs, nxdk_pgraph_tests #464: Specular
    // HalfVectorAttenuation).  The latch is the half vector's slots 0 and
    // 1, the shared vector the attenuation's (nv2a_xform.glsl).
    const uint LIGHT_HALF_DW = (NV097_SET_LIGHT_INFINITE_HALF_VECTOR - NV097_SET_LIGHT) / 4u;
    const uint LIGHT_ATTEN_DW = (NV097_SET_LIGHT_LOCAL_ATTENUATION - NV097_SET_LIGHT) / 4u;
    uint lw = (method - NV097_SET_LIGHT) / 4u, lo = lw % (NV097_LIGHT_STRIDE / 4u);
    uint c = min(lo - LIGHT_HALF_DW, lo - LIGHT_ATTEN_DW);   // the dword of either (unsigned: 3 and up when neither)
    if (lw < NV097_LIGHT_STRIDE / 4u * NV097_LIGHTS && c < 3u) {
        uint latch = method_slot(method) - lo + LIGHT_HALF_DW, both = latch - LIGHT_HALF_DW + LIGHT_ATTEN_DW;
        if (c < 2u) { s_set(latch + c, d); return; }
        for (uint i = 0u; i < 3u; i++) {
            uint v = i < 2u ? pg_slot(latch + i) : d;
            if (pg_slot(both + i) != v) vstate_regs_dirty = true;
            s_set(both + i, v);
        }
        return;
    }
    // Vertex program / constant upload windows.
    if (method >= NV097_SET_TRANSFORM_PROGRAM && method < NV097_SET_TRANSFORM_PROGRAM_END) {
        if (vs_program_write_pos < 136u * 4u) {
            if (gpu.data[VS_PROGRAM_DW + vs_program_write_pos] != d) vprog_dirty = true;
            gpu.data[VS_PROGRAM_DW + vs_program_write_pos] = d;
        }
        gpu.data[CTL_CARRY_PROG] = CARRY_NONE;
        vs_program_write_pos++;
        return;
    }
    if (method >= NV097_SET_TRANSFORM_CONSTANT && method < NV097_SET_TRANSFORM_CONSTANT_END) {
        if (vs_const_write_pos < 192u * 4u) const_set(vs_const_write_pos, d);
        vs_const_write_pos++;
        return;
    }
    // Current vertex attribute values.  Inside BEGIN/END, completing
    // attribute 0 (the position) emits an immediate-mode vertex.
    if (method >= NV097_SET_VERTEX_DATA4UB && method < NV097_SET_VERTEX_DATA4UB_END) {
        uint a = (method - NV097_SET_VERTEX_DATA4UB) / 4u;
        imm_attr_touch(a);
        for (uint c = 0u; c < 4u; c++)
            attr_set(S_ATTR + a * 4u + c, floatBitsToUint(nv_unorm_to_float(d >> (c * 8u), 8u)));
        pg_write(method, d);
        if (a == 0u) immediate_vertex();
        return;
    }

    switch (method) {
    case NV097_SET_POINT_SIZE:
        // Ignored inside BEGIN/END, and values above 0x1FF are dropped, not
        // masked (xemu e0f44c1cb9, aa496f863f; point_size_tests).
        if (pg_read(NV097_SET_BEGIN_END) != 0u || d > 0x1FFu) return;
        break;
    case NV097_SET_TRANSFORM_PROGRAM_LOAD:
        vs_program_write_pos = d * 4u;
        break;
    case NV097_SET_TRANSFORM_CONSTANT_LOAD:
        vs_const_write_pos = d * 4u;
        break;
    case NV097_SET_BEGIN_END:   // (the pending draw was flushed before)
        gpu.data[CTL_IMM_ATTR_MASK] = 0u;
        if (d != 0u) { attr_carry_begin(); comb_check(); }
        break;
    case NV097_SET_EDGE_FLAG:   // (power-on 1: kept as its inverse)
        gpu.data[CTL_EDGE_OFF] = d == 0u ? 1u : 0u;
        break;
    case NV097_LAUNCH_TRANSFORM_PROGRAM:
        launch_transform_program(d);
        break;
    case NV097_DRAW_ARRAYS: {
        uint first = NV_GET(d, NV097_DRAW_ARRAYS_START_INDEX), count = NV_GET(d, NV097_DRAW_ARRAYS_COUNT) + 1u;
        uint pk = gpu.data[CTL_PENDING_KIND];
        bool open = pg_read(NV097_SET_BEGIN_END) != 0u;
        if (pk == KIND_ARRAYS && gpu.data[CTL_PENDING_FIRST] + gpu.data[CTL_PENDING_COUNT] == first)
            gpu.data[CTL_PENDING_COUNT] += count;
        else if (open && (pk == KIND_ARRAYS || pk == KIND_INDEXED)) {
            if (pk == KIND_ARRAYS) arrays_to_indexed();
            g_work += count;
            for (uint i = 0u; i < count; i++) scratch_append(KIND_INDEXED, first + i, 0u, 1u);
        } else
            start_pending(KIND_ARRAYS, first, count);
        return;
    }
    case NV097_ARRAY_ELEMENT16:   // two 16-bit indices, low half first
        if (gpu.data[CTL_PENDING_KIND] == KIND_ARRAYS && pg_read(NV097_SET_BEGIN_END) != 0u) arrays_to_indexed();
        scratch_append(KIND_INDEXED, NV_GET(d, NV097_ARRAY_ELEMENT16_VERTEX0), NV_GET(d, NV097_ARRAY_ELEMENT16_VERTEX1), 2u);
        return;
    case NV097_ARRAY_ELEMENT32:
        if (gpu.data[CTL_PENDING_KIND] == KIND_ARRAYS && pg_read(NV097_SET_BEGIN_END) != 0u) arrays_to_indexed();
        scratch_append(KIND_INDEXED, d, 0u, 1u);
        return;
    case NV097_INLINE_ARRAY:
        scratch_append(KIND_INLINE, d, 0u, 1u);
        return;
    case NV097_CLEAR_SURFACE:
        pg_write(method, d);
        clear_surface(d);
        return;
    // Flip counters: NV_PGRAPH_SURFACE's READ_3D, WRITE_3D and MODULO_3D,
    // packed (CTL_PGRAPH_SURFACE_*; the CPU's vblank handler advances READ_3D).
    case NV097_SET_FLIP_READ:
        gpu.data[CTL_PGRAPH_SURFACE] = NV_SET(gpu.data[CTL_PGRAPH_SURFACE], NV_PGRAPH_SURFACE_READ_3D, d);
        break;
    case NV097_SET_FLIP_WRITE:
        gpu.data[CTL_PGRAPH_SURFACE] = NV_SET(gpu.data[CTL_PGRAPH_SURFACE], NV_PGRAPH_SURFACE_WRITE_3D, d);
        break;
    case NV097_SET_FLIP_MODULO:
        gpu.data[CTL_PGRAPH_SURFACE] = NV_SET(gpu.data[CTL_PGRAPH_SURFACE], NV_PGRAPH_SURFACE_MODULO_3D, d);
        break;
    case NV097_FLIP_INCREMENT_WRITE: {
        uint s = gpu.data[CTL_PGRAPH_SURFACE];
        uint modulo = NV_GET(s, NV_PGRAPH_SURFACE_MODULO_3D);
        uint w = modulo != 0u ? (NV_GET(s, NV_PGRAPH_SURFACE_WRITE_3D) + 1u) % modulo : 0u;
        gpu.data[CTL_PGRAPH_SURFACE] = NV_SET(s, NV_PGRAPH_SURFACE_WRITE_3D, w);
        break;
    }
    case NV097_SET_SEMAPHORE_OFFSET:
        gpu.data[CTL_SEM_OFFSET] = d;
        break;
    case NV097_SET_CONTEXT_DMA_SEMAPHORE:
        gpu.data[CTL_SEM_CTX] = d;
        break;
    case NV097_CLEAR_REPORT_VALUE:   // type 1 = ZPASS_PIXEL_CNT
        if (d == 1u) {
#ifdef NV2A_CPP
            gpu.data[CTL_ZPASS_COUNT] = 0u;
            if (cpp_zq) cpp_zpass_event(Nv2aFenceWrite::ZPASS_CLEAR, 0u, 0u);
#else
            if (batch_counts_zpass) zpass_event(ZQ_CLEAR, 0u);
            else gpu.data[CTL_ZPASS_COUNT] = 0u;
#endif
        }
        break;
    case NV097_GET_REPORT: {
        // A report (D3D visibility tests poll its status, Halo waits for
        // them): PTIMER low and high, the ZPASS pixel count (type [31:24] =
        // 1), status 0 = done, at offset [23:0] in the report DMA object
        // (Emusyne hardware research, raddad772: mk_report_dma; xemu writes
        // a placeholder timestamp).  (Statistics: reports, those with ZPASS
        // counting on, draws since the last report.)
        gpu.data[CTL_S0_REPORTS] += 1u;
        if (pg_read(NV097_SET_ZPASS_PIXEL_COUNT_ENABLE) != 0u) gpu.data[CTL_S0_REPORTS_ZPASS] += 1u;
        gpu.data[CTL_S0_REPORT_DRAWS] += gpu.data[CTL_STAT_DRAWS] - gpu.data[CTL_S0_REPORT_LAST];
        gpu.data[CTL_S0_REPORT_LAST] = gpu.data[CTL_STAT_DRAWS];
        uint ctx = pg_read(NV097_SET_CONTEXT_DMA_REPORT);
        if (ctx != 0u) {
            uint a = (dma_handle_base(ctx) + NV_GET(d, NV097_GET_REPORT_OFFSET)) & ram_mask() & ~3u;
            fence_write_time(a);
#ifdef NV2A_CPP
            if (cpp_zq && (d >> 24) == 1u) cpp_zpass_event(Nv2aFenceWrite::ZPASS_REPORT, a + 8u, gpu.data[CTL_ZPASS_COUNT]);
            else
#else
            if (batch_counts_zpass && (d >> 24) == 1u) zpass_event(ZQ_REPORT, a + 8u);
            else
#endif
            fence_write32(a + 8u, (d >> 24) == 1u ? gpu.data[CTL_ZPASS_COUNT] : 0u);
            fence_write32(a + 12u, 0u);
            mark_dirty(a, 16u);
            pb_ram_written();
        }
        break;
    }
    case NV097_BACK_END_WRITE_SEMAPHORE_RELEASE: {
        // D3D's fences poll the semaphore in memory.
        uint ctx = gpu.data[CTL_SEM_CTX];
        if (ctx != 0u) {
            uint a = (dma_handle_base(ctx) + gpu.data[CTL_SEM_OFFSET]) & ram_mask() & ~3u;
            fence_write32(a, d);
            mark_dirty(a, 4u);
            pb_ram_written();
        }
        break;
    }
    default:
        break;
    }
    // Fixed-function state that is also a transform constant row
    // (nv2a_method_code.glsl xf_row_dword()).
    uint xd = xf_row_dword(method);
    if (xd != 0u) {
        const_set(xd - 1u, d);
        if (xf_light_w(method)) const_set(xd, d);
    }
    uint slot = me & MC_SLOT_MASK;   // (no attribute method comes here)
    if (mc == MC_GENERAL_VERSIONED && pg_slot(slot) != d) vstate_regs_dirty = true;
    pg_write_at(slot, method, d);
}

// The draw requests of a method pass: immediate-mode vertex, flush of the
// pending draw, a new pending draw.
void draw_requests() {
    if (g_imm_req) { g_imm_req = false; immediate_vertex_now(); }
    if (g_flush_req || g_start_kind != KIND_NONE) { g_flush_req = false; flush_pending(); }
    if (g_start_kind != KIND_NONE) {
        gpu.data[CTL_PENDING_KIND]  = g_start_kind;
        gpu.data[CTL_PENDING_FIRST] = g_start_first;
        gpu.data[CTL_PENDING_COUNT] = g_start_count;
        g_start_kind = KIND_NONE;
    }
}

// One method dword: object management and notifiers for every class, the
// Kelvin state for NV097 (or a subchannel whose class is not known).
// Returns 0 when done (object / notifier methods), 1 when done but for
// process_method_tail(), 2 when the Kelvin pass 1 follows.
uint process_method(uint subch, uint method, uint d, uint addr) {
    g_work += 64u;   // (the method's own small loops)
    g_stat_methods++;
    switch (method) {
    case NV_SET_OBJECT: {   // remember the bound class
        uint inst = ramht_lookup(d);
        g_cls[subch] = inst != 0xFFFFFFFFu ? NV_GET(pramin_read(inst), NV_PGRAPH_CTX_SWITCH1_GRCLASS) : 0u;
        gpu.data[CTL_SUBCHAN_CLASS + subch] = g_cls[subch];
        if (g_cls[subch] == 0u || g_cls[subch] == NV20_KELVIN_PRIMITIVE) g_kelvin |= 1u << subch;
        else g_kelvin &= ~(1u << subch);
        return 0u;
    }
    case NV_SET_REFERENCE:   // CACHE1_REF, polled by CPU fences
        gpu.data[CTL_REF] = d;
        gpu.data[CTL_REF_SEEN] |= 1u;
        return 0u;
    case NV_SET_CONTEXT_DMA_NOTIFIES:
        gpu.data[CTL_NOTIFIER + subch] = d;
        return 0u;
    case NV_NOTIFY: {   // mark the notifier entry completed
        uint handle = gpu.data[CTL_NOTIFIER + subch];
        if (handle != 0u) {
            uint entry = (dma_handle_base(handle) + d * 16u) & ram_mask();
            fence_write32(entry + 12u, 0u);   // status 0 = completed
            mark_dirty(entry + 12u, 4u);
            pb_ram_written();
        }
        return 0u;
    }
    default:
        break;
    }
    uint cls = g_cls[subch];
    bool kelvin = (cls == 0u || cls == NV20_KELVIN_PRIMITIVE) && method >= NV097_NO_OPERATION;
#ifdef NV2A_CPP
    if (kelvin) cpp_note_unhandled(method);   // (a warning, once per method and run)
#endif
    // SET_BEGIN_END flushes the pending draw before it changes the state
    // the draw snapshots; the method's own draw requests are served after
    // it (pass 1).  The parser yields for the copies of a draw emitted in
    // pass 0 before pass 1 (process_method_pass1()).
    g_flush_req = kelvin && method == NV097_SET_BEGIN_END;
    draw_requests();
    return kelvin ? 2u : 1u;
}

// SET_BEGIN_END's pass 1 (what kelvin_method() and draw_requests() do for
// it): the general path is long, and titles with many small draws send two
// per draw.
void begin_end_pass1(uint d) {
    gpu.data[CTL_IMM_ATTR_MASK] = 0u;
    if (d != 0u) { attr_carry_begin(); comb_check(); }
    pg_write(NV097_SET_BEGIN_END, d);
}

void process_method_pass1(uint subch, uint method, uint d, uint addr) {
    kelvin_method(method, d, addr);
    draw_requests();
}

// After both passes (unless process_method() returned 0).
void process_method_tail(uint subch, uint method, uint d) {
    if (two_d_class(g_cls[subch])) two_d_method(subch, g_cls[subch], method, d);
    // NV044 (pattern) SET_MONOCHROME_COLOR0 is NV_PGRAPH_PATT_COLOR0
    // (0xB10), verbatim; D3D's fences after a software method poll it.
    if (g_cls[subch] == NV04_CONTEXT_PATTERN && method == NV044_SET_MONOCHROME_COLOR0) {
        gpu.data[CTL_PGRAPH_REF] = d;
        gpu.data[CTL_REF_SEEN] |= 2u;
    }
}

// Would this method change what the current batch's draws see?  Then the
// batch ends before it.
// FLIP_STALL waits while the buffer to render next is still displayed.
bool flip_stalled() {
    uint s = gpu.data[CTL_PGRAPH_SURFACE];
    return NV_GET(s, NV_PGRAPH_SURFACE_READ_3D) == NV_GET(s, NV_PGRAPH_SURFACE_WRITE_3D);
}

// Does a texture stage of the next draw read RAM that the batch has drawn
// to (render to texture, then sample it without changing the surface)?
// Then the batch ends first, so that its surfaces are in RAM.  The texture's
// extent: tex_extent().
bool overlaps(uvec2 r, uint lo, uint hi) { return lo < r.y && r.x < hi; }
// A stage's texture RAM, from its offset: the bytes its decode reads
// (nv2a_vk_texcache.cpp source_bytes(), nv2a_texlayout.glsl's layout).
// Linear formats: the rows up to the last texel (4:2:2 YUV: up to its last
// pixel pair).  Swizzled and compressed: the mipmap chain; a cube map's six
// faces, each but the last 128-byte aligned.
// TEX_EXTENT_BY_FORMAT false (XERMU_TEX_EXTENT=0): the larger of level 0 at
// 4 bytes per texel and pitch × height for every format -- also for a
// swizzled texture, whose CONTROL1 pitch and IMAGE_RECT are left from an
// earlier linear one (Zapper in-game: a 640x480 linear rectangle over the
// colour surface ended the batch at nearly every textured draw).
uint tex_extent(uint fmt, uint rect, uint ctl1) {
    uint pitch = NV_GET(ctl1, NV097_SET_TEXTURE_CONTROL1_IMAGE_PITCH);
    if (!TEX_EXTENT_BY_FORMAT)
        return max(4u << min(NV_GET(fmt, NV097_SET_TEXTURE_FORMAT_BASE_SIZE_U) + NV_GET(fmt, NV097_SET_TEXTURE_FORMAT_BASE_SIZE_V) +
                             NV_GET(fmt, NV097_SET_TEXTURE_FORMAT_BASE_SIZE_P), 24u),
                   pitch * NV_GET(rect, NV097_SET_TEXTURE_IMAGE_RECT_HEIGHT));
    NvTex t = nv_tex_setup(fmt, 0u, ctl1, 0u, rect);
    if (t.lin) return (t.sy - 1u) * t.pitch + (nv_fmt_yuv(t.cf) ? (t.sx + 1u) & ~1u : t.sx) * t.bpp;
    uint chain = nv_chain_bytes(t);
    return t.cube ? 5u * ((chain + 127u) & ~127u) + chain : chain;
}
bool samples_batch_surface() {
    uint modes = pg_read(NV097_SET_SHADER_STAGE_PROGRAM);
    for (uint t = 0u; t < NV097_TEXTURE_STAGES; t++) {
        if (((modes >> (t * 5u)) & 0x1Fu) == 0u ||
            !NV_TEST(pg_slot(TEX_SLOT(NV097_SET_TEXTURE_CONTROL0, t)), NV097_SET_TEXTURE_CONTROL0_ENABLE))
            continue;
        uint lo = pg_slot(TEX_SLOT(NV097_SET_TEXTURE_OFFSET, t)) & ram_mask();
        uint bytes = tex_extent(pg_slot(TEX_SLOT(NV097_SET_TEXTURE_FORMAT, t)), pg_slot(TEX_SLOT(NV097_SET_TEXTURE_IMAGE_RECT, t)),
                                pg_slot(TEX_SLOT(NV097_SET_TEXTURE_CONTROL1, t)));
        if (overlaps(batch_color_range, lo, lo + bytes) ||
            (batch_uses_zeta && overlaps(batch_zeta_range, lo, lo + bytes)))
            return true;
    }
    return false;
}

// Why a method ends the batch (0: it does not).  The codes are the S0
// counters' (CTL_S0_BATCH_END, Nv2aBatchEnd in nv2a_wait_stats.hpp): the
// parser writes the reason it stopped there, and nothing reads it back.
CONST uint BE_2D = 5u, BE_CLEAR_SLOTS = 6u, BE_VERTEX_ARRAY = 7u, BE_SURFACE = 8u, BE_CLEAR = 9u,
           BE_REPORT = 10u, BE_PROGRAM = 11u, BE_VSTATE = 12u, BE_CARRY = 13u, BE_SAMPLES = 14u,
           BE_LIMITS = 15u, BE_PROGRAM_SAME = 16u, BE_RASTER_MODE = 17u;
uint batch_end_reason(uint subch, uint method, uint d) {
    uint cls = g_cls[subch];
    // A 2D operation works on RAM: the batch's surfaces (and a clear, and a
    // closed primitive's pending draw) reach it first.
    if (two_d_operation(cls, method))
        return (batch_has_draws || gpu.data[CTL_CLEAR] != 0u ||
                (gpu.data[CTL_PENDING_KIND] != KIND_NONE && pg_read(NV097_SET_BEGIN_END) == 0u)) ? BE_2D : 0u;
    if (((g_kelvin >> subch) & 1u) == 0u) return 0u;
    // A run of clears is one batch while its slots last (CTL_CLEAR_SLOTS;
    // the clear pass runs before the draws: a clear after draws ends the
    // batch, below).
    if (method == NV097_CLEAR_SURFACE) {
        uint slots = gpu.data[CTL_CLEAR_SLOTS];
        uint used = gpu.data[CTL_CLEAR];
        if (used >= max(slots, 1u)) return BE_CLEAR_SLOTS;
    }
    if (!batch_has_draws) return 0u;
    // A vertex array bound into RAM the batch has already drawn to: the draw
    // that fetches it must see the store, so the batch ends before the
    // binding (surface_as_vertex_array_tests).  Binding the array -- not the
    // primitive -- is the guest's own signal that the draw reads it; a stale
    // register from an earlier primitive does not split an inline draw.
    if (method - NV097_SET_VERTEX_DATA_ARRAY_OFFSET < 64u) {
        uint lo = NV_GET(d, NV097_SET_VERTEX_DATA_ARRAY_OFFSET_ADDRESS);
        if (overlaps(batch_color_range, lo, lo + 4u) ||
            (batch_uses_zeta && overlaps(batch_zeta_range, lo, lo + 4u)))
            return BE_VERTEX_ARRAY;
    }
    // The surfaces: their offsets are relative to the colour / zeta DMA
    // objects, so a new object moves the surface as much as a new offset
    // (render to texture switches both, one method at a time).
    if ((method >= NV097_SET_SURFACE_CLIP_HORIZONTAL && method <= NV097_SET_SURFACE_ZETA_OFFSET) ||
        method == NV097_SET_CONTEXT_DMA_COLOR || method == NV097_SET_CONTEXT_DMA_ZETA)
        return pg_slot(method_slot(method)) != d ? BE_SURFACE : 0u;
    if (method == NV097_CLEAR_SURFACE) return BE_CLEAR;
    // The occlusion count is the draws': they are drawn before it is read
    // or cleared.  (Draws that do not count leave it as it is; the report
    // list, while it has room, takes the counts from the draws' records.)
    if (method == NV097_GET_REPORT || method == NV097_CLEAR_REPORT_VALUE)
        return batch_counts_zpass && !zpass_list_room() ? BE_REPORT : 0u;
    // The vertex program, registers and constants are versioned per draw;
    // the batch ends when the versions run out (one is kept in reserve for
    // the draw after an upload).
    // A word equal to the one it overwrites (or past the 136 slots, where
    // the write is dropped) changes nothing the batch's draws read: titles
    // load the same program again at each SetVertexShader.  PROGRAM_SAME
    // false (XERMU_PROGRAM_SAME=0): every upload word ends the batch, as
    // before the versions (S0: an equal word counted as BE_PROGRAM_SAME).
    if (method >= NV097_SET_TRANSFORM_PROGRAM && method < NV097_SET_TRANSFORM_PROGRAM_END) {
        bool same = vs_program_write_pos >= 136u * 4u || gpu.data[VS_PROGRAM_DW + vs_program_write_pos] == d;
        // (Carried outputs pending: resolved at the dispatch's end with the
        // versions that wrote them, as at a batch end before the versions.)
        if (!same && carry_pending()) g_end_upload = true;
        // (Constants the batch's programs write: resolved at its end, before
        // another program's draws read them -- cxt_write_resolve().)
        if (PROGRAM_SAME && (same || (g_vprog_count < MAX_VPROG && gpu.data[CTL_CXT_COUNT] == 0u))) return 0u;
        g_end_upload = true;
        return same ? BE_PROGRAM_SAME : BE_PROGRAM;
    }
    uint n = g_vstate_count;
    if ((n & 0xFFFFu) >= MAX_VSTATE - 1u || (n >> 16) >= MAX_VSTATE - 1u) return BE_VSTATE;
    if (method == NV097_SET_BEGIN_END && d != 0u && carry_pending() &&
        (carry_reads() != 0u || (g_end_upload && carry_unwritten() != 0u))) {
        // A draw reading carried outputs after a draw of the batch: see
        // carry_resolve().  After a program upload, one whose program
        // leaves them unwritten (its draw takes them, fog or not), as when
        // the upload ended the batch.
        gpu.data[CTL_CARRY_FLAGS] |= CARRY_READ;
        return BE_CARRY;
    }
    // (BEGIN_PATCH0 opens the evaluator's primitive, at most 16 x 16 x 6
    // immediate vertices, and 16 x 6 per transition: see "The evaluator".)
    // An open primitive drawn so far because the immediate records ran out
    // (immediate_vertex_now()): the next batch takes its other vertices.
    if (pg_read(NV097_SET_BEGIN_END) != 0u && gpu.data[CTL_PENDING_KIND] == KIND_NONE &&
        gpu.data[CTL_IMM_COUNT] + 4u > MAX_IMMEDIATE) return BE_LIMITS;
    if ((method == NV097_SET_BEGIN_END && d != 0u) || method == NV097_SET_BEGIN_PATCH0) {
        // A primitive of another raster mode than the batch's (an
        // anti-aliased surface's polygons on the pixel grid, its points and
        // lines on its samples): a batch draws in one mode, the same on both
        // parsers (the evaluator's patches are triangles).
        uint prim = method == NV097_SET_BEGIN_PATCH0 ? NV097_SET_BEGIN_END_OP_TRIANGLES : d;
        if (msaa_raster_mode(pg_read(NV097_SET_SURFACE_FORMAT), prim, pg_read(NV097_SET_FRONT_POLYGON_MODE),
                             gpu.data[CTL_MSAA_MODES]) != gpu.data[CTL_RASTER_MODE]) return BE_RASTER_MODE;
        if (!g_samples_known) {
            if (samples_batch_surface()) return BE_SAMPLES;
            g_samples_known = true;
        }
        return (gpu.data[CTL_DRAW_COUNT] >= MAX_DRAWS - 64u ||
                gpu.data[CTL_IMM_COUNT] >= MAX_IMMEDIATE / 2u ||
                gpu.data[CTL_SCRATCH_COUNT] >= MAX_SCRATCH / 2u) ? BE_LIMITS : 0u;
    }
    return 0u;
}

bool ends_batch(uint subch, uint method, uint d) {
    uint r = batch_end_reason(subch, method, d);
    if (r == 0u) return false;
    gpu.data[CTL_S0_BATCH_END] = r;
    return true;
}

uint pitch_reg_zeta() { return NV_GET(pg_read(NV097_SET_SURFACE_PITCH), NV097_SET_SURFACE_PITCH_ZETA); }


// Parser state (invocation 0), kept across the yields.
uint get, put, base, subr, pm, pc, stall, budget, qhead, qcount, loop_budget;
bool prefetch;
// A method whose pass 1 waits for the copies its pass 0 queued.
bool r_pending = false;
uint r_subch, r_method, r_d, r_addr;
bool r_kelvin;
// NV_PGRAPH_DEBUG_7's WRITE_CHECK: a vertex of a draw that writes nothing
// traps (nv2a_method_error.glsl).
bool g_write_check;

// A trap to the CPU (PGRAPH ERROR interrupt, `nsource` its NV_PGRAPH_NSOURCE
// bits): PGRAPH waits until it is handled, while the pusher goes on fetching
// into CACHE1.
// The NSOURCE an MC_CHECKED method raises (0: none).
uint checked_error(uint method, uint d) {
    return method == NV097_DRAW_ARRAYS && g_comb_invalid ? nv_nsource_state_invalid() : nv_method_value_error(method, d);
}

void pgraph_trap(uint subch, uint method, uint d, uint nsource) {
    gpu.data[CTL_TRAP_PENDING] = nsource;
    gpu.data[CTL_TRAP_ADDR] = method | (subch << 16);
    gpu.data[CTL_TRAP_DATA] = d;
    stall = 2u;
    prefetch = true;
}

// Software method: NO_OPERATION with a parameter traps (NOTIFICATION).  An
// image blit the surface format refuses traps instead of running
// (nv2a_method_error.glsl).
void method_done(bool tail, bool kelvin, uint subch, uint method, uint d) {
    if (!kelvin && method == NV09F_SIZE && g_cls[subch] == NV15_IMAGE_BLIT) {
        uint ns = nv_blit_format_error(s2d(BLT_OP), s2d(S2D_FORMAT));
        if (ns != 0u) { pgraph_trap(subch, method, d, ns); return; }
    }
    if (tail) process_method_tail(subch, method, d);
    if (kelvin && method == NV097_NO_OPERATION && d != 0u) pgraph_trap(subch, method, d, nv_nsource_notification());
}

void parse_begin() {
    for (uint i = 0u; i < 8u; i++) {
        g_cls[i] = gpu.data[CTL_SUBCHAN_CLASS + i];
        if (g_cls[i] == 0u || g_cls[i] == NV20_KELVIN_PRIMITIVE) g_kelvin |= 1u << i;
    }
    g_dma_limit = gpu.data[CTL_DMA_LIMIT];
    g_write_check = NV_TEST(gpu.data[CTL_PGRAPH_DEBUG_7], NV_PGRAPH_DEBUG_7_WRITE_CHECK);
    comb_check();
    g_dirty_floor = gpu.data[CTL_DIRTY_COUNT];
#ifndef NV2A_CPP
    zpass_resolve();   // (the previous batch's report list)
#endif
    get  = gpu.data[CTL_DMA_GET];
    put  = gpu.data[CTL_DMA_PUT];
    base = gpu.data[CTL_DMA_BASE];
    pb_base = base;
    subr = gpu.data[CTL_SUBROUTINE];
    pm   = gpu.data[CTL_PARTIAL_METHOD];
    pc   = gpu.data[CTL_PARTIAL_COUNT];
    g_data_shadow = gpu.data[CTL_DATA_SHADOW];
    vs_program_write_pos = gpu.data[CTL_VS_PROGRAM_POS];
    vs_const_write_pos   = gpu.data[CTL_VS_CONST_POS];
    batch_has_draws = false;
    batch_uses_zeta = false;
    batch_counts_zpass = false;
    batch_color_range = uvec2(0u);
    batch_zeta_range = uvec2(0u);
    gpu.data[CTL_DRAW_COUNT] = 0u;
    draw_counts_clear();
    gpu.data[CTL_S0_BATCH_END] = 0u;
    // A primitive left open by the previous dispatch keeps its vertices
    // (scratch / immediate records) where they are, and goes on there.
    uint carried = gpu.data[CTL_PENDING_KIND];
    if (carried == KIND_NONE || carried == KIND_ARRAYS) {
        gpu.data[CTL_IMM_COUNT] = 0u;
        gpu.data[CTL_SCRATCH_COUNT] = 0u;
    }
    // An immediate strip or fan drawn in parts (immediate_vertex_now()):
    // the next part starts with the vertices it goes on from.
    uint imm_carry = gpu.data[CTL_IMM_CARRY];
    if (imm_carry != 0u) {
        gpu.data[CTL_IMM_CARRY] = 0u;
        if (carried == KIND_NONE && pg_read(NV097_SET_BEGIN_END) != 0u) {
            uint k = (imm_carry >> 16) != 0u ? 2u : 1u;
            for (uint i = 0u; i < k; i++) {
                uint src = ((imm_carry >> (16u * i)) & 0xFFFFu) - 1u;
                for (uint w = 0u; w < 64u; w++) gpu.data[IMMEDIATE_DW + i * 64u + w] = gpu.data[IMMEDIATE_DW + src * 64u + w];
                imm_edge_store(i, ((gpu.data[IMM_EDGE_DW + src / 32u] >> (src % 32u)) & 1u) != 0u);
            }
            // (A line loop's first vertex, record 0, is not part of the draw.)
            uint loop = gpu.data[CTL_IMM_LOOP];
            gpu.data[CTL_IMM_COUNT] = k;
            gpu.data[CTL_PENDING_KIND] = KIND_IMMEDIATE;
            gpu.data[CTL_PENDING_FIRST] = loop;
            gpu.data[CTL_PENDING_COUNT] = k - loop;
        }
    }
    gpu.data[CTL_VSTATE_COUNT] = 0u;
    gpu.data[CTL_CXT_COUNT] = 0u;
    g_vstate_count = 0u;
    vstate_regs_dirty = true;
    carry_begin_dispatch();
    vstate_consts_dirty = true;
    g_vconst_dirty_pages = (1u << VCONST_PAGES) - 1u;
    g_vpage_count = 0u;
    g_vprog_count = 0u;
    vprog_dirty = true;
    gpu.data[CTL_CLEAR + 0u] = 0u;   // no clear pending
    gpu.data[CTL_CLEAR + 1u] = 0u;
    gpu.data[CTL_CLEAR + 2u] = 0u;
    gpu.data[CTL_CLEAR + 3u] = 1u;

    // 2 = trapped, 3 = flip stall, 4 = pusher error (CTL_DMA_ERROR; a trap
    // pending in front of the error stays the stop, the error is reported
    // all the same).
    stall = 0u;
    gpu.data[CTL_DMA_ERROR] = 0u;
    // A trap or flip stall from an earlier dispatch of this render: wait
    // for the CPU (it re-runs the pusher once it is resolved).
    if (gpu.data[CTL_TRAP_PENDING] != 0u) stall = 2u;
    budget = stall != 0u ? 0u : 1u << 22;   // dwords per dispatch
    // After a trap the pusher only fetches, into CACHE1 (see
    // PfifoControlBlock::cache1); before that, CACHE1 is executed first.
    prefetch = false;
    qhead = gpu.data[CTL_CACHE1_HEAD]; qcount = gpu.data[CTL_CACHE1_COUNT];
#ifdef NV2A_CPP
    // The lag model: a kick while the pusher waits at a trap only fetches
    // on into CACHE1 (Nv2aCpuPusher::trap_fill).
    if (cpp_trap_fill) { stall = 2u; prefetch = true; }
#endif
    // CTL_LOOP_BUDGET (CPU -> GPU, 0 = none): llvmpipe ends every loop of
    // an invocation once 65535 loop iterations have run in all, wherever it
    // is; the dispatch must end cleanly, between methods, before that (a
    // reserve covers one method and the end of the dispatch).
    loop_budget = gpu.data[CTL_LOOP_BUDGET];
    // The budget is for the walk: the dispatch's set-up (main(): the shared
    // memory loads and stores, the copy and class tables; ~8 k iterations
    // with one lane, as on llvmpipe) comes on top, or a small budget (the
    // renderer's minimum is 4096) would never parse a method.
    if (loop_budget != 0u) loop_budget += g_work;
}

// Parse until the end of the batch (false), or until a method pass queued
// cooperative copies (true: call again after them).
bool parse_run() { PROF_ZONE(PC_WALK);
    // (A method's pass 1 left for after the copies runs first, at the loop's
    // one pass 1 site: the compiler inlines every call, and a second site
    // would double the largest part of the shader.)
    bool resume = r_pending;
    r_pending = false;
    while (resume || (budget > 0u && (loop_budget == 0u || g_work < loop_budget))) {
        uint method = r_method, subch = r_subch, d = r_d, addr = r_addr, r = 2u;
        bool kelvin = r_kelvin;
        bool begin_end = resume && kelvin && method == NV097_SET_BEGIN_END;
        if (!resume) {
            g_work++;
            // The next method: from CACHE1, or a data dword of the push buffer.
            bool queued = !prefetch && qcount != 0u;
            if (queued) {
                uint e = CTL_CACHE1 + qhead * 3u;
                method = gpu.data[e] & NV_DMA_CMD_METHOD_OFFSET;
                subch  = NV_GET(gpu.data[e], NV_DMA_CMD_SUBCHANNEL);
                d      = gpu.data[e + 1u];
                addr   = gpu.data[e + 2u];
            } else {
                if (prefetch && qcount == CACHE1_DEPTH) break;
                // The push buffer DMA object bounds GET (a derailed pusher faults
                // instead of walking through memory).
                if (get > g_dma_limit) { if (stall != 2u) stall = 4u; gpu.data[CTL_DMA_ERROR] = DMA_ERROR_MEM_FAULT; gpu.data[CTL_ERROR] += 1u; break; }
                if (pc == 0u) {
                    if (get == put) break;
                    uint hdr = pb_read(get);
                    get += 4u;
                    PROF_COUNT(dw[PD_HEADER]++);
                    budget--;
                    if (hdr == 0u) { pm = 0u; continue; }                       // NOP (a header of no methods)
                    if ((hdr & NV_DMA_CMD_OLD_JUMP_MASK) == NV_DMA_CMD_OLD_JUMP) {
                        gpu.data[CTL_JMP_SHADOW] = get; get = hdr & NV_DMA_CMD_OLD_JUMP_ADDRESS; gpu.data[CTL_S0_JUMPS] += 1u; continue;
                    }
                    if (NV_IS(hdr, NV_DMA_CMD_TYPE, JUMP)) {
                        gpu.data[CTL_JMP_SHADOW] = get; get = hdr & NV_DMA_CMD_JUMP_ADDRESS; gpu.data[CTL_S0_JUMPS] += 1u; continue;
                    }
                    if (NV_IS(hdr, NV_DMA_CMD_TYPE, CALL)) {
                        gpu.data[CTL_S0_CALLS] += 1u;
                        // (Titles end a subroutine with a JUMP, RETURN not working on
                        // NV2A, and clear DMA_SUBROUTINE themselves before the next
                        // CALL.)  A CALL while one is active stores its return
                        // address but does not jump: GET stays past it (see
                        // nv2a_fetch.hpp).
                        bool in_call = (subr & NV_PFIFO_CACHE1_DMA_SUBROUTINE_STATE) != 0u;
                        subr = (get & NV_PFIFO_CACHE1_DMA_SUBROUTINE_RETURN_OFFSET) | NV_PFIFO_CACHE1_DMA_SUBROUTINE_STATE;
                        if (in_call) { if (stall != 2u) stall = 4u; gpu.data[CTL_DMA_ERROR] = DMA_ERROR_CALL_SUBR_ACTIVE; gpu.data[CTL_ERROR] += 1u; break; }
                        get = hdr & NV_DMA_CMD_JUMP_ADDRESS;
                        continue;
                    }
                    if (hdr == NV_DMA_CMD_RETURN) {
                        gpu.data[CTL_S0_RETURNS] += 1u;
                        // Without an active CALL: GET moves one more word on (see nv2a_fetch.hpp).
                        if ((subr & NV_PFIFO_CACHE1_DMA_SUBROUTINE_STATE) == 0u) { get += 4u; if (stall != 2u) stall = 4u; gpu.data[CTL_DMA_ERROR] = DMA_ERROR_RET_SUBR_INACTIVE; gpu.data[CTL_ERROR] += 1u; break; }
                        get = subr & NV_PFIFO_CACHE1_DMA_SUBROUTINE_RETURN_OFFSET; subr = 0u;
                        continue;
                    }
                    uint masked = hdr & NV_DMA_CMD_METHODS_MASK;
                    if (masked != 0u && masked != NV_DMA_CMD_NON_INCREASING) { get -= 4u; if (stall != 2u) stall = 4u; gpu.data[CTL_DMA_ERROR] = DMA_ERROR_INVALID_CMD; gpu.data[CTL_ERROR] += 1u; break; }
                    pm = hdr;
                    pc = NV_GET(hdr, NV_DMA_CMD_COUNT);
                    continue;
                }
                method = pm & NV_DMA_CMD_METHOD_OFFSET;
                subch  = NV_GET(pm, NV_DMA_CMD_SUBCHANNEL);
                // Fast path: the rest of an index / inline-vertex run that
                // extends the pending draw goes to the vertex scratch in one
                // loop (what process_method -> scratch_append does per dword;
                // these methods never end a batch).  Most method dwords of a
                // frame are such runs.
                if (!prefetch && (pm & NV_DMA_CMD_NON_INCREASING) != 0u &&
                    (method == NV097_ARRAY_ELEMENT16 || method == NV097_ARRAY_ELEMENT32 ||
                     method == NV097_INLINE_ARRAY)) {
                    uint fcls = g_cls[subch];
                    uint kind = method == NV097_INLINE_ARRAY ? KIND_INLINE : KIND_INDEXED;
                    uint per = method == NV097_ARRAY_ELEMENT16 ? 2u : 1u;
                    uint pos = gpu.data[CTL_SCRATCH_COUNT];
                    if ((fcls == 0u || fcls == NV20_KELVIN_PRIMITIVE) && gpu.data[CTL_PENDING_KIND] == kind &&
                        gpu.data[CTL_PENDING_FIRST] + gpu.data[CTL_PENDING_COUNT] == pos) {
                        uint n = min(pc, budget);
                        if (put > get) n = min(n, (put - get) / 4u);
                        n = min(n, (MAX_SCRATCH - min(pos, MAX_SCRATCH)) / per);
                        uint lim = g_dma_limit;
                        n = get <= lim ? min(n, (lim - get) / 4u + 1u) : 0u;
                        if (loop_budget != 0u) n = min(n, max(loop_budget - min(g_work, loop_budget), 1u));
                        if (n > 0u) {
                            PROF_ZONE(PC_PAYLOAD);
                            PROF_COUNT(dw[PD_PAYLOAD] += n);
                            g_work += n;
                            uint mn = gpu.data[CTL_PENDING_MIN_INDEX], mx = gpu.data[CTL_PENDING_MAX_INDEX];
#ifdef PB_PAYLOAD_COPY
                            PB_PAYLOAD_COPY(base, get, n, per, SCRATCH_DW + pos, mn, mx);   // (the C++ build: in bulk)
#else
                            [[dont_unroll]] for (uint i = 0u; i < n; i++) {
                                uint v = PB_FETCH32(base, get + i * 4u);
                                if (per == 2u) {
                                    gpu.data[SCRATCH_DW + pos + 2u * i]      = NV_GET(v, NV097_ARRAY_ELEMENT16_VERTEX0);
                                    gpu.data[SCRATCH_DW + pos + 2u * i + 1u] = NV_GET(v, NV097_ARRAY_ELEMENT16_VERTEX1);
                                    mn = min(mn, min(NV_GET(v, NV097_ARRAY_ELEMENT16_VERTEX0), NV_GET(v, NV097_ARRAY_ELEMENT16_VERTEX1)));
                                    mx = max(mx, max(NV_GET(v, NV097_ARRAY_ELEMENT16_VERTEX0), NV_GET(v, NV097_ARRAY_ELEMENT16_VERTEX1)));
                                } else {
                                    gpu.data[SCRATCH_DW + pos + i] = v;
                                    mn = min(mn, v);
                                    mx = max(mx, v);
                                }
                            }
#endif
                            gpu.data[CTL_PENDING_MIN_INDEX] = mn;
                            gpu.data[CTL_PENDING_MAX_INDEX] = mx;
                            g_data_shadow = PB_FETCH32(base, get + (n - 1u) * 4u);
                            get += 4u * n;
                            pc -= n;
                            budget -= n;
                            gpu.data[CTL_SCRATCH_COUNT] = pos + n * per;
                            gpu.data[CTL_PENDING_COUNT] += n * per;
                            g_stat_methods += n;
                            continue;
                        }
                    }
                }
                d      = pb_read(get);
                addr   = (base + get) & ram_mask();
                g_data_shadow = d;
            }
            kelvin = ((g_kelvin >> subch) & 1u) != 0u;
            // The fast path (nv2a_method_code.glsl, from MC_FAST on): most Kelvin
            // methods of a frame only store their register or extend the pending
            // DRAW_ARRAYS range, and the general path (process_method(),
            // kelvin_method()) cost them ~10 times what they need on an Intel Xe.
            uint me = method_entry(method);   // (one load: the code and the slot)
            uint mc = !prefetch && kelvin ? me >> MC_SHIFT : MC_GENERAL;
            bool start = false;
            if (mc == MC_DRAW_ARRAYS && (g_comb_invalid || nv_draw_arrays_error(d) != 0u)) {
                mc = MC_CHECKED;   // (a start index or a combiner state the hardware refuses: a method error, below)
            } else if (mc == MC_DRAW_ARRAYS) {
                // Extends the pending range, or starts one when none is pending
                // (else the general path flushes the pending draw first).
                uint pk = gpu.data[CTL_PENDING_KIND];
                start = pk == KIND_NONE;
                if (!start && (pk != KIND_ARRAYS ||
                               gpu.data[CTL_PENDING_FIRST] + gpu.data[CTL_PENDING_COUNT] != NV_GET(d, NV097_DRAW_ARRAYS_START_INDEX)))
                    mc = MC_GENERAL;
            }
            if (mc >= MC_FAST) {
                PROF_ZONE(PC_DECODE);
                PROF_COUNT(dw[PD_STATE]++);
                // ends_batch() for these: only when the vertex state versions
                // run out.
                if (batch_has_draws) {
                    uint n = g_vstate_count;
                    if ((n & 0xFFFFu) >= MAX_VSTATE - 1u || (n >> 16) >= MAX_VSTATE - 1u) {
                        gpu.data[CTL_S0_BATCH_END] = BE_VSTATE;
                        break;
                    }
                }
                budget--;
                if (queued) {
                    qhead = (qhead + 1u) % CACHE1_DEPTH;
                    qcount--;
                } else {
                    get += 4u;
                    pc--;
                    if ((pm & NV_DMA_CMD_NON_INCREASING) == 0u) pm = (pm & ~NV_DMA_CMD_METHOD_OFFSET) | ((method + 4u) & NV_DMA_CMD_METHOD_OFFSET);
                }
                g_work += 64u;
                g_stat_methods++;
                if (mc == MC_DRAW_ARRAYS) {
                    if (start) {
                        gpu.data[CTL_PENDING_KIND]  = KIND_ARRAYS;
                        gpu.data[CTL_PENDING_FIRST] = NV_GET(d, NV097_DRAW_ARRAYS_START_INDEX);
                        gpu.data[CTL_PENDING_COUNT] = NV_GET(d, NV097_DRAW_ARRAYS_COUNT) + 1u;
                    } else {
                        gpu.data[CTL_PENDING_COUNT] += NV_GET(d, NV097_DRAW_ARRAYS_COUNT) + 1u;
                    }
                } else if (mc == MC_CHECKED && checked_error(method, d) != 0u) {
                    pgraph_trap(subch, method, d, checked_error(method, d));   // (refused: not stored)
                } else if (mc != MC_DEPTH_FUNC || (d >= NV097_SET_DEPTH_FUNC_V_NEVER && d <= NV097_SET_DEPTH_FUNC_V_ALWAYS)) {
                    // (a depth function outside NEVER..ALWAYS is ignored: the old one stays)
                    uint slot = me & MC_SLOT_MASK;
                    if (mc >= MC_VERSIONED && pg_slot(slot) != d) vstate_regs_dirty = true;
                    pg_write_at(slot, method, d);
                }
                continue;
            }
            if (!prefetch) {
                if (ends_batch(subch, method, d)) break;
                if (kelvin && method == NV097_FLIP_STALL && flip_stalled()) {
                    stall = 3u;
#ifdef NV2A_CPP
                    // The lag model's fill at a flip stall (Nv2aCpuPusher::
                    // flip_fill): FLIP_STALL and what follows go into CACHE1
                    // as behind a trap, FLIP_STALL first.
                    if (cpp_flip_fill) { prefetch = true; continue; }
#endif
                    break;
                }
            }
            budget--;
            if (queued) {
                qhead = (qhead + 1u) % CACHE1_DEPTH;
                qcount--;
            } else {
                get += 4u;
                pc--;
                if ((pm & NV_DMA_CMD_NON_INCREASING) == 0u)   // increasing methods advance
                    pm = (pm & ~NV_DMA_CMD_METHOD_OFFSET) | ((method + 4u) & NV_DMA_CMD_METHOD_OFFSET);
                if (prefetch) {
                    uint e = CTL_CACHE1 + ((qhead + qcount) % CACHE1_DEPTH) * 3u;
                    gpu.data[e] = method | NV_FIELD(NV_DMA_CMD_SUBCHANNEL, subch);
                    gpu.data[e + 1u] = d;
                    gpu.data[e + 2u] = addr;
                    qcount++;
                    continue;
                }
            }
#ifdef NV2A_CPP
            if (kelvin && (method == NV097_SET_BEGIN_PATCH0 || method == NV097_SET_END_PATCH)) {
                // The evaluator's primitive (see "The evaluator"): BEGIN_PATCH0
                // opens TRIANGLES, END_PATCH closes it, as SET_BEGIN_END does.
                pg_write(method, d);
                if (method == NV097_SET_BEGIN_PATCH0) {
                    gpu.data[CTL_EVAL] = 0u; gpu.data[CTL_EVAL + 2u] = 0u;
                    gpu.data[CTL_EVAL + 4u] = 0u; gpu.data[CTL_EVAL + 5u] = 0u;
                }
                g_stat_methods++;
                flush_pending();
                uint be = method == NV097_SET_BEGIN_PATCH0 ? 5u : 0u;
                if (g_copies_pending) {
                    r_pending = true;
                    r_subch = subch; r_method = NV097_SET_BEGIN_END; r_d = be; r_addr = addr; r_kelvin = kelvin;
                    return true;
                }
                begin_end_pass1(be);
                continue;
            }
#endif
            // A BEGIN while a primitive is open is ignored: the open one goes
            // on, its vertices and the following ones form one primitive of
            // its type up to the END (Degenerate_begin_end BeginWithoutEnd:
            // TRIANGLES begun twice more, then QUADS, draws triangles).
            if (kelvin && method == NV097_SET_BEGIN_END && d != 0u && pg_read(NV097_SET_BEGIN_END) != 0u) {
                g_stat_methods++;
                continue;
            }
            if (kelvin && method == NV097_SET_BEGIN_END) {
                // process_method() for it: the pending draw is flushed (pass 0).
                PROF_ZONE(PC_DECODE);
                PROF_COUNT(dw[PD_STATE]++);
                g_work += 64u;
                g_stat_methods++;
                flush_pending();
                if (g_copies_pending) {
                    r_pending = true;
                    r_subch = subch; r_method = method; r_d = d; r_addr = addr; r_kelvin = kelvin;
                    return true;
                }
                begin_end_pass1(d);
                continue;   // (method_done() has nothing to do for it)
            }
            // A vertex of a draw that writes nothing, a clear the colour
            // surface refuses, a surface pitch that is not a multiple of 64
            // and a reversed window clip trap instead of running
            // (nv2a_method_error.glsl).
            if (g_write_check && kelvin && nv_vertex_word(method) && pg_read(NV097_SET_BEGIN_END) != 0u) {
                uint ns = nv_write_nothing_error(gpu.data[CTL_PGRAPH_DEBUG_7], pg_read(NV097_SET_COLOR_MASK),
                                                 pg_read(NV097_SET_DEPTH_TEST_ENABLE), pg_read(NV097_SET_STENCIL_TEST_ENABLE));
                if (ns != 0u) {
                    g_stat_methods++;
                    pgraph_trap(subch, method, d, ns);
                    continue;
                }
            }
            if (kelvin && (method == NV097_CLEAR_SURFACE || method == NV097_SET_SURFACE_PITCH ||
                           method - NV097_SET_WINDOW_CLIP_HORIZONTAL < NV097_SET_WINDOW_CLIP_VERTICAL - NV097_SET_WINDOW_CLIP_HORIZONTAL)) {
                uint ns = method == NV097_CLEAR_SURFACE ? nv_clear_format_error(pg_read(NV097_SET_SURFACE_FORMAT), d)
                                                        : nv_method_value_error(method, d);
                if (ns != 0u) {
                    g_stat_methods++;
                    pgraph_trap(subch, method, d, ns);
                    continue;
                }
            }
            PROF_METHOD(kelvin, method);
            r = process_method(subch, method, d, addr);
            if (r == 2u && g_copies_pending) {
                r_pending = true;
                r_subch = subch; r_method = method; r_d = d; r_addr = addr; r_kelvin = kelvin;
                return true;
            }
        }
        resume = false;
        if (begin_end) begin_end_pass1(d);
        else if (r == 2u) process_method_pass1(subch, method, d, addr);
        method_done(r != 0u, kelvin, subch, method, d);
        if (g_copies_pending) return true;
    }
    return false;
}

// End of the dispatch, part 1: a closed primitive's pending draw.
void parse_flush() {
    if (gpu.data[CTL_PENDING_KIND] != KIND_ARRAYS && pg_read(NV097_SET_BEGIN_END) == 0u) flush_pending();
}

// End of the dispatch, part 2 (after the copies of that draw).
void parse_end() {
    gpu.data[CTL_STAT_METHODS] += g_stat_methods;
    gpu.data[CTL_CACHE1_HEAD]  = qhead;
    gpu.data[CTL_CACHE1_COUNT] = qcount;

    // A primitive still open at the end of the dispatch (GET reached a PUT
    // the CPU set inside BEGIN/END, out of budget, a trap or stall) is
    // drawn by the dispatch that reaches its END: drawing the part seen so
    // far would cut a list mid-primitive and restart a strip, and where the
    // dispatch ends depends on when the CPU kicked the pusher.
    cxt_write_resolve();
    carry_resolve();
    attr_carry_resolve(0xFFFFu);

    gpu.data[CTL_DMA_GET]        = get;
    gpu.data[CTL_SUBROUTINE]     = subr;
    gpu.data[CTL_PARTIAL_METHOD] = pm;
    gpu.data[CTL_PARTIAL_COUNT]  = pc;
    gpu.data[CTL_DATA_SHADOW]    = g_data_shadow;
    gpu.data[CTL_VS_PROGRAM_POS] = vs_program_write_pos;
    gpu.data[CTL_VS_CONST_POS]   = vs_const_write_pos;
    gpu.data[CTL_STATUS]         = stall != 0u ? stall : (pc == 0u && get == put && qcount == 0u) ? 0u : 1u;
    if (gpu.data[CTL_STATUS] == 0u) gpu.data[CTL_CARRY_FLAGS] |= CARRY_IDLE;
    gpu.data[CTL_BATCH_HAS_DRAWS] = batch_has_draws ? 1u : 0u;

    // Surface passes for the batch: the colour surface its draws render to.
    uint format = pg_read(NV097_SET_SURFACE_FORMAT);
    uvec4 sr = surface_rect(format);
    uint w = sr.z, h = sr.w;
    uint color  = color_surface_addr();
    uint pitch  = NV_GET(pg_read(NV097_SET_SURFACE_PITCH), NV097_SET_SURFACE_PITCH_COLOR);
    gpu.data[CTL_BATCH_SURFACE + 0u] = color;
    gpu.data[CTL_BATCH_SURFACE + 1u] = pitch;
    gpu.data[CTL_BATCH_SURFACE + 2u] = format;
    gpu.data[CTL_BATCH_SURFACE + 3u] = sr.x;
    gpu.data[CTL_BATCH_SURFACE + 4u] = sr.y;
    gpu.data[CTL_BATCH_SURFACE + 5u] = sr.z - sr.x;
    gpu.data[CTL_BATCH_SURFACE + 6u] = sr.w - sr.y;
    uint fmt = NV_GET(format, NV097_SET_SURFACE_FORMAT_COLOR);
    bool drawable = batch_has_draws && w != 0u && h != 0u && pitch != 0u && fmt >= 1u && fmt <= 0xAu;
    gpu.data[CTL_DISPATCH + 0u] = drawable ? (w + 7u) / 8u : 0u;
    gpu.data[CTL_DISPATCH + 1u] = drawable ? (h + 7u) / 8u : 0u;
    gpu.data[CTL_DISPATCH + 2u] = 1u;
    uint zk = zeta_kind(format);
    uint zoff = zeta_surface_addr();
    uint zpitch = pitch_reg_zeta();
    bool zeta = drawable && batch_uses_zeta && zk != 0u && zpitch != 0u;
    gpu.data[CTL_BATCH_ZETA + 0u] = zoff;
    gpu.data[CTL_BATCH_ZETA + 1u] = zpitch;
    gpu.data[CTL_BATCH_ZETA + 2u] = zk;
    gpu.data[CTL_BATCH_ZETA + 3u] = zeta ? 1u : 0u;
    if (zeta) mark_surface_dirty(zoff, surface_bytes(format, sr, zpitch, zk == 1u ? 2u : 4u));
    if (drawable) {
        uint bpp = surface_color_bpp(fmt);
        gpu.data[CTL_STAT_BATCHES] += 1u;
        mark_surface_dirty(color, surface_bytes(format, sr, pitch, bpp));
    } else {
        gpu.data[CTL_DRAW_COUNT] = 0u;   // nothing to render onto
        draw_counts_clear();
    }
}

// Invocation 0 parses; at each yield all invocations do the queued copies.
// (The draw copies read only shared memory: a buffer barrier before them
// only for a 2D operation, which reads RAM the parser may have written.
// The one after them orders their writes before the parser's later reads;
// a 2D operation's RAM writes also drop the push buffer read-ahead.)
void sync_copies(uint lane) {
    if (lane == 0u && s_op2d != OP2D_NONE) memoryBarrierBuffer();
    memoryBarrierShared(); barrier();
    cooperative_copies(lane);
    memoryBarrierShared(); memoryBarrierBuffer(); barrier();
    if (lane == 0u) {
        if (s_op2d != OP2D_NONE) pb_ram_written();
        s_copy4_n = 0u; s_op2d = OP2D_NONE; g_copies_pending = false;
    }
}

void main() {
    uint lane = gl_LocalInvocationIndex;
    g_ram_mask = gpu.data[CTL_RAM_SIZE] - 1u;
#ifndef NV2A_CPP
    if (gpu.data[CTL_ZQ_RESOLVE] != 0u) {   // (the render's end: the report list only)
        if (lane == 0u) zpass_resolve();
        return;
    }
#endif
    for (uint i = lane; i < S_REGS; i += PARSE_LANES) s_reg[i] = gpu.data[s_reg_source(i)];
    g_work += (S_REGS + PARSE_LANES - 1u) / PARSE_LANES;
    method_code_init(lane);   // (its barriers order the loads)
    if (lane == 0u) {
        s_copy4_n = 0u;
        s_op2d = OP2D_NONE;
        parse_begin();
    }
    [[dont_unroll]] for (;;) {
        if (lane == 0u) s_done = parse_run() ? 0u : 1u;
        memoryBarrierShared(); barrier();
        bool done = s_done != 0u;
        sync_copies(lane);
        if (done) break;
    }
    if (lane == 0u) parse_flush();
    sync_copies(lane);
    if (lane == 0u) parse_end();
}
