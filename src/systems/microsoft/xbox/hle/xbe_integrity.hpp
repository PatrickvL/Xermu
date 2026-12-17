#pragma once
// ---------------------------------------------------------------------------
// xbe_integrity.hpp — is an XBE on disk as it was mastered?
//
// Each XBE section header carries the SHA-1 of the section's raw data,
// computed over the 32-bit raw size followed by the data (the digest the
// kernel checks for signed media).  A patched image (a framerate unlock, a
// tick-rate or gameplay patch, a crack) that leaves its headers alone fails
// it.  A patcher that also rewrote the digests would break the header's RSA
// signature instead, which is not checked here (no public key ships with
// Xermu), so this finds most patched images, not all.
//
// Good retail dumps pass.  A bad dump fails it too: FIFA 07's .text, whose
// corrupt bytes run a stray RETF.
// ---------------------------------------------------------------------------
#include "systems/microsoft/xbox/sha1.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace xbe {

struct XbeIntegrity {
    bool        readable = false;   // an XBE whose headers could be read
    bool        modified = false;   // a section does not match its digest
    std::string detail;             // the first such section, for the log
};

// The check over a reader: read(offset, buffer, length) gives the bytes at
// `offset` (true when all of them are there).  The sections are hashed in
// 64 KB pieces: nothing is held but the section table.
template <typename Read>
inline XbeIntegrity check_xbe_integrity_with(uint64_t size, Read&& read) {
    XbeIntegrity r;
    uint8_t head[0x124];
    uint32_t base = 0, count = 0, headers = 0;
    if (size < 0x178 || !read(0, head, sizeof head) || memcmp(head, "XBEH", 4) != 0) return r;
    memcpy(&base, head + 0x104, 4);
    memcpy(&count, head + 0x11C, 4);
    memcpy(&headers, head + 0x120, 4);
    if (headers < base || count > 1024) return r;
    const uint64_t table = headers - base;
    std::vector<uint8_t> sh(size_t(count) * 56);
    if (table + sh.size() > size || !read(table, sh.data(), sh.size())) return r;
    r.readable = true;
    std::vector<uint8_t> piece(64 << 10);
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* h = sh.data() + size_t(i) * 56;
        uint32_t raw_addr = 0, raw_size = 0, name_addr = 0;
        memcpy(&raw_addr, h + 0x0C, 4);
        memcpy(&raw_size, h + 0x10, 4);
        memcpy(&name_addr, h + 0x14, 4);
        if (uint64_t(raw_addr) + raw_size > size) {
            r.modified = true;
            r.detail = "a section lies past the end of the file";
            return r;
        }
        using namespace sha1_detail;
        SHA1_CTX ctx;
        sha1_init(&ctx);
        sha1_update(&ctx, reinterpret_cast<const uint8_t*>(&raw_size), 4);
        bool ok = true;
        for (uint32_t done = 0; ok && done < raw_size;) {
            const uint32_t n = std::min<uint32_t>(raw_size - done, uint32_t(piece.size()));
            ok = read(uint64_t(raw_addr) + done, piece.data(), n);
            sha1_update(&ctx, piece.data(), n);
            done += n;
        }
        uint8_t digest[20];
        sha1_final(&ctx, digest);
        if (!ok || memcmp(digest, h + 0x24, 20) != 0) {
            std::string name = "#" + std::to_string(i);
            char text[17] = {};
            if (name_addr > base && name_addr - base < size &&
                read(name_addr - base, reinterpret_cast<uint8_t*>(text),
                     size_t(std::min<uint64_t>(16, size - (name_addr - base)))))
                name = std::string(text, strnlen(text, 16));
            r.modified = true;
            r.detail = "section " + name + " does not match its digest";
            return r;
        }
    }
    return r;
}

// An XBE file on the host, read in pieces.
inline XbeIntegrity check_xbe_integrity(const std::string& host_path) {
    FILE* f = fopen(host_path.c_str(), "rb");
    if (!f) return {};
    XbeIntegrity r;
    if (fseek(f, 0, SEEK_END) == 0) {
        const long n = ftell(f);
        if (n > 0)
            r = check_xbe_integrity_with(uint64_t(n), [f](uint64_t off, uint8_t* buf, size_t len) {
                return fseek(f, long(off), SEEK_SET) == 0 && fread(buf, 1, len, f) == len;
            });
    }
    fclose(f);
    return r;
}

// An XBE already in memory (the image the loader read).
inline XbeIntegrity check_xbe_integrity(const uint8_t* data, size_t size) {
    return check_xbe_integrity_with(size, [data, size](uint64_t off, uint8_t* buf, size_t len) {
        if (off > size || len > size - off) return false;
        if (len) memcpy(buf, data + off, len);   // (data may be null when empty)
        return true;
    });
}

} // namespace xbe
