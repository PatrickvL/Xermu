#pragma once
// ---------------------------------------------------------------------------
// known_images.hpp — which known key or ROM a user-supplied file is.
//
// Xermu ships no key or ROM bytes; it keeps only their SHA-256 hashes, so
// it can tell the user whether what they supplied is the expected item
// (the right RC4 key, the right MCPX ROM) or something unknown.  The hash
// is SHA-256 (FIPS 180-4), implemented here.
// ---------------------------------------------------------------------------
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace systems::inline microsoft::xbox {

using Sha256 = std::array<uint8_t, 32>;

inline Sha256 sha256(const uint8_t* data, size_t len) {
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    auto ror = [](uint32_t v, int n) { return (v >> n) | (v << (32 - n)); };
    auto block = [&](const uint8_t* p) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i)
            w[i] = uint32_t(p[4 * i]) << 24 | uint32_t(p[4 * i + 1]) << 16 | uint32_t(p[4 * i + 2]) << 8 | p[4 * i + 3];
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            const uint32_t t1 = hh + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
            const uint32_t t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    };
    size_t full = len / 64;
    for (size_t i = 0; i < full; ++i) block(data + 64 * i);
    uint8_t tail[128] = {};
    const size_t rest = len % 64;
    if (rest) memcpy(tail, data + 64 * full, rest);
    tail[rest] = 0x80;
    const size_t tail_len = rest < 56 ? 64 : 128;
    const uint64_t bits = uint64_t(len) * 8;
    for (int i = 0; i < 8; ++i) tail[tail_len - 1 - i] = uint8_t(bits >> (8 * i));
    block(tail);
    if (tail_len == 128) block(tail + 64);
    Sha256 out;
    for (int i = 0; i < 8; ++i)
        for (int j = 0; j < 4; ++j) out[size_t(4 * i + j)] = uint8_t(h[i] >> (24 - 8 * j));
    return out;
}

// What a known item is for booting (the frontend's file finder).
enum class KnownKind : uint8_t {
    other,
    bios,            // a BIOS that boots with an MCPX 1.0 ROM or its 2BL key
    bios_mcpx11,     // a BIOS for MCPX 1.1 consoles (4817+): not supported yet
    mcpx10_rom,
    mcpx11_rom,      // not supported yet
    key_mcpx10,      // the MCPX 1.0 2BL key
    key_mcpx11,      // the 4817+ boot key: not supported yet
};

// A known item: its SHA-256 (hex, lower case), name and kind; a BIOS's
// kernel build (the board it fixes: board_profiles.hpp), 0 for the rest.
struct KnownImage {
    const char* sha256_hex;
    const char* name;
    KnownKind   kind = KnownKind::other;
    uint16_t    kernel_build = 0;
};

// Hashes of known keys and ROMs (only the hashes; never the data).
inline constexpr KnownImage KNOWN_IMAGES[] = {
    {"e4a7339e508bbca1d08fb7533f4fde3fd9026093b7854339ef89a69828f7c08b", "MCPX 1.0 retail 2BL RC4 key", KnownKind::key_mcpx10},
    // The second 16-byte key of Fancy Mouse's boot ROM (GPL; the one its
    // rev1 uses for 4817+ kernels): from that public source, not yet
    // checked against hardware.
    {"060fa6ed08b83ae12725872456d8eba275a1293116d89a0991237ee2680ecc91", "MCPX 1.1-era (4817+) boot key", KnownKind::key_mcpx11},
    {"e99e3a772bf5f5d262786aee895664eb96136196e37732fe66e14ae062f20335", "MCPX 1.0 boot ROM", KnownKind::mcpx10_rom},
    {"c5824ad228be6513b252fb25822cbacb45faad97fef628febfa1f81fb003c4f6", "MCPX 1.1 boot ROM", KnownKind::mcpx11_rom},
    {"2bda1753b6e535af95fa9d7f7c6b1ce746f4de3f470856814e63a72d94bcb3b8", "retail BIOS 3944", KnownKind::bios, 3944},
    {"6053cec50eea1f246ae830c31a4d0ddc75a0fcc1530c168e125a8995433b65fa", "retail BIOS 4034", KnownKind::bios, 4034},
    {"db0587bce6f4708fdc2a07757470495652f85da7e12cc772db1bf45627cf5099", "retail BIOS 4817", KnownKind::bios_mcpx11, 4817},
    {"f8b77144401dd403d79a2cb370c141a69db47c5eddf28ab63414e538f03310b6", "retail BIOS 5101", KnownKind::bios_mcpx11, 5101},
    {"d4873903998fa997307bba3183a2f408558ec11c1f9da9a78bee021082d5c9b5", "retail BIOS 5530", KnownKind::bios_mcpx11, 5530},
    {"fcde15fdefeb8b585758e8068626ef7fcb4fff3d44b5bcc9c7e7c6bae2df800a", "retail BIOS 5713", KnownKind::bios_mcpx11, 5713},
    {"148d279bdaa85f54f823722d55ea50eece78fc8a537e7d1efeea653b5201481f", "retail BIOS 5838", KnownKind::bios_mcpx11, 5838},
};
inline constexpr const char* KNOWN_RC4_KEY_RETAIL = "MCPX 1.0 retail 2BL RC4 key";

inline std::string sha256_hex(const Sha256& d) {
    static const char* x = "0123456789abcdef";
    std::string s;
    for (uint8_t b : d) { s += x[b >> 4]; s += x[b & 15]; }
    return s;
}

// The known item `data` is, from a table of n items; null when unknown.
inline const KnownImage* known_image(const uint8_t* data, size_t len, const KnownImage* table, size_t n) {
    const std::string hex = sha256_hex(sha256(data, len));
    for (size_t i = 0; i < n; ++i)
        if (hex == table[i].sha256_hex) return &table[i];
    return nullptr;
}
template <size_t N>
inline const KnownImage* known_image(const uint8_t* data, size_t len, const KnownImage (&table)[N]) {
    return known_image(data, len, table, N);
}
inline const KnownImage* known_image(const uint8_t* data, size_t len) { return known_image(data, len, KNOWN_IMAGES); }

// Its name; null when unknown.
template <size_t N>
inline const char* known_image_name(const uint8_t* data, size_t len, const KnownImage (&table)[N]) {
    const KnownImage* k = known_image(data, len, table);
    return k ? k->name : nullptr;
}
inline const char* known_image_name(const uint8_t* data, size_t len) {
    return known_image_name(data, len, KNOWN_IMAGES);
}

} // namespace systems::xbox
