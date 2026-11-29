#pragma once
// ---------------------------------------------------------------------------
// relaunch.hpp — what to boot after an HLE title's HalReturnToFirmware
// with a launch path (XLaunchNewImage): the image it names, with its
// LaunchDataPage, unless the title update policy turns it back to the disc
// image (title_updates.hpp).  The frontend and the headless runner boot the
// plan with boot_hle.
// ---------------------------------------------------------------------------
#include "xbox/hle/bootstrap.hpp"
#include "xbox/hle/title_updates.hpp"

#include <filesystem>
#include <string>

namespace xbox {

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

// `session`: how the user started the title (the disc image).  `fs`: the
// file system of the machine that asked (resolves the launch path).
inline RelaunchPlan plan_relaunch(const xbe::RelaunchRequest& rq, const xbe::HleFs& fs,
                                  const BootConfig& session) {
    RelaunchPlan plan;
    if (!rq.pending) return plan;
    const std::string raw = rq.raw_launch_path();
    xbe::RelaunchTarget t;
    t.nt_path = xbe::launch_path_to_nt(raw);
    const xbe::HleFs::Resolved r = fs.resolve(t.nt_path);
    std::error_code ec;
    const bool found = r.device >= 0 && !r.host.empty() && std::filesystem::is_regular_file(r.host, ec);
    t.host_path = r.host;
    t.on_hard_disk = fs.device_partition(r.device) >= 1;
    if (found) t.title_id_known = xbe::xbe_file_title_id(r.host, t.title_id);
    uint32_t disc_title_id = 0;
    const bool disc_known = xbe::xbe_file_title_id(session.xbe_path, disc_title_id);
    const xbe::RelaunchDecision d =
        xbe::decide_relaunch(session.title_updates, t, disc_known ? disc_title_id : ~t.title_id);

    plan.cfg = session;
    plan.cfg.launch_data_page.assign(rq.page.begin(), rq.page.end());
    plan.cfg.media_dir = session.xiso_path.empty() ? session_media_dir(session) : std::string();
    if (d.blocked) {
        // The disc image instead, its own path in the page.
        const std::string name = std::filesystem::path(session.xbe_path).filename().string();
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
        plan.message = "[hle] The title relaunched into " + t.nt_path + ", which is not there";
        return plan;
    }
    plan.cfg.xbe_path = r.host;
    plan.cfg.image_nt_path = t.nt_path;
    plan.ok = true;
    plan.message = "[hle] The title relaunched into " + t.nt_path;
    return plan;
}

} // namespace xbox
