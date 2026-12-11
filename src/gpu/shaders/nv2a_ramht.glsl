// ---------------------------------------------------------------------------
// nv2a_ramht.glsl — RAMHT, the object handle hash table PFIFO_RAMHT points
// at.  Shared source: the parser (pushbuf_parse.glsl, GPU and CPU builds),
// the stop-point scanner (nv2a_fetch.hpp) and the interpreter (nv2a.hpp,
// through nv2a_ramht.hpp).  GLSL and C++: needs only `uint`.
//
// PFIFO_RAMHT: base address [8:4] in 4 KB units, size [17:16] (4 KB << n),
// search length [25:24] (16 entries << n).  An entry is 8 bytes: the handle,
// then the context: instance / 16 [15:0], engine [17:16], channel [28:24],
// valid [31].
//
// The hash, as nxbx and xemu compute it and as pbkit (nxdk) inserts with:
// the handle XOR-folded in pieces of log2(table bytes) - 1 bits, then XOR
// the channel << (bits - 4).  (Direct3D's and pbkit's handles are below 512,
// so they hash to themselves.)  A lookup starts at that entry and goes on
// through at most `search length` entries, wrapping in the table: pbkit
// sets the length to 128.  The probing past the first entry is not tested
// on hardware.
//
// The parsers' copy of the register (CTL_RAMHT, nv2a_fetch's Env::ramht)
// carries CACHE1_PUSH1's channel in its spare bits [31:27].
// ---------------------------------------------------------------------------
#ifndef NV2A_RAMHT_FN
#define NV2A_RAMHT_FN
#endif

NV2A_RAMHT_FN uint nv_ramht_base(uint reg)   { return (reg & 0x1F0u) << 8; }
NV2A_RAMHT_FN uint nv_ramht_size(uint reg)   { return 0x1000u << ((reg >> 16) & 3u); }
NV2A_RAMHT_FN uint nv_ramht_search(uint reg) { return 16u << ((reg >> 24) & 3u); }
NV2A_RAMHT_FN uint nv_ramht_chid(uint reg)   { return reg >> 27; }

// The byte offset in the table of the first entry a lookup reads.
NV2A_RAMHT_FN uint nv_ramht_first(uint reg, uint handle) {
    uint bits = 11u + ((reg >> 16) & 3u);
    uint h = 0u;
    for (; handle != 0u; handle >>= bits) h ^= handle & ((1u << bits) - 1u);
    h ^= nv_ramht_chid(reg) << (bits - 4u);
    return (h * 8u) & (nv_ramht_size(reg) - 1u);
}

// An entry's context names an object for the looking-up channel.
NV2A_RAMHT_FN bool nv_ramht_valid(uint reg, uint ctx) {
    return (ctx & 0x80000000u) != 0u && ((ctx >> 24) & 0x1Fu) == nv_ramht_chid(reg);
}
