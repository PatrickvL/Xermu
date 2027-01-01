#pragma once
// ---------------------------------------------------------------------------
// relaunch.hpp — what to boot after an HLE title's HalReturnToFirmware
// with a launch path (XLaunchNewImage): the image it names, with its
// LaunchDataPage, unless the title update policy turns it back to the disc
// image (title_updates.hpp).  The frontend and the headless runner boot the
// plan with boot_hle.
// ---------------------------------------------------------------------------
#include "systems/microsoft/xbox/hle/bootstrap.hpp"
#include "systems/microsoft/xbox/hle/title_updates.hpp"
#include "systems/microsoft/xbox/hle/xiso.hpp"
#include "systems/microsoft/xbox/media/dashboard.hpp"

#include <cstring>
#include <filesystem>
#include <set>
#include <string>

namespace systems::inline microsoft::xbox {

struct RelaunchPlan {
    bool        ok = false;       // cfg is bootable
    bool        blocked = false;  // a title update, turned back to the disc image
    BootConfig  cfg;
    std::string message;          // for the log (and a toast when blocked)
};

// The D: directory of a session: the media directory it was started with.
inline std::string session_media_dir(const BootConfig& session) {
    if (!session.media_dir.empty()) return session.media_dir;
    return std::filesystem::path(session.xbe_path).parent_path().string();
}

// The XBE a disc path boots (as boot_hle and boot_xdk_build take it): the
// one it names in an archive ("a.7z!/x.xbe": x.xbe), else default.xbe.
inline std::string disc_xbe_name(const std::string& path) {
    return archive_xbe_folder(path).empty() ? std::string("default.xbe") : vfs::filename(path);
}

// The title ID of that XBE on the disc `path` (an image, or a disc in an
// archive, as boot_hle opens it).
inline bool disc_xbe_title_id(const std::string& path, uint32_t& title_id) {
    std::string disc = path;
    if (const std::string dir = archive_xbe_folder(disc); !dir.empty()) disc = dir;
    xbe::XisoImage img;
    std::string err;
    xbe::XisoImage::Entry e;
    uint8_t hdr[0x120];
    if (!img.open(disc, err) || !img.lookup(disc_xbe_name(path), e) || e.dir ||
        img.read(e, 0, hdr, sizeof hdr) != sizeof hdr || std::memcmp(hdr, "XBEH", 4) != 0)
        return false;
    uint32_t base = 0, cert = 0;
    std::memcpy(&base, hdr + 0x104, 4);
    std::memcpy(&cert, hdr + 0x118, 4);
    return cert > base && img.read(e, uint64_t(cert - base) + 8, &title_id, 4) == 4;
}

// `session`: how the user started the title (the disc image).  `fs`: the
// file system of the machine that asked (resolves the launch path).
inline RelaunchPlan plan_relaunch(const xbe::RelaunchRequest& rq, const xbe::HleFs& fs,
                                  const BootConfig& session) {
    RelaunchPlan plan;
    if (!rq.pending) return plan;
    const std::string raw = rq.raw_launch_path();
    xbe::RelaunchTarget t;
    t.nt_path = rq.dashboard ? std::string(xbe::DASHBOARD_NT_PATH) : xbe::launch_path_to_nt(raw);
    const xbe::HleFs::Resolved r = fs.resolve(t.nt_path);
    std::error_code ec;
    std::string installed;   // the dashboard, put on C: first when it has none
    if (rq.dashboard && r.device >= 0 && !r.host.empty())
        installed = media::provide_dashboard(session.dashboards, session.dashboard_choice, rq.title_id(),
                                             std::filesystem::path(r.host).parent_path().string());
    // (On an XISO's D: the host path names a file in the image, HleFs::XISO_ROOT.)
    const bool found = r.device >= 0 && !r.host.empty() &&
                       (xbe::HleFs::in_image(r.host) ? fs.stat_host(r.host, true).exists && !fs.stat_host(r.host, true).dir
                                                     : std::filesystem::is_regular_file(r.host, ec));
    t.host_path = r.host;
    t.on_hard_disk = fs.device_partition(r.device) >= 1;
    if (found) t.title_id_known = xbe::xbe_file_title_id(r.host, t.title_id);
    // The disc: the session's XBE, or with a host dashboard given a disc
    // (the frontend's Open XISO) the disc's own XBE, which a blocked
    // relaunch boots instead of the dashboard when it can be read.  (Which
    // of the two asked is not known here: the dashboard's own launch of a
    // hard-disk copy with the disc's title ID is blocked too.)
    const bool dashboard_disc = !session.xiso_path.empty() && is_host_dashboard(session.xbe_path);
    uint32_t disc_title_id = 0;
    const bool disc_known = dashboard_disc ? disc_xbe_title_id(session.xiso_path, disc_title_id)
                                           : xbe::xbe_file_title_id(session.xbe_path, disc_title_id);
    // (A disc that cannot be read: the dashboard again, the drive empty.)
    const bool boot_disc = dashboard_disc && disc_known;
    const xbe::RelaunchDecision d =
        xbe::decide_relaunch(session.title_updates, t, disc_known ? disc_title_id : ~t.title_id);

    plan.cfg = session;
    plan.cfg.launch_data_page.assign(rq.page.begin(), rq.page.end());
    plan.cfg.media_dir = session.xiso_path.empty() ? session_media_dir(session) : std::string();
    if (d.blocked) {
        // The disc image instead, its own path in the page.
        const std::string name = boot_disc              ? disc_xbe_name(session.xiso_path)
                                 : session.xbe_path.empty() ? std::string("default.xbe")   // a direct XISO boot
                                                            : std::filesystem::path(session.xbe_path).filename().string();
        if (boot_disc) plan.cfg.xbe_path.clear();   // the disc's XBE, not the dashboard
        xbe::RelaunchRequest page = rq;
        page.set_launch_path("\\Device\\CdRom0;" + name);
        plan.cfg.launch_data_page.assign(page.page.begin(), page.page.end());
        plan.cfg.image_nt_path.clear();
        plan.blocked = plan.ok = true;
        plan.message = "[hle] Title update blocked: the title relaunched into " + t.nt_path + " (" + d.why +
                       "); starting the disc image " + name + " instead";
        return plan;
    }
    if (!found) {
        plan.message = "[hle] The title relaunched into " + t.nt_path + ", which is not there" +
                       (installed.empty() ? "" : " (" + installed + ")");
        return plan;
    }
    if (!installed.empty()) xlog::print(xlog::Level::info, "%s\n", installed.c_str());
    plan.cfg.xbe_path = r.host;
    plan.cfg.image_nt_path = t.nt_path;
    plan.ok = true;
    plan.message = "[hle] The title relaunched into " + t.nt_path;
    return plan;
}

// Any reboot keeps the EEPROM: the user settings the last image saved go
// to the next boot in `cfg` (with those it was started with).
inline void carry_saved_settings(const xbe::XbeHeap& heap, BootConfig& cfg) {
    cfg.saved_settings.assign(heap.saved_settings.begin(), heap.saved_settings.end());
}

// A quick reboot (HalReturnToFirmware(QuickReboot)) keeps the pages the
// image persisted (MmPersistContiguousMemory) and the saved frame buffer
// address (AvSetSavedDataAddress): hand them to the next boot in `cfg`,
// as the launch data page is.  The frame buffer's allocation is kept with
// it even if not persisted page by page.  A page that went back to the
// allocator is not kept, and a full reboot keeps nothing.  Ranges are split
// where allocations start, so each can still be freed on its own.
inline void carry_persisted_memory(const xbe::XbeHeap& heap, const Executor& exec, uint32_t routine,
                                   BootConfig& cfg) {
    cfg.persisted_memory.clear();
    cfg.av_saved_data = 0;
    if (routine != 2) return;   // ReturnFirmwareQuickReboot only
    std::set<uint32_t> pages = heap.persisted_pages;
    if (heap.av_saved_data) {
        const uint32_t fb = unpaged_alias(exec.ctx, heap.av_saved_data);
        const uint32_t size = heap.allocation_size(fb);
        if (size && in_ram(exec.ctx, fb, size))
            for (uint32_t p = fb >> 12; p <= (fb + size - 1) >> 12; ++p) pages.insert(p);
    }
    auto is_free = [&](uint32_t pa) { return heap.pages.is_free(pa >> 12); };
    PersistedRange* run = nullptr;
    uint32_t run_end = 0;
    for (uint32_t p : pages) {
        const uint32_t pa = p << 12;
        if (pa >= exec.ram_size || is_free(pa)) { run = nullptr; continue; }
        if (!run || pa != run_end || heap.block_sizes.count(pa)) {
            cfg.persisted_memory.push_back({pa, {}});
            run = &cfg.persisted_memory.back();
        }
        run->data.insert(run->data.end(), exec.phys + pa, exec.phys + pa + 0x1000);
        run_end = pa + 0x1000;
    }
    if (!cfg.persisted_memory.empty()) cfg.av_saved_data = heap.av_saved_data;
}

// The next boot after an HLE title's relaunch: the plan, carrying what a
// reboot keeps (the persisted pages and saved frame buffer of a quick
// reboot, the EEPROM's user settings) and the board it showed (the board
// never changes in a run) from the machine that asked.  Used by the
// frontend and xermu_capture.
inline RelaunchPlan plan_relaunch_carrying(const xbe::XbeHeap& heap, const Executor& exec,
                                           const BootConfig& session, const BoardChoice& board) {
    RelaunchPlan plan = plan_relaunch(heap.relaunch, heap.fs, session);
    if (plan.ok) {
        plan.cfg.options.board = board;
        plan.cfg.board_carried = true;
        carry_persisted_memory(heap, exec, heap.relaunch.routine, plan.cfg);
        carry_saved_settings(heap, plan.cfg);
    }
    return plan;
}

} // namespace systems::xbox
