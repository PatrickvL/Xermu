#pragma once
// ---------------------------------------------------------------------------
// game_patch_boot.hpp — the enabled game patches (game_patches.hpp) at boot,
// for every kernel:
//
//  * HLE and the open-kernel hand-off (xkernel_boot.hpp) load the XBE
//    themselves: apply_game_patches() changes the bytes they read.
//  * A guest kernel reading the title from the DVD drive (BIOS LLE, a
//    relaunch under any guest kernel) reads sectors: patch_disc_image()
//    wraps the disc image in an overlay that serves the patched bytes of
//    each patched XBE in the disc's root directory.  The XDVDFS file is
//    contiguous, so a patch that keeps the XBE's size maps byte for byte; one
//    that changes it (an IPS / JMP append, a BPS of another size) cannot
//    apply on a disc and says so.
//  * nboxkrnl reads host files through its I/O channel (nboxkrnl_io.hpp),
//    which serves a patched copy of an XBE opened from the DVD device.
//
// Nothing changes on disk, and nothing applies while online.
// ---------------------------------------------------------------------------
#include "xbox/hle/game_patches.hpp"
#include "xbox/hle/xiso.hpp"
#include "xbox/online_session.hpp"
#include "vfs/file.hpp"

#include <algorithm>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace xbox {

// Applies the enabled patches made for this XBE (file name `name`).  Returns
// how many applied; `say` gets the [patch] lines.
template <class Say>
inline int apply_game_patches(std::vector<uint8_t>& xbe, const std::string& name, Say&& say) {
    const std::string dir = xbe::patches::default_patch_dir();
    if (xbe::patches::enabled_list(dir).empty()) return 0;
    if (!xbe::patches::may_apply(dir, xbe::patches::xbe_title_id(xbe))) return 0;
    std::string why;
    if (!online_safe_allows("Game patches", &why)) {
        say(("[patch] " + why).c_str());
        return 0;
    }
    return xbe::patches::apply_enabled(xbe, name, dir, say);
}

// A file with some byte ranges replaced (the replacements never change its size).
class OverlayFile final : public vfs::File {
public:
    OverlayFile(vfs::FilePtr base, std::map<uint64_t, std::vector<uint8_t>> runs)
        : base_(std::move(base)), runs_(std::move(runs)) {}
    uint64_t size() const override { return base_->size(); }
    size_t read(uint64_t off, void* buf, size_t len) const override {
        const size_t n = base_->read(off, buf, len);
        if (!n || runs_.empty()) return n;
        const uint64_t end = off + n;
        // The first run that could reach `off`, then each run before `end`.
        auto it = runs_.upper_bound(off);
        if (it != runs_.begin()) --it;
        for (; it != runs_.end() && it->first < end; ++it) {
            const uint64_t rs = it->first, re = rs + it->second.size();
            if (re <= off) continue;
            const uint64_t s = std::max(rs, off), e = std::min(re, end);
            std::memcpy(static_cast<uint8_t*>(buf) + (s - off), it->second.data() + (s - rs), size_t(e - s));
        }
        return n;
    }
    size_t runs() const { return runs_.size(); }

private:
    vfs::FilePtr base_;
    std::map<uint64_t, std::vector<uint8_t>> runs_;
};

// The changed byte runs between two equal-size buffers (runs closer than
// `gap` bytes merge), as {offset, new bytes}.
inline std::vector<std::pair<uint64_t, std::vector<uint8_t>>> diff_runs(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b,
                                                                         size_t gap = 16) {
    std::vector<std::pair<uint64_t, std::vector<uint8_t>>> out;
    const size_t n = std::min(a.size(), b.size());
    for (size_t i = 0; i < n;) {
        if (a[i] == b[i]) { ++i; continue; }
        size_t j = i + 1, last = i;
        while (j < n && j - last <= gap) {
            if (a[j] != b[j]) last = j;
            ++j;
        }
        out.push_back({i, std::vector<uint8_t>(b.begin() + long(i), b.begin() + long(last + 1))});
        i = last + 1;
    }
    return out;
}

// The disc image with the enabled patches applied to the XBEs in its root
// directory; `image` itself when none applies (or it holds no XDVDFS volume).
template <class Say>
inline vfs::FilePtr patch_disc_image(vfs::FilePtr image, Say&& say) {
    const std::string dir = xbe::patches::default_patch_dir();
    if (!image || xbe::patches::enabled_list(dir).empty()) return image;
    xbe::XisoImage iso;
    std::string err;
    if (!iso.open(image, "disc", err)) return image;
    std::map<uint64_t, std::vector<uint8_t>> runs;
    int patched = 0;
    for (const xbe::XisoImage::Entry& e : iso.list(iso.root())) {
        if (e.dir || e.size < 0x200 || e.name.size() < 5 ||
            xbe::patches::lower(e.name.substr(e.name.size() - 4)) != ".xbe")
            continue;
        // The header first: the whole file only for a title a patch is for.
        std::vector<uint8_t> head(std::min<size_t>(e.size, 0x4000));
        head.resize(iso.read(e, 0, head.data(), head.size()));
        if (!xbe::patches::may_apply(dir, xbe::patches::xbe_title_id(head))) continue;
        std::vector<uint8_t> orig(e.size);
        if (iso.read(e, 0, orig.data(), orig.size()) != orig.size()) continue;
        std::vector<uint8_t> x = orig;
        if (!apply_game_patches(x, e.name, say)) continue;
        if (x.size() != orig.size()) {
            say(("[patch] not applied on the disc to " + e.name +
                 ": the patches change the XBE's size, which a disc image cannot hold (HLE boots apply them)").c_str());
            continue;
        }
        const uint64_t at = iso.partition_base() + uint64_t(e.sector) * xbe::XisoImage::SECTOR;
        for (auto& [off, bytes] : diff_runs(orig, x)) runs[at + off] = std::move(bytes);
        ++patched;
    }
    if (runs.empty()) return image;
    char msg[160];
    snprintf(msg, sizeof msg, "[patch] the DVD drive serves %d patched XBE(s) (%zu byte runs over the image)", patched, runs.size());
    say(msg);
    return std::make_shared<OverlayFile>(std::move(image), std::move(runs));
}

} // namespace xbox
