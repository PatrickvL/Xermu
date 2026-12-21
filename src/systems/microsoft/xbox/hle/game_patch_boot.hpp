#pragma once
// ---------------------------------------------------------------------------
// game_patch_boot.hpp — a title's game patches (game_patch_rules.hpp decides
// which) at boot, for every kernel:
//
//  * HLE and the open-kernel hand-off (xkernel_boot.hpp) load the XBE
//    themselves: apply_game_patches() changes the bytes they read.
//  * A guest kernel reading the title from the DVD drive (BIOS LLE, a
//    relaunch under any guest kernel) reads sectors: patch_disc_image()
//    wraps the disc image in an overlay that serves the patched bytes of
//    each patched XBE on the disc (any directory).  The XDVDFS file is
//    contiguous, so a patch that keeps the XBE's size maps byte for byte; an
//    XBE whose size changes (an IPS / JMP append, a BPS of another size)
//    moves to sectors past the image's end, and its directory entry is
//    served with the new sector and size.
//  * nboxkrnl reads host files through its I/O channel (nboxkrnl_io.hpp),
//    which serves a patched copy of an XBE opened from the DVD device.
//
// A trainer (trainer.hpp) is no XBE patch: game_trainer() gives the blob
// the kernel starts the title's main thread at, HLE (bootstrap.hpp) and
// oxkrnl (xkernel_boot.hpp: XkBootInfo.pre_entry_pa) alike.
//
// Nothing changes on disk.  In online play only presentation patches apply
// (widescreen, HD resolution); the boot log names the others.
// ---------------------------------------------------------------------------
#include "systems/microsoft/xbox/hle/game_patch_rules.hpp"
#include "systems/microsoft/xbox/hle/xiso.hpp"
#include "systems/microsoft/xbox/online_session.hpp"
#include "vfs/file.hpp"

#include <algorithm>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace systems::inline microsoft::xbox {

// Applies the patches this XBE (file name `name`) gets.  Returns how many
// applied; `say` gets the [patch] lines; `video_modes` (if given) the
// console video modes they need (video_modes_of_patch) or'ed in.
template <class Say>
inline int apply_game_patches(const xbe::patches::Planner& planner, std::vector<uint8_t>& xbe, const std::string& name, Say&& say,
                              int* video_modes = nullptr) {
    if (planner.db().empty() || !planner.may_apply(xbe::patches::xbe_title_id(xbe))) return 0;
    const std::vector<xbe::patches::Enabled> list = planner.plan(xbe, online_session_active(), say);
    return list.empty() ? 0 : xbe::patches::apply_list(xbe, name, planner.dir(), list, say, video_modes);
}
template <class Say>
inline int apply_game_patches(std::vector<uint8_t>& xbe, const std::string& name, Say&& say, int* video_modes = nullptr) {
    return apply_game_patches(xbe::patches::Planner(xbe::patches::default_patch_dir()), xbe, name, say, video_modes);
}

// The trainer blob (trainer_blob) for this XBE, whose entry point is
// `entry`: the trainer picked for its title, with the options chosen;
// empty for none.  One trainer at a time: of several picked, the first.
template <class Say>
inline std::vector<uint8_t> game_trainer(const xbe::patches::Planner& planner, const std::vector<uint8_t>& xbe, uint32_t entry,
                                         Say&& say) {
    namespace xp = xbe::patches;
    if (planner.db().empty() || !planner.may_apply(xp::xbe_title_id(xbe))) return {};
    const std::vector<xp::Enabled> list = planner.plan(xbe, online_session_active(), say, true);
    for (size_t i = 1; i < list.size(); ++i) say(("[trainer] one trainer at a time: not loaded " + list[i].path).c_str());
    if (list.empty()) return {};
    const xp::Enabled& en = list[0];
    std::string data, err;
    xp::Trainer t;
    if (!xp::read_text(planner.dir() + "/" + en.path, data) ||
        !xp::parse_trainer(reinterpret_cast<const uint8_t*>(data.data()), data.size(), t, err)) {
        say(("[trainer] cannot load " + en.path + (err.empty() ? "" : ": " + err)).c_str());
        return {};
    }
    std::vector<bool> on(t.labels.size());
    for (size_t i = 0; i < on.size(); ++i)
        on[i] = std::find(en.sel.disable.begin(), en.sel.disable.end(), t.labels[i]) == en.sel.disable.end();
    char msg[160];
    snprintf(msg, sizeof msg, "[trainer] %s: %zu of %zu options on, from ", t.name.c_str(),
             size_t(std::count(on.begin(), on.end(), true)), on.size());
    say((msg + en.path).c_str());
    return xp::trainer_blob(t, on, entry);
}

// A file with some byte ranges replaced, and optionally more bytes past
// its end (`tail`, at offset base->size()).
class OverlayFile final : public vfs::File {
public:
    OverlayFile(vfs::FilePtr base, std::map<uint64_t, std::vector<uint8_t>> runs, std::vector<uint8_t> tail = {})
        : base_(std::move(base)), base_size_(base_->size()), runs_(std::move(runs)), tail_(std::move(tail)) {}
    uint64_t size() const override { return base_size_ + tail_.size(); }
    size_t read(uint64_t off, void* buf, size_t len) const override {
        uint8_t* out = static_cast<uint8_t*>(buf);
        size_t n = 0;
        if (off < base_size_) {
            n = base_->read(off, out, size_t(std::min<uint64_t>(len, base_size_ - off)));
            if (n && !runs_.empty()) overlay(off, out, n);
            if (n < len && off + n < base_size_) return n;    // a short read inside the base
        }
        const uint64_t at = off + n;
        if (n < len && at >= base_size_ && at - base_size_ < tail_.size()) {
            const size_t m = size_t(std::min<uint64_t>(len - n, tail_.size() - (at - base_size_)));
            std::memcpy(out + n, tail_.data() + (at - base_size_), m);
            n += m;
        }
        return n;
    }
    size_t runs() const { return runs_.size(); }

private:
    void overlay(uint64_t off, uint8_t* out, size_t n) const {
        const uint64_t end = off + n;
        // The first run that could reach `off`, then each run before `end`.
        auto it = runs_.upper_bound(off);
        if (it != runs_.begin()) --it;
        for (; it != runs_.end() && it->first < end; ++it) {
            const uint64_t rs = it->first, re = rs + it->second.size();
            if (re <= off) continue;
            const uint64_t s = std::max(rs, off), e = std::min(re, end);
            std::memcpy(out + (s - off), it->second.data() + (s - rs), size_t(e - s));
        }
    }
    vfs::FilePtr base_;
    uint64_t base_size_;
    std::map<uint64_t, std::vector<uint8_t>> runs_;
    std::vector<uint8_t> tail_;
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

// Every XBE on an XDVDFS disc (any directory, depth-limited), as
// {path below the root ('/' separated), entry}.
struct DiscXbe { std::string path; xbe::XisoImage::Entry entry; };
inline std::vector<DiscXbe> disc_xbes(const xbe::XisoImage& iso) {
    std::vector<DiscXbe> out;
    struct Dir { xbe::XisoImage::Entry e; std::string path; int depth; };
    std::vector<Dir> todo{{iso.root(), "", 0}};
    size_t dirs = 0;
    while (!todo.empty() && dirs < 4096) {
        Dir d = std::move(todo.back());
        todo.pop_back();
        ++dirs;
        for (const xbe::XisoImage::Entry& e : iso.list(d.e)) {
            const std::string p = d.path.empty() ? e.name : d.path + "/" + e.name;
            if (e.dir) {
                if (d.depth < 16) todo.push_back({e, p, d.depth + 1});
            } else if (e.size >= 0x200 && e.name.size() >= 5 &&
                       xbe::patches::lower(e.name.substr(e.name.size() - 4)) == ".xbe") {
                out.push_back({p, e});
            }
        }
    }
    std::sort(out.begin(), out.end(), [](const DiscXbe& a, const DiscXbe& b) { return a.path < b.path; });
    return out;
}

// A disc's default.xbe (empty when it has none or no XDVDFS volume).
inline std::vector<uint8_t> disc_default_xbe(vfs::FilePtr image) {
    xbe::XisoImage iso;
    xbe::XisoImage::Entry e;
    std::string err;
    std::vector<uint8_t> out;
    if (!image || !iso.open(std::move(image), "disc", err) || !iso.lookup("default.xbe", e) || e.dir || e.size > (256u << 20))
        return out;
    out.resize(e.size);
    if (iso.read(e, 0, out.data(), out.size()) != out.size()) out.clear();
    return out;
}

// The disc image with its patches applied to the XBEs on it; `image`
// itself when none applies (or it holds no XDVDFS volume).
template <class Say>
inline vfs::FilePtr patch_disc_image(vfs::FilePtr image, Say&& say, int* video_modes = nullptr) {
    if (!image) return image;
    const xbe::patches::Planner planner(xbe::patches::default_patch_dir());
    if (planner.db().empty()) return image;
    xbe::XisoImage iso;
    std::string err;
    if (!iso.open(image, "disc", err)) return image;
    constexpr uint64_t SECTOR = xbe::XisoImage::SECTOR;
    const uint64_t base = iso.partition_base();
    const uint64_t image_size = image->size();
    std::map<uint64_t, std::vector<uint8_t>> runs;
    std::vector<uint8_t> tail;      // moved XBEs, sector-aligned past the image's end
    int patched = 0, moved = 0;
    for (const DiscXbe& x : disc_xbes(iso)) {
        const xbe::XisoImage::Entry& e = x.entry;
        // The header first: the whole file only for a title a patch is for.
        std::vector<uint8_t> head(std::min<size_t>(e.size, 0x4000));
        head.resize(iso.read(e, 0, head.data(), head.size()));
        if (!planner.may_apply(xbe::patches::xbe_title_id(head))) continue;
        std::vector<uint8_t> orig(e.size);
        if (iso.read(e, 0, orig.data(), orig.size()) != orig.size()) continue;
        std::vector<uint8_t> xb = orig;
        if (!apply_game_patches(planner, xb, e.name, say, video_modes)) continue;
        if (xb.size() == orig.size()) {
            ++patched;
            const uint64_t at = base + uint64_t(e.sector) * SECTOR;
            for (auto& [off, bytes] : diff_runs(orig, xb)) runs[at + off] = std::move(bytes);
            continue;
        }
        // Another size: the XBE moves past the image's end (the image size
        // rounded up to a sector, as the partition counts sectors), and its
        // directory entry points there.
        auto round_up = [&](uint64_t v) { return (v + SECTOR - 1) / SECTOR * SECTOR; };
        const uint64_t start = round_up(image_size + tail.size());
        const uint64_t sector = (start - base) / SECTOR;
        if (sector > 0xFFFFFFFFull || xb.size() > 0xFFFFFFFFull) continue;
        tail.resize(size_t(start - image_size), 0);
        tail.insert(tail.end(), xb.begin(), xb.end());
        tail.resize(size_t(round_up(image_size + tail.size()) - image_size), 0);
        std::vector<uint8_t> ent(8);
        const uint32_t sec32 = uint32_t(sector), size32 = uint32_t(xb.size());
        std::memcpy(ent.data(), &sec32, 4);
        std::memcpy(ent.data() + 4, &size32, 4);
        runs[base + e.at + 4] = std::move(ent);
        ++patched;
        ++moved;
    }
    if (!patched) return image;
    char msg[200];
    snprintf(msg, sizeof msg, "[patch] the DVD drive serves %d patched XBE(s) (%zu byte runs over the image%s)", patched,
             runs.size(), moved ? ", resized ones past its end" : "");
    say(msg);
    return std::make_shared<OverlayFile>(std::move(image), std::move(runs), std::move(tail));
}

} // namespace systems::xbox
