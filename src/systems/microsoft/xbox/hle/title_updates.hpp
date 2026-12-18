#pragma once
// ---------------------------------------------------------------------------
// title_updates.hpp — Xbox Live title updates: the policy that keeps them
// from being installed or run, and the relaunch (XLaunchNewImage) plumbing
// they go through.
//
// How a title update works on the Xbox (from the XAPI and XONLINE code in
// the titles themselves, e.g. Ultra Bust-A-Move, XDK 5849):
//
//  * Install.  When sign-in reports a required update, the title calls
//    XOnlineTitleUpdate, which reboots (XLaunchNewImage) into the update
//    installer: T:\$u\update.xbe if a valid one is on the hard disk, else
//    D:\update.xbe from the disc (Live titles ship one).  The installer
//    downloads the update into the title's own T:\$u directory, which is
//    \Device\Harddisk0\Partition1\TDATA\<title id>\$u, with a signed
//    contentmeta.xbx describing it.
//  * Run.  Every boot, XAPI's start-up code in the disc XBE checks
//    T:\$u\contentmeta.xbx (signature, the title id, the base versions the
//    update applies to) and then T:\$u\<its own name>, e.g. default.xbe
//    (same title id); when both check out it relaunches into
//    \Device\Harddisk0\Partition1\TDATA\<title id>\$u\default.xbe with the
//    same launch data.  It only does so for an image started from D:
//    (XeImageFileName under the D: device).
//  * Relaunch.  XLaunchNewImage writes LaunchDataPage (a 4 KB page from
//    MmAllocateContiguousMemory: launch type at +0, title id at +4,
//    szLaunchPath[520] at +8 as "<directory>;<file>" or a full NT path,
//    flags at +0x210, launch data at +0x400) and calls
//    HalReturnToFirmware(ReturnFirmwareQuickReboot); the next image finds
//    the page through the LaunchDataPage export.  XAPI accepts D:\... and
//    T:\$u\... (and Y:\... for the dashboard) as launch paths.
//
// Blocking (the default) therefore hides T:\$u (TDATA\<id>\$u on the hard
// disk) from the guest: opens find nothing, so the start-up check fails as
// on a console without an update and the disc image keeps running; creating
// anything there fails with STATUS_DISK_FULL, so an installer gives up with
// its own "not enough space" error.  Nothing on the host is deleted or
// changed.  A relaunch into an update image anyway (an installer, or an
// image on the hard disk with the disc title's id) boots the disc's own
// image instead.  $c (downloadable content) and UDATA (saves) are not
// affected.
// ---------------------------------------------------------------------------
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

namespace xbe {

enum class TitleUpdatePolicy : uint8_t {
    Block,   // updates are neither installed nor run (default)
    Allow,   // as a console: titles download and run their updates
};

inline const char* title_update_policy_name(TitleUpdatePolicy p) {
    return p == TitleUpdatePolicy::Allow ? "allow" : "block";
}

// "block" / "allow" (any case).  False for anything else (out unchanged).
inline bool parse_title_update_policy(std::string_view v, TitleUpdatePolicy& out) {
    auto eq = [&](const char* w) {
        size_t n = strlen(w);
        if (v.size() != n) return false;
        for (size_t i = 0; i < n; ++i)
            if (tolower((unsigned char)v[i]) != w[i]) return false;
        return true;
    };
    if (eq("block")) { out = TitleUpdatePolicy::Block; return true; }
    if (eq("allow")) { out = TitleUpdatePolicy::Allow; return true; }
    return false;
}

// XERMU_TITLE_UPDATES=block|allow: true (and `out`) when set to either.
inline bool title_update_policy_env(TitleUpdatePolicy& out) {
    const char* e = std::getenv("XERMU_TITLE_UPDATES");
    return e && *e && parse_title_update_policy(e, out);
}
// The policy XERMU_TITLE_UPDATES asks for, else `fallback`.
inline TitleUpdatePolicy title_update_policy_from_env(TitleUpdatePolicy fallback = TitleUpdatePolicy::Block) {
    TitleUpdatePolicy p = fallback;
    title_update_policy_env(p);
    return p;
}

// A path relative to the data partition (Partition1, E:) is a title's
// update directory, TDATA\<8 hex digits>\$u, or lies inside it.  Either
// separator; any case.
inline bool is_title_update_rel_path(std::string_view rel) {
    auto sep = [](char c) { return c == '\\' || c == '/'; };
    while (!rel.empty() && sep(rel.front())) rel.remove_prefix(1);
    auto next = [&](std::string_view& comp) {
        size_t n = 0;
        while (n < rel.size() && !sep(rel[n])) ++n;
        comp = rel.substr(0, n);
        rel.remove_prefix(n);
        while (!rel.empty() && sep(rel.front())) rel.remove_prefix(1);
        return !comp.empty();
    };
    auto ieq = [](std::string_view a, const char* b) {
        if (a.size() != strlen(b)) return false;
        for (size_t i = 0; i < a.size(); ++i)
            if (tolower((unsigned char)a[i]) != b[i]) return false;
        return true;
    };
    std::string_view c;
    if (!next(c) || !ieq(c, "tdata")) return false;
    if (!next(c) || c.size() != 8) return false;
    for (char ch : c) if (!isxdigit((unsigned char)ch)) return false;
    return next(c) && ieq(c, "$u");
}

// The same for a full Xbox object name:
// \Device\Harddisk0\Partition1\TDATA\<id>\$u\...
inline bool is_title_update_nt_path(std::string_view nt) {
    static constexpr const char kPart1[] = "\\device\\harddisk0\\partition1";
    constexpr size_t n = sizeof(kPart1) - 1;
    if (nt.size() <= n) return false;
    for (size_t i = 0; i < n; ++i) {
        char a = (char)tolower((unsigned char)nt[i]);
        if (a == '/') a = '\\';
        if (a != kPart1[i]) return false;
    }
    if (nt[n] != '\\' && nt[n] != '/') return false;
    return is_title_update_rel_path(nt.substr(n));
}

// ---- Launch data page (LAUNCH_DATA_PAGE) ----------------------------------
inline constexpr uint32_t LAUNCH_DATA_PAGE_SIZE     = 0x1000;
inline constexpr uint32_t LDP_OFF_LAUNCH_DATA_TYPE  = 0x000;
inline constexpr uint32_t LDP_OFF_TITLE_ID          = 0x004;
inline constexpr uint32_t LDP_OFF_LAUNCH_PATH       = 0x008;
inline constexpr uint32_t LDP_LAUNCH_PATH_SIZE      = 520;
inline constexpr uint32_t LDP_OFF_FLAGS             = 0x210;

// A HalReturnToFirmware(Reboot / QuickReboot) with a launch path: the image
// to start next, and the page to hand it.
struct RelaunchRequest {
    bool     pending = false;
    uint32_t routine = 0;   // RETURN_FIRMWARE
    // Every HalReturnToFirmware call's routine, with or without a launch
    // path (-1 none): an empty path on a reboot asks for the dashboard,
    // which titles do for their disc and system error screens.
    int32_t  firmware_return = -1;
    std::array<uint8_t, LAUNCH_DATA_PAGE_SIZE> page{};
    // A reboot without a launch path starts the dashboard (C:\xboxdash.xbe)
    // when one is there or can be installed (boot_hle sets
    // dashboard_available; plan_relaunch installs it).
    bool dashboard = false;
    bool dashboard_available = false;

    std::string raw_launch_path() const {
        const char* p = reinterpret_cast<const char*>(page.data() + LDP_OFF_LAUNCH_PATH);
        return std::string(p, strnlen(p, LDP_LAUNCH_PATH_SIZE));
    }
    uint32_t title_id() const {
        uint32_t v; memcpy(&v, page.data() + LDP_OFF_TITLE_ID, 4); return v;
    }
    void set_launch_path(const std::string& path) {
        char* p = reinterpret_cast<char*>(page.data() + LDP_OFF_LAUNCH_PATH);
        memset(p, 0, LDP_LAUNCH_PATH_SIZE);
        memcpy(p, path.data(), std::min<size_t>(path.size(), LDP_LAUNCH_PATH_SIZE - 1));
    }
};

inline constexpr const char* DASHBOARD_NT_PATH = "\\Device\\Harddisk0\\Partition2\\xboxdash.xbe";

// szLaunchPath as an Xbox object name: "<directory>;<file>" (XAPI's form
// for D:\ images) becomes "<directory>\<file>"; a full path stays.
inline std::string launch_path_to_nt(const std::string& raw) {
    size_t semi = raw.find(';');
    if (semi == std::string::npos) return raw;
    std::string dir = raw.substr(0, semi), file = raw.substr(semi + 1);
    while (!dir.empty() && (dir.back() == '\\' || dir.back() == '/')) dir.pop_back();
    while (!file.empty() && (file.front() == '\\' || file.front() == '/')) file.erase(0, 1);
    return dir + "\\" + file;
}

// The certificate's title id of an XBE file on the host.  False if the
// file is not a readable XBE.
inline bool xbe_file_title_id(const std::string& host_path, uint32_t& title_id) {
    FILE* f = fopen(host_path.c_str(), "rb");
    if (!f) return false;
    uint8_t hdr[0x120];
    bool ok = fread(hdr, 1, sizeof hdr, f) == sizeof hdr && memcmp(hdr, "XBEH", 4) == 0;
    if (ok) {
        uint32_t base, cert;
        memcpy(&base, hdr + 0x104, 4);
        memcpy(&cert, hdr + 0x118, 4);
        ok = cert > base && fseek(f, long(cert - base + 8), SEEK_SET) == 0 &&
             fread(&title_id, 1, 4, f) == 4;
    }
    fclose(f);
    return ok;
}

// Where a relaunch goes.
struct RelaunchTarget {
    std::string nt_path;          // the image's Xbox object name
    std::string host_path;        // its host file
    bool        on_hard_disk = false;
    bool        title_id_known = false;
    uint32_t    title_id = 0;     // its certificate's
};
struct RelaunchDecision {
    bool        blocked = false;  // a title update: start the disc image instead
    std::string why;              // for the log, when blocked
};

// The policy's verdict on a relaunch into `t` by a session started from a
// disc image with title id `disc_title_id`.  Under Block, an image in a
// TDATA\<id>\$u directory, or any image on the hard disk with the disc
// title's id, is an update.  Disc images (D:\other.xbe) always launch.
inline RelaunchDecision decide_relaunch(TitleUpdatePolicy policy, const RelaunchTarget& t,
                                        uint32_t disc_title_id) {
    RelaunchDecision d;
    if (policy != TitleUpdatePolicy::Block) return d;
    if (is_title_update_nt_path(t.nt_path)) {
        d.blocked = true;
        d.why = "a downloaded title update";
    } else if (t.on_hard_disk && t.title_id_known && t.title_id == disc_title_id) {
        d.blocked = true;
        char buf[96];
        snprintf(buf, sizeof buf, "an image on the hard disk with the disc title's id %08X", disc_title_id);
        d.why = buf;
    }
    return d;
}

} // namespace xbe
