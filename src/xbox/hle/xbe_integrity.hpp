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
// All 13 retail titles of the test corpus pass except Gauntlet Dark Legacy,
// whose .text does not match its digest.
// ---------------------------------------------------------------------------
#include "xbox/sha1.hpp"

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

inline XbeIntegrity check_xbe_integrity(const std::string& host_path) {
    XbeIntegrity r;
    FILE* f = fopen(host_path.c_str(), "rb");
    if (!f) return r;
    std::vector<uint8_t> data;
    if (fseek(f, 0, SEEK_END) == 0) {
        const long n = ftell(f);
        if (n > 0 && n < (256l << 20) && fseek(f, 0, SEEK_SET) == 0) {
            data.resize(size_t(n));
            if (fread(data.data(), 1, data.size(), f) != data.size()) data.clear();
        }
    }
    fclose(f);
    auto rd32 = [&](size_t off, uint32_t& v) {
        if (off + 4 > data.size()) return false;
        memcpy(&v, data.data() + off, 4);
        return true;
    };
    uint32_t base = 0, count = 0, headers = 0;
    if (data.size() < 0x178 || memcmp(data.data(), "XBEH", 4) != 0 || !rd32(0x104, base) ||
        !rd32(0x11C, count) || !rd32(0x120, headers) || headers < base || count > 1024)
        return r;
    const size_t table = headers - base;
    if (table + size_t(count) * 56 > data.size()) return r;
    r.readable = true;
    for (uint32_t i = 0; i < count; ++i) {
        const size_t h = table + size_t(i) * 56;
        uint32_t raw_addr = 0, raw_size = 0, name_addr = 0;
        rd32(h + 0x0C, raw_addr);
        rd32(h + 0x10, raw_size);
        rd32(h + 0x14, name_addr);
        if (uint64_t(raw_addr) + raw_size > data.size()) {
            r.modified = true;
            r.detail = "a section lies past the end of the file";
            return r;
        }
        using namespace sha1_detail;
        SHA1_CTX ctx;
        sha1_init(&ctx);
        sha1_update(&ctx, reinterpret_cast<const uint8_t*>(&raw_size), 4);
        sha1_update(&ctx, data.data() + raw_addr, raw_size);
        uint8_t digest[20];
        sha1_final(&ctx, digest);
        if (memcmp(digest, data.data() + h + 0x24, 20) != 0) {
            std::string name = "#" + std::to_string(i);
            if (name_addr > base && name_addr - base < data.size()) {
                const char* p = reinterpret_cast<const char*>(data.data() + (name_addr - base));
                name = std::string(p, strnlen(p, std::min<size_t>(16, data.size() - (name_addr - base))));
            }
            r.modified = true;
            r.detail = "section " + name + " does not match its digest";
            return r;
        }
    }
    return r;
}

} // namespace xbe
