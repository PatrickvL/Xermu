#pragma once
// ---------------------------------------------------------------------------
// hle_des.hpp — DES and triple DES for the HLE kernel's XcKeyTable,
// XcBlockCrypt and XcBlockCryptCBC (the network stack's console-to-console
// encryption).  DES per FIPS 46-3, CBC per FIPS 81.
//
// Facts from the Xbox kernel test suite (github.com/Cxbx-Reloaded/
// xbox_kernel_test_suite), which records a console's results:
//   - a key table holds the 16 round keys of a DES key, 8 bytes each (128
//     bytes); triple DES holds three, from three 8-byte keys (384 bytes);
//   - the round key bits sit in the 8 bytes as ROUND_BIT says (matched by
//     the suite's key table hashes);
//   - triple DES is encrypt-decrypt-encrypt and encrypts only for dwOp 1
//     (any other value decrypts); single DES encrypts for any nonzero dwOp;
//   - CBC encrypts only for dwOp 1 and takes a partial last block whole.
// ---------------------------------------------------------------------------
#include <cstdint>
#include <cstring>

namespace xbe::xc_des {

// Bit positions count from 1 at the most significant bit, as FIPS 46-3 does.
inline constexpr uint8_t IP[64] = {58, 50, 42, 34, 26, 18, 10, 2, 60, 52, 44, 36, 28, 20, 12, 4,
                                   62, 54, 46, 38, 30, 22, 14, 6, 64, 56, 48, 40, 32, 24, 16, 8,
                                   57, 49, 41, 33, 25, 17, 9,  1, 59, 51, 43, 35, 27, 19, 11, 3,
                                   61, 53, 45, 37, 29, 21, 13, 5, 63, 55, 47, 39, 31, 23, 15, 7};
inline constexpr uint8_t IP_INV[64] = {40, 8, 48, 16, 56, 24, 64, 32, 39, 7, 47, 15, 55, 23, 63, 31,
                                       38, 6, 46, 14, 54, 22, 62, 30, 37, 5, 45, 13, 53, 21, 61, 29,
                                       36, 4, 44, 12, 52, 20, 60, 28, 35, 3, 43, 11, 51, 19, 59, 27,
                                       34, 2, 42, 10, 50, 18, 58, 26, 33, 1, 41, 9,  49, 17, 57, 25};
inline constexpr uint8_t E[48] = {32, 1,  2,  3,  4,  5,  4,  5,  6,  7,  8,  9,  8,  9,  10, 11,
                                  12, 13, 12, 13, 14, 15, 16, 17, 16, 17, 18, 19, 20, 21, 20, 21,
                                  22, 23, 24, 25, 24, 25, 26, 27, 28, 29, 28, 29, 30, 31, 32, 1};
inline constexpr uint8_t P[32] = {16, 7, 20, 21, 29, 12, 28, 17, 1,  15, 23, 26, 5,  18, 31, 10,
                                  2,  8, 24, 14, 32, 27, 3,  9,  19, 13, 30, 6,  22, 11, 4,  25};
inline constexpr uint8_t PC1[56] = {57, 49, 41, 33, 25, 17, 9,  1,  58, 50, 42, 34, 26, 18,
                                    10, 2,  59, 51, 43, 35, 27, 19, 11, 3,  60, 52, 44, 36,
                                    63, 55, 47, 39, 31, 23, 15, 7,  62, 54, 46, 38, 30, 22,
                                    14, 6,  61, 53, 45, 37, 29, 21, 13, 5,  28, 20, 12, 4};
inline constexpr uint8_t PC2[48] = {14, 17, 11, 24, 1,  5,  3,  28, 15, 6,  21, 10, 23, 19, 12, 4,
                                    26, 8,  16, 7,  27, 20, 13, 2,  41, 52, 31, 37, 47, 55, 30, 40,
                                    51, 45, 33, 48, 44, 49, 39, 56, 34, 53, 46, 42, 50, 36, 29, 32};
inline constexpr uint8_t ROTATIONS[16] = {1, 1, 2, 2, 2, 2, 2, 2, 1, 2, 2, 2, 2, 2, 2, 1};
// S[s][row][column]
inline constexpr uint8_t S[8][4][16] = {
    {{14, 4, 13, 1, 2, 15, 11, 8, 3, 10, 6, 12, 5, 9, 0, 7},
     {0, 15, 7, 4, 14, 2, 13, 1, 10, 6, 12, 11, 9, 5, 3, 8},
     {4, 1, 14, 8, 13, 6, 2, 11, 15, 12, 9, 7, 3, 10, 5, 0},
     {15, 12, 8, 2, 4, 9, 1, 7, 5, 11, 3, 14, 10, 0, 6, 13}},
    {{15, 1, 8, 14, 6, 11, 3, 4, 9, 7, 2, 13, 12, 0, 5, 10},
     {3, 13, 4, 7, 15, 2, 8, 14, 12, 0, 1, 10, 6, 9, 11, 5},
     {0, 14, 7, 11, 10, 4, 13, 1, 5, 8, 12, 6, 9, 3, 2, 15},
     {13, 8, 10, 1, 3, 15, 4, 2, 11, 6, 7, 12, 0, 5, 14, 9}},
    {{10, 0, 9, 14, 6, 3, 15, 5, 1, 13, 12, 7, 11, 4, 2, 8},
     {13, 7, 0, 9, 3, 4, 6, 10, 2, 8, 5, 14, 12, 11, 15, 1},
     {13, 6, 4, 9, 8, 15, 3, 0, 11, 1, 2, 12, 5, 10, 14, 7},
     {1, 10, 13, 0, 6, 9, 8, 7, 4, 15, 14, 3, 11, 5, 2, 12}},
    {{7, 13, 14, 3, 0, 6, 9, 10, 1, 2, 8, 5, 11, 12, 4, 15},
     {13, 8, 11, 5, 6, 15, 0, 3, 4, 7, 2, 12, 1, 10, 14, 9},
     {10, 6, 9, 0, 12, 11, 7, 13, 15, 1, 3, 14, 5, 2, 8, 4},
     {3, 15, 0, 6, 10, 1, 13, 8, 9, 4, 5, 11, 12, 7, 2, 14}},
    {{2, 12, 4, 1, 7, 10, 11, 6, 8, 5, 3, 15, 13, 0, 14, 9},
     {14, 11, 2, 12, 4, 7, 13, 1, 5, 0, 15, 10, 3, 9, 8, 6},
     {4, 2, 1, 11, 10, 13, 7, 8, 15, 9, 12, 5, 6, 3, 0, 14},
     {11, 8, 12, 7, 1, 14, 2, 13, 6, 15, 0, 9, 10, 4, 5, 3}},
    {{12, 1, 10, 15, 9, 2, 6, 8, 0, 13, 3, 4, 14, 7, 5, 11},
     {10, 15, 4, 2, 7, 12, 9, 5, 6, 1, 13, 14, 0, 11, 3, 8},
     {9, 14, 15, 5, 2, 8, 12, 3, 7, 0, 4, 10, 1, 13, 11, 6},
     {4, 3, 2, 12, 9, 5, 15, 10, 11, 14, 1, 7, 6, 0, 8, 13}},
    {{4, 11, 2, 14, 15, 0, 8, 13, 3, 12, 9, 7, 5, 10, 6, 1},
     {13, 0, 11, 7, 4, 9, 1, 10, 14, 3, 5, 12, 2, 15, 8, 6},
     {1, 4, 11, 13, 12, 3, 7, 14, 10, 15, 6, 8, 0, 5, 9, 2},
     {6, 11, 13, 8, 1, 4, 10, 7, 9, 5, 0, 15, 14, 2, 3, 12}},
    {{13, 2, 8, 4, 6, 15, 11, 1, 10, 9, 3, 14, 5, 0, 12, 7},
     {1, 15, 13, 8, 10, 3, 7, 4, 12, 5, 6, 11, 0, 14, 9, 2},
     {7, 11, 4, 1, 9, 12, 14, 2, 0, 6, 10, 13, 15, 3, 5, 8},
     {2, 1, 14, 7, 4, 10, 8, 13, 15, 12, 9, 0, 3, 5, 6, 11}}};

// Where a round key sits in its 8 table bytes: bit p (bit p % 8 of byte
// p / 8) holds round key bit ROUND_BIT[p] (0 = FIPS bit 1, the first bit of
// S-box 1's six), or is zero for -1: bytes 0-3 hold the six bits of S-boxes
// 1, 3, 5 and 7 at bits 2-7; bytes 4-7, read as a little-endian word, hold
// S-boxes 2, 4, 6 and 8 at bits 2-7, 10-15, 18-23 and 26-31, rotated left
// by four bits.
inline constexpr int8_t ROUND_BIT[64] = {
    -1, -1, 0,  1,  2,  3,  4,  5,  -1, -1, 12, 13, 14, 15, 16, 17,
    -1, -1, 24, 25, 26, 27, 28, 29, -1, -1, 36, 37, 38, 39, 40, 41,
    44, 45, 46, 47, -1, -1, 6,  7,  8,  9,  10, 11, -1, -1, 18, 19,
    20, 21, 22, 23, -1, -1, 30, 31, 32, 33, 34, 35, -1, -1, 42, 43};
inline constexpr uint32_t TABLE_BYTES = 128;   // one DES key's table

// `in` holds `in_bits` bits right-aligned; output bit i + 1 (of n, from the
// most significant) is input bit table[i].
inline uint64_t permute(uint64_t in, const uint8_t* table, int n, int in_bits) {
    uint64_t out = 0;
    for (int i = 0; i < n; ++i) out = (out << 1) | ((in >> (in_bits - table[i])) & 1);
    return out;
}

inline uint64_t load_be(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | p[i];
    return v;
}
inline void store_be(uint8_t* p, uint64_t v) {
    for (int i = 7; i >= 0; --i) { p[i] = (uint8_t)v; v >>= 8; }
}

// XcKeyTable's work for one 8-byte key: 128 bytes of round keys.
inline void key_schedule(uint8_t* table, const uint8_t* key) {
    const uint64_t cd = permute(load_be(key), PC1, 56, 64);
    uint32_t c = (uint32_t)(cd >> 28) & 0x0FFFFFFFu, d = (uint32_t)cd & 0x0FFFFFFFu;
    for (int r = 0; r < 16; ++r) {
        for (int i = 0; i < ROTATIONS[r]; ++i) {
            c = ((c << 1) | (c >> 27)) & 0x0FFFFFFFu;
            d = ((d << 1) | (d >> 27)) & 0x0FFFFFFFu;
        }
        const uint64_t k = permute(((uint64_t)c << 28) | d, PC2, 48, 56);
        uint8_t* round = table + r * 8;
        memset(round, 0, 8);
        for (int p = 0; p < 64; ++p)
            if (ROUND_BIT[p] >= 0 && ((k >> (47 - ROUND_BIT[p])) & 1)) round[p / 8] |= (uint8_t)(1u << (p % 8));
    }
}

// The 48-bit round key `r` of a table.
inline uint64_t round_key(const uint8_t* table, int r) {
    const uint8_t* round = table + r * 8;
    uint64_t k = 0;
    for (int p = 0; p < 64; ++p)
        if (ROUND_BIT[p] >= 0 && ((round[p / 8] >> (p % 8)) & 1)) k |= 1ull << (47 - ROUND_BIT[p]);
    return k;
}

inline uint32_t feistel(uint32_t r, uint64_t k) {
    const uint64_t x = permute(r, E, 48, 32) ^ k;
    uint32_t s_out = 0;
    for (int s = 0; s < 8; ++s) {
        const uint32_t six = (uint32_t)(x >> (42 - 6 * s)) & 0x3F;
        const uint32_t row = ((six >> 4) & 2) | (six & 1), col = (six >> 1) & 0xF;
        s_out = (s_out << 4) | S[s][row][col];
    }
    return (uint32_t)permute(s_out, P, 32, 32);
}

// One block with one key table.
inline void des_block(uint8_t* out, const uint8_t* in, const uint8_t* table, bool encrypt) {
    const uint64_t b = permute(load_be(in), IP, 64, 64);
    uint32_t l = (uint32_t)(b >> 32), r = (uint32_t)b;
    for (int i = 0; i < 16; ++i) {
        const uint32_t t = l ^ feistel(r, round_key(table, encrypt ? i : 15 - i));
        l = r;
        r = t;
    }
    store_be(out, permute(((uint64_t)r << 32) | l, IP_INV, 64, 64));
}

// XcBlockCrypt: cipher 0 is DES (encrypts for any nonzero op), else triple
// DES with three key tables (encrypts for op 1 only).
inline void crypt_block(uint32_t cipher, uint8_t* out, const uint8_t* in, const uint8_t* table, uint32_t op) {
    if (!cipher) { des_block(out, in, table, op != 0); return; }
    uint8_t t[8];
    if (op == 1) {
        des_block(t, in, table, true);
        des_block(t, t, table + TABLE_BYTES, false);
        des_block(out, t, table + 2 * TABLE_BYTES, true);
    } else {
        des_block(t, in, table + 2 * TABLE_BYTES, false);
        des_block(t, t, table + TABLE_BYTES, true);
        des_block(out, t, table, false);
    }
}

// XcBlockCryptCBC over (length + 7) / 8 blocks; `feedback` holds the IV and
// is left holding the last ciphertext block.  Output may overlap input.
inline void crypt_cbc(uint32_t cipher, uint32_t length, uint8_t* out, const uint8_t* in, const uint8_t* table,
                      uint32_t op, uint8_t* feedback) {
    for (uint32_t off = 0; off < length; off += 8) {
        uint8_t block[8], c[8];
        if (op == 1) {
            for (int i = 0; i < 8; ++i) block[i] = in[off + i] ^ feedback[i];
            crypt_block(cipher, out + off, block, table, 1);
            memcpy(feedback, out + off, 8);
        } else {
            memcpy(c, in + off, 8);
            crypt_block(cipher, block, c, table, 0);
            for (int i = 0; i < 8; ++i) out[off + i] = block[i] ^ feedback[i];
            memcpy(feedback, c, 8);
        }
    }
}

} // namespace xbe::xc_des
