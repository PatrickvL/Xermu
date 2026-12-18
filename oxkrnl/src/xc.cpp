// SPDX-License-Identifier: GPL-2.0-or-later
//
// Crypto (Xc): SHA-1 and HMAC-SHA-1, as titles use them for save game and
// content signatures.  SHA-1 per FIPS 180-1, written from the standard.
// RC4, RSA and the key routines follow.
#include "kernel.h"

namespace {

// The layout of the retail kernel's 0x74-byte context (kernel test suite): 24
// bytes it never writes, the state, the byte count (high, low), the block buffer.
struct ShaContext {
    UCHAR unused[24];
    ULONG state[5];
    ULONG count_hi, count_lo;   // bytes
    UCHAR buffer[64];
};
static_assert(sizeof(ShaContext) == 0x74, "titles allocate an A_SHA_CTX of 0x74 bytes");

ULONG rol(ULONG v, int n) { return (v << n) | (v >> (32 - n)); }

void transform(ULONG state[5], const UCHAR block[64]) {
    ULONG w[80];
    for (int i = 0; i < 16; ++i)
        w[i] = (ULONG)block[4 * i] << 24 | (ULONG)block[4 * i + 1] << 16 | (ULONG)block[4 * i + 2] << 8 | block[4 * i + 3];
    for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    ULONG a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
    for (int i = 0; i < 80; ++i) {
        ULONG f, k;
        if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
        else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
        else { f = b ^ c ^ d; k = 0xCA62C1D6; }
        ULONG t = rol(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = rol(b, 30);
        b = a;
        a = t;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
}

void sha_init(ShaContext* c) {
    c->state[0] = 0x67452301;
    c->state[1] = 0xEFCDAB89;
    c->state[2] = 0x98BADCFE;
    c->state[3] = 0x10325476;
    c->state[4] = 0xC3D2E1F0;
    c->count_lo = c->count_hi = 0;
}

void sha_update(ShaContext* c, const UCHAR* data, ULONG len) {
    ULONG used = c->count_lo & 63;
    ULONG lo = c->count_lo + len;
    if (lo < c->count_lo) ++c->count_hi;
    c->count_lo = lo;
    while (len) {
        ULONG n = 64 - used < len ? 64 - used : len;
        memcpy(c->buffer + used, data, n);
        used += n;
        data += n;
        len -= n;
        if (used == 64) {
            transform(c->state, c->buffer);
            used = 0;
        }
    }
}

void sha_final(ShaContext* c, UCHAR digest[20]) {
    ULONG hi = (c->count_hi << 3) | (c->count_lo >> 29), lo = c->count_lo << 3;   // bits
    UCHAR pad = 0x80;
    sha_update(c, &pad, 1);
    UCHAR zero = 0;
    while ((c->count_lo & 63) != 56) sha_update(c, &zero, 1);
    UCHAR len[8] = {(UCHAR)(hi >> 24), (UCHAR)(hi >> 16), (UCHAR)(hi >> 8), (UCHAR)hi,
                    (UCHAR)(lo >> 24), (UCHAR)(lo >> 16), (UCHAR)(lo >> 8), (UCHAR)lo};
    sha_update(c, len, 8);
    for (int i = 0; i < 5; ++i) {
        digest[4 * i] = (UCHAR)(c->state[i] >> 24);
        digest[4 * i + 1] = (UCHAR)(c->state[i] >> 16);
        digest[4 * i + 2] = (UCHAR)(c->state[i] >> 8);
        digest[4 * i + 3] = (UCHAR)c->state[i];
    }
    sha_init(c);   // the retail kernel leaves the context initialized again
}

}  // namespace

extern "C" VOID XBOXAPI XcDefaultSHAInit(UCHAR* context) { sha_init(reinterpret_cast<ShaContext*>(context)); }

extern "C" VOID XBOXAPI XcDefaultSHAUpdate(UCHAR* context, const UCHAR* input, ULONG length) {
    sha_update(reinterpret_cast<ShaContext*>(context), input, length);
}

extern "C" VOID XBOXAPI XcDefaultSHAFinal(UCHAR* context, UCHAR* digest) {
    sha_final(reinterpret_cast<ShaContext*>(context), digest);
}

// HMAC-SHA-1 of data1 || data2 (RFC 2104); keys longer than 64 bytes are
// used up to 64 bytes, as the original kernel does.
extern "C" VOID XBOXAPI XcDefaultHMAC(const UCHAR* key, ULONG key_length, const UCHAR* data1, ULONG length1,
                               const UCHAR* data2, ULONG length2, UCHAR* digest) {
    UCHAR k[64] = {};
    memcpy(k, key, key_length > 64 ? 64 : key_length);
    UCHAR pad[64];
    ShaContext c;
    for (int i = 0; i < 64; ++i) pad[i] = (UCHAR)(k[i] ^ 0x36);
    sha_init(&c);
    sha_update(&c, pad, 64);
    if (data1) sha_update(&c, data1, length1);
    if (data2) sha_update(&c, data2, length2);
    UCHAR inner[20];
    sha_final(&c, inner);
    for (int i = 0; i < 64; ++i) pad[i] = (UCHAR)(k[i] ^ 0x5C);
    sha_init(&c);
    sha_update(&c, pad, 64);
    sha_update(&c, inner, 20);
    sha_final(&c, digest);
}
