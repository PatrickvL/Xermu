// SPDX-License-Identifier: GPL-2.0-or-later
//
// Crypto (Xc): DES and two-key triple DES (XcKeyTable, XcBlockCrypt,
// XcBlockCryptCBC), which the network stack uses for console-to-console
// traffic, and XcModExp, the modular exponentiation behind its key exchange.
// DES per FIPS 46-3, written from the standard; CBC per FIPS 81.
#include "kernel.h"
#include <string.h>

namespace {

// ---- DES (FIPS 46-3) ----------------------------------------------------------------
// Bit positions count from 1 at the most significant bit, as the standard does.

const UCHAR IP[64] = {58, 50, 42, 34, 26, 18, 10, 2, 60, 52, 44, 36, 28, 20, 12, 4,
                      62, 54, 46, 38, 30, 22, 14, 6, 64, 56, 48, 40, 32, 24, 16, 8,
                      57, 49, 41, 33, 25, 17, 9,  1, 59, 51, 43, 35, 27, 19, 11, 3,
                      61, 53, 45, 37, 29, 21, 13, 5, 63, 55, 47, 39, 31, 23, 15, 7};
const UCHAR FP[64] = {40, 8, 48, 16, 56, 24, 64, 32, 39, 7, 47, 15, 55, 23, 63, 31,
                      38, 6, 46, 14, 54, 22, 62, 30, 37, 5, 45, 13, 53, 21, 61, 29,
                      36, 4, 44, 12, 52, 20, 60, 28, 35, 3, 43, 11, 51, 19, 59, 27,
                      34, 2, 42, 10, 50, 18, 58, 26, 33, 1, 41, 9,  49, 17, 57, 25};
const UCHAR P[32] = {16, 7, 20, 21, 29, 12, 28, 17, 1,  15, 23, 26, 5,  18, 31, 10,
                     2,  8, 24, 14, 32, 27, 3,  9,  19, 13, 30, 6,  22, 11, 4,  25};
const UCHAR PC1[56] = {57, 49, 41, 33, 25, 17, 9,  1,  58, 50, 42, 34, 26, 18, 10, 2,  59, 51, 43,
                       35, 27, 19, 11, 3,  60, 52, 44, 36, 63, 55, 47, 39, 31, 23, 15, 7,  62, 54,
                       46, 38, 30, 22, 14, 6,  61, 53, 45, 37, 29, 21, 13, 5,  28, 20, 12, 4};
const UCHAR PC2[48] = {14, 17, 11, 24, 1,  5,  3,  28, 15, 6,  21, 10, 23, 19, 12, 4,
                       26, 8,  16, 7,  27, 20, 13, 2,  41, 52, 31, 37, 47, 55, 30, 40,
                       51, 45, 33, 48, 44, 49, 39, 56, 34, 53, 46, 42, 50, 36, 29, 32};
const UCHAR SHIFTS[16] = {1, 1, 2, 2, 2, 2, 2, 2, 1, 2, 2, 2, 2, 2, 2, 1};
const UCHAR SBOX[8][64] = {
    {14, 4,  13, 1, 2,  15, 11, 8,  3,  10, 6,  12, 5,  9,  0, 7,  0, 15, 7,  4,  14, 2,
     13, 1,  10, 6, 12, 11, 9,  5,  3,  8,  4,  1,  14, 8,  13, 6, 2, 11, 15, 12, 9,  7,
     3,  10, 5,  0, 15, 12, 8,  2,  4,  9,  1,  7,  5,  11, 3,  14, 10, 0, 6,  13},
    {15, 1,  8,  14, 6,  11, 3, 4,  9,  7, 2,  13, 12, 0,  5,  10, 3,  13, 4, 7,  15, 2,
     8,  14, 12, 0,  1,  10, 6, 9,  11, 5, 0,  14, 7,  11, 10, 4,  13, 1,  5, 8,  12, 6,
     9,  3,  2,  15, 13, 8,  10, 1, 3,  15, 4,  2,  11, 6,  7,  12, 0,  5,  14, 9},
    {10, 0, 9,  14, 6,  3,  15, 5, 1,  13, 12, 7,  11, 4,  2,  8,  13, 7, 0,  9, 3, 4,
     6,  10, 2,  8,  5,  14, 12, 11, 15, 1,  13, 6,  4,  9,  8,  15, 3, 0, 11, 1, 2, 12,
     5,  10, 14, 7,  1,  10, 13, 0, 6,  9,  8,  7,  4,  15, 14, 3,  11, 5, 2, 12},
    {7,  13, 14, 3, 0,  6,  9,  10, 1,  2,  8, 5,  11, 12, 4, 15, 13, 8,  11, 5, 6, 15,
     0,  3,  4,  7, 2,  12, 1,  10, 14, 9,  10, 6, 9,  0,  12, 11, 7, 13, 15, 1, 3, 14,
     5,  2,  8,  4, 3,  15, 0,  6,  10, 1,  13, 8, 9,  4,  5,  11, 12, 7, 2, 14},
    {2,  12, 4,  1,  7,  10, 11, 6,  8,  5,  3, 15, 13, 0,  14, 9,  14, 11, 2,  12, 4, 7,
     13, 1,  5,  0,  15, 10, 3,  9,  8,  6,  4, 2,  1,  11, 10, 13, 7,  8,  15, 9,  12, 5,
     6,  3,  0,  14, 11, 8,  12, 7,  1,  14, 2, 13, 6,  15, 0,  9,  10, 4,  5,  3},
    {12, 1,  10, 15, 9,  2,  6,  8,  0,  13, 3,  4, 14, 7,  5,  11, 10, 15, 4,  2, 7, 12,
     9,  5,  6,  1,  13, 14, 0,  11, 3,  8,  9,  14, 15, 5, 2,  8,  12, 3,  7,  0, 4, 10,
     1,  13, 11, 6,  4,  3,  2,  12, 9,  5,  15, 10, 11, 14, 1, 7,  6,  0,  8,  13},
    {4,  11, 2,  14, 15, 0,  8,  13, 3,  12, 9,  7, 5,  10, 6,  1, 13, 0, 11, 7,  4, 9,
     1,  10, 14, 3,  5,  12, 2,  15, 8,  6,  1,  4, 11, 13, 12, 3, 7,  14, 10, 15, 6, 8,
     0,  5,  9,  2,  6,  11, 13, 8,  1,  4,  10, 7, 9,  5,  0,  15, 14, 2,  3,  12},
    {13, 2,  8,  4,  6,  15, 11, 1,  10, 9,  3,  14, 5,  0,  12, 7, 1,  15, 13, 8, 10, 3,
     7,  4,  12, 5,  6,  11, 0,  14, 9,  2,  7,  11, 4,  1,  9,  12, 14, 2,  0, 6,  10, 13,
     15, 3,  5,  8,  2,  1,  14, 7,  4,  10, 8,  13, 15, 12, 9,  0,  3,  5, 6,  11}};

// in holds in_bits bits right-aligned; table[i] picks input bit table[i]
// (1 = most significant) as output bit i + 1 of n.
ULONGLONG permute(ULONGLONG in, const UCHAR* table, int n, int in_bits) {
    ULONGLONG out = 0;
    for (int i = 0; i < n; ++i) out = (out << 1) | ((in >> (in_bits - table[i])) & 1);
    return out;
}

// SP[s][v]: S-box s's output for the 6-bit input v, through P, as a 32-bit word.
ULONG g_sp[8][64];
bool g_sp_ready;

void init_sp() {
    for (int s = 0; s < 8; ++s)
        for (int v = 0; v < 64; ++v) {
            const int row = ((v >> 4) & 2) | (v & 1), col = (v >> 1) & 15;
            const ULONG out = (ULONG)SBOX[s][row * 16 + col] << (28 - 4 * s);   // S-box s fills bits 4s+1..4s+4
            g_sp[s][v] = (ULONG)permute(out, P, 32, 32);
        }
    g_sp_ready = true;
}

// A key table: the 16 round keys of one DES key, each as eight 6-bit groups
// in bytes (128 bytes); triple DES holds three of them (384 bytes).
constexpr ULONG DES_TABLE = 128;

void des_key_schedule(UCHAR* table, const UCHAR* key) {
    ULONGLONG k = 0;
    for (int i = 0; i < 8; ++i) k = (k << 8) | key[i];
    const ULONGLONG cd = permute(k, PC1, 56, 64);
    ULONG c = (ULONG)(cd >> 28) & 0x0FFFFFFF, d = (ULONG)cd & 0x0FFFFFFF;
    for (int r = 0; r < 16; ++r) {
        for (int s = 0; s < SHIFTS[r]; ++s) {
            c = ((c << 1) | (c >> 27)) & 0x0FFFFFFF;
            d = ((d << 1) | (d >> 27)) & 0x0FFFFFFF;
        }
        const ULONGLONG sub = permute(((ULONGLONG)c << 28) | d, PC2, 48, 56);
        for (int g = 0; g < 8; ++g) table[r * 8 + g] = (UCHAR)((sub >> (42 - 6 * g)) & 0x3F);
    }
}

ULONG feistel(ULONG r, const UCHAR* sub) {
    // E: group g takes bits 4g..4g+5 of R (1-based, wrapping), so R rotated
    // right by one, then six bits per group at a stride of four.
    const ULONG rr = (r >> 1) | (r << 31);   // bit 32 first
    ULONG out = 0;
    for (int g = 0; g < 8; ++g) {
        const ULONG v = g < 7 ? (rr >> (26 - 4 * g)) & 0x3F : ((r & 0x1F) << 1) | (r >> 31);   // last: 28..32, 1
        out |= g_sp[g][v ^ sub[g]];
    }
    return out;
}

// One DES block with one key table; encrypt or decrypt (round keys reversed).
void des_block(UCHAR* out, const UCHAR* in, const UCHAR* table, bool encrypt) {
    if (!g_sp_ready) init_sp();
    ULONGLONG b = 0;
    for (int i = 0; i < 8; ++i) b = (b << 8) | in[i];
    b = permute(b, IP, 64, 64);
    ULONG l = (ULONG)(b >> 32), r = (ULONG)b;
    for (int round = 0; round < 16; ++round) {
        const UCHAR* sub = table + 8 * (encrypt ? round : 15 - round);
        const ULONG t = l ^ feistel(r, sub);
        l = r;
        r = t;
    }
    b = permute(((ULONGLONG)r << 32) | l, FP, 64, 64);   // the halves swapped back
    for (int i = 7; i >= 0; --i) { out[i] = (UCHAR)b; b >>= 8; }
}

// dwCipher 0: DES; otherwise two-key triple DES (EDE, K3 = K1).  dwOp 1
// encrypts, 0 decrypts.
void cipher_block(ULONG cipher, UCHAR* out, const UCHAR* in, const UCHAR* table, ULONG op) {
    if (!cipher) {
        des_block(out, in, table, op != 0);
        return;
    }
    UCHAR t[8];
    if (op) {
        des_block(t, in, table, true);
        des_block(t, t, table + DES_TABLE, false);
        des_block(out, t, table + 2 * DES_TABLE, true);
    } else {
        des_block(t, in, table + 2 * DES_TABLE, false);
        des_block(t, t, table + DES_TABLE, true);
        des_block(out, t, table, false);
    }
}

// ---- Modular exponentiation ---------------------------------------------------------
// Numbers are arrays of n 32-bit digits, least significant first.

constexpr ULONG MAX_DIGITS = 64;   // 2048 bits, the largest RSA key the console uses

int compare(const ULONG* a, const ULONG* b, ULONG n) {
    for (ULONG i = n; i-- > 0;)
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}

ULONG subtract(ULONG* a, const ULONG* b, ULONG n) {   // a -= b, returns the borrow
    ULONG borrow = 0;
    for (ULONG i = 0; i < n; ++i) {
        const ULONGLONG d = (ULONGLONG)a[i] - b[i] - borrow;
        a[i] = (ULONG)d;
        borrow = (ULONG)(d >> 32) & 1;
    }
    return borrow;
}

// (a * 2) mod m for a < m.
void double_mod(ULONG* a, const ULONG* m, ULONG n) {
    ULONG carry = 0;
    for (ULONG i = 0; i < n; ++i) {
        const ULONG top = a[i] >> 31;
        a[i] = (a[i] << 1) | carry;
        carry = top;
    }
    if (carry || compare(a, m, n) >= 0) subtract(a, m, n);
}

// -m[0]^-1 mod 2^32 (m odd), by Newton's iteration.
ULONG neg_inverse(ULONG m0) {
    ULONG x = m0;   // correct to 3 bits for odd m0
    for (int i = 0; i < 5; ++i) x *= 2 - m0 * x;
    return 0u - x;
}

// Montgomery product a * b / 2^(32n) mod m (CIOS); a, b < 2^(32n), a * b < m * 2^(32n).
void mont_mul(ULONG* out, const ULONG* a, const ULONG* b, const ULONG* m, ULONG n, ULONG minv) {
    ULONG t[MAX_DIGITS + 2] = {};
    for (ULONG i = 0; i < n; ++i) {
        ULONGLONG carry = 0;
        for (ULONG j = 0; j < n; ++j) {
            const ULONGLONG s = (ULONGLONG)a[j] * b[i] + t[j] + carry;
            t[j] = (ULONG)s;
            carry = s >> 32;
        }
        ULONGLONG s = (ULONGLONG)t[n] + carry;
        t[n] = (ULONG)s;
        t[n + 1] = (ULONG)(s >> 32);
        const ULONG u = t[0] * minv;
        carry = ((ULONGLONG)u * m[0] + t[0]) >> 32;
        for (ULONG j = 1; j < n; ++j) {
            const ULONGLONG s2 = (ULONGLONG)u * m[j] + t[j] + carry;
            t[j - 1] = (ULONG)s2;
            carry = s2 >> 32;
        }
        s = (ULONGLONG)t[n] + carry;
        t[n - 1] = (ULONG)s;
        t[n] = t[n + 1] + (ULONG)(s >> 32);
    }
    if (t[n] || compare(t, m, n) >= 0) subtract(t, m, n);
    memcpy(out, t, n * sizeof(ULONG));
}

}  // namespace

extern "C" VOID XBOXAPI XcKeyTable(ULONG dwCipher, PUCHAR pbKeyTable, PUCHAR pbKey) {
    des_key_schedule(pbKeyTable, pbKey);
    if (dwCipher) {   // two-key triple DES: K1, K2, K1
        des_key_schedule(pbKeyTable + DES_TABLE, pbKey + 8);
        memcpy(pbKeyTable + 2 * DES_TABLE, pbKeyTable, DES_TABLE);
    }
}
XK_EXPORT(XcKeyTable);

extern "C" VOID XBOXAPI XcBlockCrypt(ULONG dwCipher, PUCHAR pbOutput, PUCHAR pbInput, PUCHAR pbKeyTable, ULONG dwOp) {
    cipher_block(dwCipher, pbOutput, pbInput, pbKeyTable, dwOp);
}
XK_EXPORT(XcBlockCrypt);

// CBC over whole 8-byte blocks; pbFeedback holds the IV and is left holding
// the last ciphertext block, so a stream can continue.
extern "C" VOID XBOXAPI XcBlockCryptCBC(ULONG dwCipher, ULONG dwInputLength, PUCHAR pbOutput, PUCHAR pbInput,
                                        PUCHAR pbKeyTable, ULONG dwOp, PUCHAR pbFeedback) {
    for (ULONG off = 0; off + 8 <= dwInputLength; off += 8) {
        UCHAR block[8];
        if (dwOp) {
            for (int i = 0; i < 8; ++i) block[i] = pbInput[off + i] ^ pbFeedback[i];
            cipher_block(dwCipher, pbOutput + off, block, pbKeyTable, 1);
            memcpy(pbFeedback, pbOutput + off, 8);
        } else {
            UCHAR cipher[8];
            memcpy(cipher, pbInput + off, 8);   // the output may overwrite the input
            cipher_block(dwCipher, block, cipher, pbKeyTable, 0);
            for (int i = 0; i < 8; ++i) pbOutput[off + i] = block[i] ^ pbFeedback[i];
            memcpy(pbFeedback, cipher, 8);
        }
    }
}
XK_EXPORT(XcBlockCryptCBC);

// Result = Base ^ Exponent mod Modulus: Base, Modulus and Result have
// ModulusLength 32-bit digits, Exponent ExponentLength.  Returns 1, or 0
// for a modulus this cannot handle (even, zero or too long).
static ULONG mod_exp(PULONG Result, const ULONG* Base, const ULONG* Exponent, ULONG ExponentLength,
                     const ULONG* Modulus, ULONG ModulusLength) {
    ULONG n = ModulusLength;
    while (n && !Modulus[n - 1]) --n;   // the modulus's significant digits
    if (!n || n > MAX_DIGITS || !(Modulus[0] & 1)) {
        memset(Result, 0, ModulusLength * sizeof(ULONG));
        return 0;
    }
    const ULONG minv = neg_inverse(Modulus[0]);
    // R^2 mod m, R = 2^(32n): 1 doubled 64n times.
    ULONG r2[MAX_DIGITS] = {}, x[MAX_DIGITS] = {}, acc[MAX_DIGITS] = {}, base[MAX_DIGITS] = {};
    r2[0] = 1;
    if (n == 1 && Modulus[0] == 1) r2[0] = 0;
    for (ULONG i = 0; i < 64 * n; ++i) double_mod(r2, Modulus, n);
    // The base reduced below 2^(32n) first: digits past n fold in through R^2.
    for (ULONG i = ModulusLength; i-- > 0;) {
        // base = base * 2^32 + digit, mod m: shift by one digit with 32 doublings.
        for (int k = 0; k < 32; ++k) double_mod(base, Modulus, n);
        ULONG digit[MAX_DIGITS] = {};
        digit[0] = n == 1 ? Base[i] % Modulus[0] : Base[i];   // below m (a longer m exceeds any digit)
        ULONG carry = 0;
        for (ULONG j = 0; j < n; ++j) {
            const ULONGLONG s = (ULONGLONG)base[j] + digit[j] + carry;
            base[j] = (ULONG)s;
            carry = (ULONG)(s >> 32);
        }
        if (carry || compare(base, Modulus, n) >= 0) subtract(base, Modulus, n);
    }
    mont_mul(x, base, r2, Modulus, n, minv);   // base in Montgomery form
    ULONG one[MAX_DIGITS] = {};
    one[0] = 1;
    mont_mul(acc, one, r2, Modulus, n, minv);  // 1 in Montgomery form
    for (ULONG i = ExponentLength * 32; i-- > 0;) {
        mont_mul(acc, acc, acc, Modulus, n, minv);
        if ((Exponent[i / 32] >> (i % 32)) & 1) mont_mul(acc, acc, x, Modulus, n, minv);
    }
    mont_mul(acc, acc, one, Modulus, n, minv);   // out of Montgomery form
    memset(Result, 0, ModulusLength * sizeof(ULONG));
    memcpy(Result, acc, n * sizeof(ULONG));
    return 1;
}

// Result = Base ^ Exponent mod Modulus, each ModulusLength 32-bit digits.
extern "C" ULONG XBOXAPI XcModExp(PULONG Result, PULONG Base, PULONG Exponent, PULONG Modulus, ULONG ModulusLength) {
    return mod_exp(Result, Base, Exponent, ModulusLength, Modulus, ModulusLength);
}
XK_EXPORT(XcModExp);

// RSA signature check (PKCS #1 v1.5, block type 1) with a public key blob
// as XBE certificates and titles carry it: "RSA1", the blob length (the
// modulus bytes, padded), the bit length, the "data length" (bit length /
// 8 - 1), the public exponent, then the modulus, all little-endian.  The
// signature has the modulus's size.  Signature ^ exponent mod modulus,
// read as little-endian bytes, must hold the digest (20 bytes, SHA-1)
// byte-reversed, an optional DigestInfo prefix (also reversed), a 0, 0xFF
// padding, then 1 and 0 at data length - 1 and data length.  These checks
// follow xbedump's verify_hash (xboxlib.c, GPL-2.0-or-later), which states
// that the console checks the same; not compared with hardware.
extern "C" BOOLEAN XBOXAPI XcVerifyPKCS1Signature(PUCHAR Signature, PUCHAR PublicKey, PUCHAR Digest) {
    if (!Signature || !PublicKey || !Digest) return FALSE;
    ULONG blob, bits, data_len, exponent;
    memcpy(&blob, PublicKey + 4, 4);
    memcpy(&bits, PublicKey + 8, 4);
    memcpy(&data_len, PublicKey + 12, 4);
    memcpy(&exponent, PublicKey + 16, 4);
    if (memcmp(PublicKey, "RSA1", 4) != 0 || bits % 32 || bits / 32 > MAX_DIGITS || blob < bits / 8 ||
        data_len < 20 + 2 || data_len >= bits / 8)
        return FALSE;
    const ULONG n = bits / 32;
    ULONG sig[MAX_DIGITS], mod[MAX_DIGITS], out[MAX_DIGITS];
    memcpy(sig, Signature, n * 4);
    memcpy(mod, PublicKey + 20, n * 4);
    if (!mod_exp(out, sig, &exponent, 1, mod, n)) return FALSE;
    const UCHAR* m = reinterpret_cast<const UCHAR*>(out);
    for (ULONG i = 0; i < 20; ++i)
        if (m[i] != Digest[19 - i]) return FALSE;
    // DER DigestInfo prefixes for SHA-1 (with and without the NULL
    // parameters), each reversed: length first.
    static const UCHAR kPrefixes[2][16] = {
        {15, 0x14, 0x04, 0x00, 0x05, 0x1A, 0x02, 0x03, 0x0E, 0x2B, 0x05, 0x06, 0x09, 0x30, 0x21, 0x30},
        {13, 0x14, 0x04, 0x1A, 0x02, 0x03, 0x0E, 0x2B, 0x05, 0x06, 0x07, 0x30, 0x1F, 0x30},
    };
    ULONG zero = 20;
    for (const auto& p : kPrefixes)
        if (memcmp(p + 1, m + 20, p[0]) == 0) { zero = 20 + p[0]; break; }
    if (m[zero] != 0 || m[data_len] != 0 || m[data_len - 1] != 1) return FALSE;
    for (ULONG i = zero + 1; i < data_len - 1; ++i)
        if (m[i] != 0xFF) return FALSE;
    return TRUE;
}
XK_EXPORT(XcVerifyPKCS1Signature);
