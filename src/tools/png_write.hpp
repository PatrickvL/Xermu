#pragma once
// ---------------------------------------------------------------------------
// png_write.hpp — dependency-free PNG writer (RGB8 / RGBA8).
//
// The image data goes into uncompressed ("stored") deflate blocks, so no
// zlib is needed: files are about as big as the raw pixels, which is fine
// for captured frames.
// ---------------------------------------------------------------------------

#include <cstdint>
#include <cstdio>
#include <vector>

namespace png {

inline uint32_t crc32(const uint8_t* p, size_t n, uint32_t crc = 0) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        init = true;
    }
    crc = ~crc;
    for (size_t i = 0; i < n; ++i)
        crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

// The PNG of `channels` (3 = RGB, 4 = RGBA) 8-bit pixels, rows top to
// bottom, `stride` bytes apart; empty for a bad size or channel count.
inline std::vector<uint8_t> encode(uint32_t width, uint32_t height, uint32_t channels, const uint8_t* pixels,
                                   size_t stride) {
    if (width == 0 || height == 0 || (channels != 3 && channels != 4)) return {};

    auto be32 = [](std::vector<uint8_t>& v, uint32_t x) {
        v.push_back(uint8_t(x >> 24)); v.push_back(uint8_t(x >> 16));
        v.push_back(uint8_t(x >> 8));  v.push_back(uint8_t(x));
    };
    std::vector<uint8_t> out;
    auto chunk = [&](const char* type, const std::vector<uint8_t>& data) {
        be32(out, uint32_t(data.size()));
        size_t start = out.size();
        out.insert(out.end(), type, type + 4);
        out.insert(out.end(), data.begin(), data.end());
        be32(out, crc32(out.data() + start, out.size() - start));
    };

    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
    out.insert(out.end(), sig, sig + 8);

    std::vector<uint8_t> ihdr;
    be32(ihdr, width);
    be32(ihdr, height);
    ihdr.push_back(8);                              // bit depth
    ihdr.push_back(channels == 4 ? 6 : 2);          // colour type RGBA / RGB
    ihdr.push_back(0); ihdr.push_back(0); ihdr.push_back(0);
    chunk("IHDR", ihdr);

    // Raw scanlines: filter byte 0 + pixels.
    const size_t row_bytes = size_t(width) * channels;
    std::vector<uint8_t> raw;
    raw.reserve((row_bytes + 1) * height);
    for (uint32_t y = 0; y < height; ++y) {
        raw.push_back(0);
        const uint8_t* row = pixels + size_t(y) * stride;
        raw.insert(raw.end(), row, row + row_bytes);
    }

    // zlib stream of stored deflate blocks (max 65535 bytes each).
    std::vector<uint8_t> z;
    z.reserve(raw.size() + raw.size() / 65535 * 5 + 16);
    z.push_back(0x78); z.push_back(0x01);
    size_t pos = 0;
    do {
        size_t n = raw.size() - pos;
        if (n > 65535) n = 65535;
        bool last = pos + n == raw.size();
        z.push_back(last ? 1 : 0);
        z.push_back(uint8_t(n)); z.push_back(uint8_t(n >> 8));
        z.push_back(uint8_t(~n)); z.push_back(uint8_t(~n >> 8));
        z.insert(z.end(), raw.begin() + long(pos), raw.begin() + long(pos + n));
        pos += n;
    } while (pos < raw.size());
    uint32_t a = 1, b = 0;
    for (uint8_t c : raw) { a = (a + c) % 65521; b = (b + a) % 65521; }
    be32(z, (b << 16) | a);
    chunk("IDAT", z);
    chunk("IEND", {});
    return out;
}

// Write them to `path`.  Returns false if the file cannot be written.
inline bool write(const char* path, uint32_t width, uint32_t height,
                  uint32_t channels, const uint8_t* pixels, size_t stride) {
    const std::vector<uint8_t> out = encode(width, height, channels, pixels, stride);
    if (out.empty()) return false;
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    bool ok = fwrite(out.data(), 1, out.size(), f) == out.size();
    ok = (fclose(f) == 0) && ok;
    if (!ok) std::remove(path);   // no truncated file (a full disk)
    return ok;
}

} // namespace png
