#pragma once
// ---------------------------------------------------------------------------
// bios_pubkey.hpp — the XBE signing public key, found in the user's own BIOS.
//
// A retail kernel carries the public key that verifies XBE signatures
// (the kernel export XePublicKeyData, 284 bytes).  Xermu ships no
// Microsoft key bytes; when the user passes their own BIOS image, this
// finds the key in it so that a kernel (the open kernel, the HLE) can
// export it.  Kernel-neutral: the result is just the 284-byte blob.
//
// The key is recognised by its structure alone (the layout every known
// key blob has, a public format): the 20-byte RSAPUBKEY header —
//   "RSA1", blob size 0x108, bit length 2048, max data length 255,
//   public exponent 65537 (all little-endian dwords) —
// followed by a 256-byte little-endian modulus that is a 2048-bit odd
// number, and 8 bytes after it (zero in the known blobs; not checked).
//
// Where it is looked for, in this order:
//   1. in plain view anywhere in the image (a decrypted BIOS, a dumped
//      kernel image);
//   2. inside a region RC4-encrypted with one of the given 16-byte keys
//      (the user's own key files, e.g. the 2BL's inner key), starting
//      anywhere in the image: for each position i of the keystream, the
//      header XOR the keystream at i is looked up in the image, so the
//      region's start and the blob's offset in it need not be known.
// A key in a compressed region is not found (no decompressor here).
// ---------------------------------------------------------------------------
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace systems::inline microsoft::xbox::bios_pubkey {

constexpr size_t BLOB_SIZE = 284;
constexpr size_t HEADER_SIZE = 20;
constexpr size_t MODULUS_SIZE = 256;
using Blob = std::array<uint8_t, BLOB_SIZE>;
using Rc4Key = std::array<uint8_t, 16>;

// The RSAPUBKEY header of a 2048-bit key with exponent 65537.
inline const uint8_t* expected_header() {
    static const uint8_t h[HEADER_SIZE] = {
        'R', 'S', 'A', '1', 0x08, 0x01, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00,
        0xFF, 0x00, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00,
    };
    return h;
}

// A blob with that header and a 2048-bit odd modulus that is not one
// repeated byte.
inline bool plausible(const uint8_t* blob) {
    if (memcmp(blob, expected_header(), HEADER_SIZE) != 0) return false;
    const uint8_t* m = blob + HEADER_SIZE;   // little-endian
    if (!(m[0] & 1) || !(m[MODULUS_SIZE - 1] & 0x80)) return false;
    for (size_t i = 1; i < MODULUS_SIZE; ++i)
        if (m[i] != m[0]) return true;
    return false;
}

// RC4 keystream of `n` bytes for `key`.
inline std::vector<uint8_t> rc4_keystream(const uint8_t* key, size_t key_len, size_t n) {
    uint8_t s[256];
    for (int i = 0; i < 256; ++i) s[i] = uint8_t(i);
    for (int i = 0, j = 0; i < 256; ++i) {
        j = (j + s[i] + key[size_t(i) % key_len]) & 0xFF;
        std::swap(s[i], s[j]);
    }
    std::vector<uint8_t> ks(n);
    for (size_t k = 0, i = 0, j = 0; k < n; ++k) {
        i = (i + 1) & 0xFF;
        j = (j + s[i]) & 0xFF;
        std::swap(s[i], s[j]);
        ks[k] = s[(s[i] + s[j]) & 0xFF];
    }
    return ks;
}

struct Found {
    size_t offset = 0;    // of the blob in the image
    int key_index = -1;   // -1: in plain view, else the RC4 key that decrypted it
    size_t stream_offset = 0;   // with a key: the blob's offset from the encrypted region's start
};

// Look for the key blob in `image`; true and `out` (and `where`) set if found.
inline bool find(const uint8_t* image, size_t size, const std::vector<Rc4Key>& keys, Blob& out,
                 Found* where = nullptr) {
    if (!image || size < BLOB_SIZE) return false;
    const uint8_t* h = expected_header();
    for (size_t p = 0; p + BLOB_SIZE <= size; ++p) {
        if (image[p] == 'R' && plausible(image + p)) {
            memcpy(out.data(), image + p, BLOB_SIZE);
            if (where) *where = Found{p, -1, 0};
            return true;
        }
    }
    if (keys.empty()) return false;
    // Every 4-byte window of the image, by value.
    std::unordered_multimap<uint32_t, uint32_t> windows;
    windows.reserve(size);
    for (size_t p = 0; p + BLOB_SIZE <= size; ++p) {
        uint32_t w;
        memcpy(&w, image + p, 4);
        windows.emplace(w, uint32_t(p));
    }
    uint32_t h4;
    memcpy(&h4, h, 4);
    for (size_t k = 0; k < keys.size(); ++k) {
        const std::vector<uint8_t> ks = rc4_keystream(keys[k].data(), keys[k].size(), size);
        for (size_t i = 0; i + BLOB_SIZE <= size; ++i) {
            uint32_t s4;
            memcpy(&s4, ks.data() + i, 4);
            auto range = windows.equal_range(h4 ^ s4);
            for (auto it = range.first; it != range.second; ++it) {
                const size_t p = it->second;
                if (p < i) continue;   // the region would start before the image
                Blob b;
                for (size_t j = 0; j < BLOB_SIZE; ++j) b[j] = image[p + j] ^ ks[i + j];
                if (!plausible(b.data())) continue;
                out = b;
                if (where) *where = Found{p, int(k), i};
                return true;
            }
        }
    }
    return false;
}

// The 16 bytes where a 256 KB retail image keeps the 2BL's inner key
// (offset 0x3FF9C of the top 256 KB, as the LLE boot path restores it),
// unless they are one repeated byte (NOP-filled, erased).
inline bool embedded_inner_key(const uint8_t* image, size_t size, Rc4Key& key) {
    constexpr size_t BLOCK = 0x40000, OFF = 0x3FF9C;
    if (size < BLOCK) return false;
    const uint8_t* k = image + (size - BLOCK) + OFF;
    bool varied = false;
    for (size_t i = 1; i < 16; ++i) varied |= k[i] != k[0];
    if (!varied) return false;
    memcpy(key.data(), k, 16);
    return true;
}

// The key from the BIOS file at `bios_path`, trying the RC4 keys in
// `keys`, the 16-byte files in `key_paths` (missing or malformed ones
// are skipped) and the image's embedded inner key.  `how` says where it
// was found, or why not.
inline bool load_from_bios(const std::string& bios_path, const std::vector<std::string>& key_paths, Blob& out,
                           std::string& how, std::vector<Rc4Key> keys = {}) {
    auto read = [](const std::string& path, std::vector<uint8_t>& data) {
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) return false;
        uint8_t buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) data.insert(data.end(), buf, buf + n);
        fclose(f);
        return true;
    };
    std::vector<uint8_t> image;
    if (!read(bios_path, image) || image.empty()) {
        how = "cannot read " + bios_path;
        return false;
    }
    if (image.size() > (16u << 20)) {
        how = bios_path + " is larger than 16 MB, not a BIOS image";
        return false;
    }
    for (const std::string& kp : key_paths) {
        std::vector<uint8_t> k;
        if (kp.empty() || !read(kp, k) || k.size() != 16) continue;
        Rc4Key key;
        memcpy(key.data(), k.data(), 16);
        keys.push_back(key);
    }
    if (Rc4Key k; embedded_inner_key(image.data(), image.size(), k)) keys.push_back(k);
    Found where;
    if (!find(image.data(), image.size(), keys, out, &where)) {
        how = "no public key found in " + bios_path +
              (keys.empty() ? " (in plain view; no RC4 key given)" : " (in plain view or under the RC4 keys tried)");
        return false;
    }
    char msg[160];
    if (where.key_index < 0)
        snprintf(msg, sizeof msg, "public key found at offset 0x%zX of the BIOS image", where.offset);
    else
        snprintf(msg, sizeof msg, "public key found at offset 0x%zX of the BIOS image, under RC4 key %d", where.offset,
                 where.key_index + 1);
    how = msg;
    return true;
}

}  // namespace systems::xbox::bios_pubkey
