#pragma once
// UCS-2 text in Xbox structures (XBE certificate titles, save names).
#include <cstddef>
#include <cstdint>
#include <string>

namespace xbe {

// Convert a UCS-2 (little-endian) string to UTF-8.
inline std::string ucs2_to_utf8(const uint16_t* src, size_t max_chars) {
    std::string out;
    for (size_t i = 0; i < max_chars && src[i]; ++i) {
        uint16_t ch = src[i];
        if (ch < 0x80) {
            out += (char)ch;
        } else if (ch < 0x800) {
            out += (char)(0xC0 | (ch >> 6));
            out += (char)(0x80 | (ch & 0x3F));
        } else {
            out += (char)(0xE0 | (ch >> 12));
            out += (char)(0x80 | ((ch >> 6) & 0x3F));
            out += (char)(0x80 | (ch & 0x3F));
        }
    }
    return out;
}

} // namespace xbe
