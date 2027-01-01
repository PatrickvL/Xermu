// ---------------------------------------------------------------------------
// sha1.hpp — minimal SHA-1 and HMAC-SHA1 (the kernel's XcSHA / XcHMAC, and
// the EEPROM's security section).
// ---------------------------------------------------------------------------
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

// ---------- Minimal SHA-1 for Xbox crypto HLE (XcSHA / XcHMAC) ----------
namespace sha1_detail {
struct SHA1_CTX {
    uint32_t state[5];
    uint64_t count;
    uint8_t  buffer[64];
};

static inline uint32_t rol32(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

inline void sha1_transform(uint32_t state[5], const uint8_t block[64]) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i)
        w[i] = (uint32_t(block[i*4])<<24)|(uint32_t(block[i*4+1])<<16)|
               (uint32_t(block[i*4+2])<<8)|block[i*4+3];
    for (int i = 16; i < 80; ++i)
        w[i] = rol32(w[i-3]^w[i-8]^w[i-14]^w[i-16], 1);
    uint32_t a=state[0],b=state[1],c=state[2],d=state[3],e=state[4];
    for (int i = 0; i < 80; ++i) {
        uint32_t f, k;
        if (i<20)      { f=(b&c)|((~b)&d); k=0x5A827999; }
        else if (i<40) { f=b^c^d;           k=0x6ED9EBA1; }
        else if (i<60) { f=(b&c)|(b&d)|(c&d); k=0x8F1BBCDC; }
        else           { f=b^c^d;           k=0xCA62C1D6; }
        uint32_t t = rol32(a,5)+f+e+k+w[i];
        e=d; d=c; c=rol32(b,30); b=a; a=t;
    }
    state[0]+=a; state[1]+=b; state[2]+=c; state[3]+=d; state[4]+=e;
}

inline void sha1_init(SHA1_CTX* ctx) {
    ctx->state[0]=0x67452301; ctx->state[1]=0xEFCDAB89;
    ctx->state[2]=0x98BADCFE; ctx->state[3]=0x10325476;
    ctx->state[4]=0xC3D2E1F0; ctx->count=0;
}

inline void sha1_update(SHA1_CTX* ctx, const uint8_t* data, size_t len) {
    size_t idx = (size_t)(ctx->count & 63);
    ctx->count += len;
    for (size_t i = 0; i < len; ++i) {
        ctx->buffer[idx++] = data[i];
        if (idx == 64) { sha1_transform(ctx->state, ctx->buffer); idx = 0; }
    }
}

inline void sha1_final(SHA1_CTX* ctx, uint8_t digest[20]) {
    uint64_t bits = ctx->count * 8;
    uint8_t pad = 0x80;
    sha1_update(ctx, &pad, 1);
    pad = 0;
    while ((ctx->count & 63) != 56)
        sha1_update(ctx, &pad, 1);
    uint8_t len_be[8];
    for (int i = 7; i >= 0; --i) { len_be[i] = (uint8_t)(bits & 0xFF); bits >>= 8; }
    sha1_update(ctx, len_be, 8);
    for (int i = 0; i < 5; ++i) {
        digest[i*4+0] = (uint8_t)(ctx->state[i]>>24);
        digest[i*4+1] = (uint8_t)(ctx->state[i]>>16);
        digest[i*4+2] = (uint8_t)(ctx->state[i]>>8);
        digest[i*4+3] = (uint8_t)(ctx->state[i]);
    }
}

inline void hmac_sha1(const uint8_t* key, size_t key_len,
                      const uint8_t* data1, size_t data1_len,
                      const uint8_t* data2, size_t data2_len,
                      uint8_t digest[20]) {
    uint8_t k_pad[64];
    memset(k_pad, 0, 64);
    if (key_len > 64) {
        SHA1_CTX tmp; sha1_init(&tmp);
        sha1_update(&tmp, key, key_len);
        sha1_final(&tmp, k_pad);
    } else if (key_len) {
        memcpy(k_pad, key, key_len);
    }
    // ipad
    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; ++i) { ipad[i] = k_pad[i] ^ 0x36; opad[i] = k_pad[i] ^ 0x5C; }
    SHA1_CTX ctx;
    sha1_init(&ctx);
    sha1_update(&ctx, ipad, 64);
    if (data1 && data1_len) sha1_update(&ctx, data1, data1_len);
    if (data2 && data2_len) sha1_update(&ctx, data2, data2_len);
    uint8_t inner[20];
    sha1_final(&ctx, inner);
    sha1_init(&ctx);
    sha1_update(&ctx, opad, 64);
    sha1_update(&ctx, inner, 20);
    sha1_final(&ctx, digest);
}

// The SHA-1 of `n` bytes as lower-case hex.
inline std::string sha1_hex(const uint8_t* p, size_t n) {
    SHA1_CTX c;
    uint8_t d[20];
    sha1_init(&c);
    sha1_update(&c, p, n);
    sha1_final(&c, d);
    static const char* x = "0123456789abcdef";
    std::string s;
    for (uint8_t b : d) { s += x[b >> 4]; s += x[b & 15]; }
    return s;
}
} // namespace sha1_detail
