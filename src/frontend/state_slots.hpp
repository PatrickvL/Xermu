#pragma once
// ---------------------------------------------------------------------------
// state_slots.hpp — the frontend's save-state slots (doc/design/save-states.md,
// step 7): where a title's slot files are, their thumbnail, and the line
// the menu shows for each.  The file itself (framing, key, refusals) is
// the core's (systems/microsoft/xbox/save_state.hpp).
//
//   <user data dir>/states/<title id>/slot<N>.xsav
//
// <title id>: the certificate's, 8 hex digits; an XBE without one: "xbe-"
// and the first 16 hex digits of its SHA-1.  SDL-free (test_frontend).
// ---------------------------------------------------------------------------

#include "frontend/paths.hpp"
#include "tools/png_write.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <string>
#include <vector>

namespace frontend {

inline constexpr int kStateSlots = 4;

// The title's folder of slots ("" without a user data dir or a title).
// Without a title ID or XBE (a BIOS boot before its dashboard runs):
// `boot_kind` ("bios", "kernel") and the first 16 digits of `boot_sha1`,
// the BIOS's or kernel image's hash.
inline std::string state_slot_dir(const std::string& pref_dir, uint32_t title_id, const std::string& xbe_sha1,
                                  const char* boot_kind = "", const std::string& boot_sha1 = {}) {
    const bool boot = !title_id && xbe_sha1.size() < 16 && *boot_kind && boot_sha1.size() >= 16;
    if (pref_dir.empty() || (!title_id && xbe_sha1.size() < 16 && !boot)) return {};
    char id[48];
    if (title_id) std::snprintf(id, sizeof id, "%08X", title_id);
    else if (boot) std::snprintf(id, sizeof id, "%s-%.16s", boot_kind, boot_sha1.c_str());
    else std::snprintf(id, sizeof id, "xbe-%.16s", xbe_sha1.c_str());
    return path_to_utf8(path_from_utf8(pref_dir) / "states" / id);
}

inline std::string state_slot_path(const std::string& dir, int slot) {
    return dir.empty() ? std::string() : path_to_utf8(path_from_utf8(dir) / ("slot" + std::to_string(slot) + ".xsav"));
}

// The menu's line for a slot: "Slot 2: 2027-01-01 14:05" (the file's
// time, local), or "Slot 2: empty".
inline std::string state_slot_label(const std::string& dir, int slot) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path p = path_from_utf8(state_slot_path(dir, slot));
    const std::string head = "Slot " + std::to_string(slot) + ": ";
    if (dir.empty() || !fs::is_regular_file(p, ec)) return head + "empty";
    const auto ft = fs::last_write_time(p, ec);
    if (ec) return head + "saved";
    const auto sys = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        ft - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
    const std::time_t t = std::chrono::system_clock::to_time_t(sys);
    char when[32] = "saved";
    if (const std::tm* tm = std::localtime(&t)) std::strftime(when, sizeof when, "%Y-%m-%d %H:%M", tm);
    return head + when;
}

// A slot's thumbnail: the picture (rows of 4-byte pixels, B G R x, as the
// swapchain's readback has them) scaled down by a whole factor to at most
// `max_w` pixels wide (each pixel the mean of its box), as an RGB PNG.
inline std::vector<uint8_t> state_thumbnail_png(const uint8_t* bgrx, uint32_t w, uint32_t h, uint32_t max_w = 160) {
    if (!bgrx || !w || !h) return {};
    const uint32_t f = std::min(h, std::max<uint32_t>(1, (w + max_w - 1) / max_w));   // (whole boxes)
    const uint32_t tw = w / f, th = h / f;
    std::vector<uint8_t> rgb(size_t(tw) * th * 3);
    for (uint32_t y = 0; y < th; ++y)
        for (uint32_t x = 0; x < tw; ++x) {
            uint32_t sum[3] = {};
            for (uint32_t dy = 0; dy < f; ++dy)
                for (uint32_t dx = 0; dx < f; ++dx) {
                    const uint8_t* p = bgrx + (size_t(y * f + dy) * w + (x * f + dx)) * 4;
                    sum[0] += p[2];
                    sum[1] += p[1];
                    sum[2] += p[0];
                }
            for (int c = 0; c < 3; ++c) rgb[(size_t(y) * tw + x) * 3 + size_t(c)] = uint8_t(sum[c] / (f * f));
        }
    return png::encode(tw, th, 3, rgb.data(), size_t(tw) * 3);
}

} // namespace frontend
