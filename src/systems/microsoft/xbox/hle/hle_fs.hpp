#pragma once
// ---------------------------------------------------------------------------
// hle_fs.hpp — host-backed Xbox file system for the HLE kernel.
//
// Resolves Xbox object names (\??\D:\..., \Device\Harddisk0\Partition1\...)
// through symbolic links (IoCreateSymbolicLink, as XAPI creates for T:, U:
// and Z:) to devices, and devices to host directories:
//
//   \Device\CdRom0                  title media (the XBE's directory, or an
//                                   XISO image: set_dvd_image), read-only
//   \Device\Harddisk0\Partition1-5  <hdd_dir>/Partition1 .. Partition5
//   \Device\Harddisk0\Partition0    raw disk; sectors kept in <hdd_dir>/partition0.bin
//
// Opening a partition itself (no path after the device name) gives a raw
// volume handle: reads return zeros (or what was written), and a FATX boot
// sector written to offset 0 formats the volume — its host directory is
// emptied, as XAPI's utility drive format expects.
//
// The guest structures follow the Xbox kernel (ANSI names, OBJECT_STRING
// {USHORT Length, USHORT MaximumLength, PCHAR Buffer}).
//
// Title updates (title_updates.hpp): under TitleUpdatePolicy::Block the
// update directories TDATA\<title id>\$u on Partition1 are hidden — opens
// and enumerations do not find them, creating there fails with
// STATUS_DISK_FULL — and their host files are left as they are.
// ---------------------------------------------------------------------------
#include "systems/microsoft/xbox/hdd_layout.hpp"
#include "systems/microsoft/xbox/hle/hdd_content_hashes.hpp"
#include "systems/microsoft/xbox/hle/title_updates.hpp"
#include "systems/microsoft/xbox/hle/xiso.hpp"
#include "systems/microsoft/xbox/io_activity.hpp"
#include "systems/microsoft/xbox/sha1.hpp"
#include "cpu/log.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include "systems/microsoft/xbox/kernel/xboxkrnl.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <chrono>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <unordered_map>
#include <vector>

namespace xbe {

// The status codes the file system returns (values: xboxkrnl.hpp).
namespace fs_status {
constexpr uint32_t SUCCESS                = xboxkrnl::status::X_STATUS_SUCCESS;
constexpr uint32_t NO_MORE_FILES          = xboxkrnl::status::X_STATUS_NO_MORE_FILES;
constexpr uint32_t INVALID_HANDLE         = xboxkrnl::status::X_STATUS_INVALID_HANDLE;
constexpr uint32_t INVALID_PARAMETER      = xboxkrnl::status::X_STATUS_INVALID_PARAMETER;
constexpr uint32_t END_OF_FILE            = xboxkrnl::status::X_STATUS_END_OF_FILE;
constexpr uint32_t ACCESS_DENIED          = xboxkrnl::status::X_STATUS_ACCESS_DENIED;
constexpr uint32_t OBJECT_NAME_INVALID    = xboxkrnl::status::X_STATUS_OBJECT_NAME_INVALID;
constexpr uint32_t OBJECT_NAME_NOT_FOUND  = xboxkrnl::status::X_STATUS_OBJECT_NAME_NOT_FOUND;
constexpr uint32_t OBJECT_NAME_COLLISION  = xboxkrnl::status::X_STATUS_OBJECT_NAME_COLLISION;
constexpr uint32_t OBJECT_PATH_NOT_FOUND  = xboxkrnl::status::X_STATUS_OBJECT_PATH_NOT_FOUND;
constexpr uint32_t DISK_FULL              = xboxkrnl::status::X_STATUS_DISK_FULL;
constexpr uint32_t MEDIA_WRITE_PROTECTED  = xboxkrnl::status::X_STATUS_MEDIA_WRITE_PROTECTED;
constexpr uint32_t FILE_IS_A_DIRECTORY    = xboxkrnl::status::X_STATUS_FILE_IS_A_DIRECTORY;
constexpr uint32_t NOT_A_DIRECTORY        = xboxkrnl::status::X_STATUS_NOT_A_DIRECTORY;
constexpr uint32_t DIRECTORY_NOT_EMPTY    = xboxkrnl::status::X_STATUS_DIRECTORY_NOT_EMPTY;
constexpr uint32_t INVALID_DEVICE_REQUEST = xboxkrnl::status::X_STATUS_INVALID_DEVICE_REQUEST;
constexpr uint32_t NOT_IMPLEMENTED        = xboxkrnl::status::X_STATUS_NOT_IMPLEMENTED;
// The title media's drive without a disc (tray open, or closed and empty),
// and a file opened on a disc taken out since (set_dvd_tray, set_dvd_image).
constexpr uint32_t NO_MEDIA_IN_DEVICE     = 0xC0000013u;
constexpr uint32_t SHARING_VIOLATION      = 0xC0000043u;
constexpr uint32_t FILE_INVALID           = 0xC0000098u;
} // namespace fs_status

// Bounds-checked access to guest physical memory.
// Guest memory by virtual address (see gptr in hle_kernel.hpp): `ram` is
// the physical RAM view (Executor::phys) and `alias`, when set, maps a
// virtual address to its physical one (unpaged_alias: the 0x80000000 /
// 0xF0000000 views, the remapped XBE image).
struct GuestMem {
    uint8_t* ram  = nullptr;
    uint32_t size = 0;
    uint32_t (*alias)(const void* user, uint32_t va) = nullptr;
    const void* alias_user = nullptr;
    // The executor's prepare_host_write() before a write (RAM watches, a
    // pending GPU read's flush): set by guest_mem(exec).
    void (*prepare)(void* user, uint32_t pa, uint32_t size) = nullptr;
    void* prepare_user = nullptr;
    void prepare_write(uint32_t pa, uint32_t n) const { if (prepare) prepare(prepare_user, pa, n); }

    uint32_t pa(uint32_t addr) const { return alias ? alias(alias_user, addr) : addr; }
    // Every byte of [addr, addr + len) is RAM.  Pages of page-mapped memory
    // may be scattered, so there is no host pointer to a guest range: copy
    // with read / write / move, which go a page at a time.
    bool ok(uint32_t addr, uint32_t len) const { return each_page(addr, len, [](uint32_t, uint32_t, uint32_t) {}); }
    // Copy [addr, addr + len) out of / into guest memory a page at a time,
    // so a range across scattered pages reads and writes their own RAM.
    // False, and nothing copied, if some page is not RAM.
    template <class F>
    bool each_page(uint32_t addr, uint32_t len, F&& fn) const {
        if (addr == 0 || len > size) return false;
        if (len - 1 < 0x1000u - (addr & 0xFFFu)) {   // within one page (most accesses): one translation
            const uint32_t p = pa(addr);
            if (p > size - len) return false;
            fn(p, 0u, len);
            return true;
        }
        for (int pass = 0; pass < 2; ++pass)
            for (uint32_t a = addr, done = 0; done < len;) {
                const uint32_t n = std::min(len - done, 0x1000u - (a & 0xFFFu)), p = pa(a);
                if (pass == 0 && p > size - n) return false;
                if (pass == 1) fn(p, done, n);
                a += n;
                done += n;
            }
        return true;
    }
    bool read(uint32_t addr, void* dst, uint32_t len) const {
        return each_page(addr, len, [&](uint32_t p, uint32_t at, uint32_t n) { memcpy(static_cast<uint8_t*>(dst) + at, ram + p, n); });
    }
    bool write(uint32_t addr, const void* src, uint32_t len) const {
        return each_page(addr, len, [&](uint32_t p, uint32_t at, uint32_t n) {
            prepare_write(p, n);
            memcpy(ram + p, static_cast<const uint8_t*>(src) + at, n);
        });
    }
    uint32_t rd32(uint32_t addr) const { uint32_t v = 0; read(addr, &v, 4); return v; }
    uint16_t rd16(uint32_t addr) const { uint16_t v = 0; read(addr, &v, 2); return v; }
    uint8_t rd8(uint32_t addr) const { uint8_t v = 0; read(addr, &v, 1); return v; }
    void wr32(uint32_t addr, uint32_t v) const { write(addr, &v, 4); }
    void wr64(uint32_t addr, uint64_t v) const { write(addr, &v, 8); }
    void wr16(uint32_t addr, uint16_t v) const { write(addr, &v, 2); }
    void wr8(uint32_t addr, uint8_t v) const { write(addr, &v, 1); }
    bool fill(uint32_t addr, uint8_t v, uint32_t len) const {
        return each_page(addr, len, [&](uint32_t p, uint32_t, uint32_t n) { prepare_write(p, n); memset(ram + p, v, n); });
    }
    bool zero(uint32_t addr, uint32_t len) const { return fill(addr, 0, len); }
    // memmove between two guest ranges, a page-sized piece at a time (from
    // the end when dst overlaps src's tail).  False, nothing copied, if
    // either range is not all RAM.
    bool move(uint32_t dst, uint32_t src, uint32_t len) const {
        if (!len) return true;
        if (!ok(dst, len) || !ok(src, len)) return false;
        uint8_t tmp[0x1000];
        const bool back = dst - src < len;
        for (uint32_t done = 0; done < len;) {
            const uint32_t n = std::min<uint32_t>(len - done, sizeof tmp), at = back ? len - done - n : done;
            read(src + at, tmp, n);
            write(dst + at, tmp, n);
            done += n;
        }
        return true;
    }
    // A NUL-terminated guest string of 8-bit chars, at most `max` of them.
    std::string cstring(uint32_t addr, uint32_t max = 0x10000u) const {
        std::string s;
        for (uint8_t c; s.size() < max && read(addr + uint32_t(s.size()), &c, 1) && c;) s += char(c);
        return s;
    }
    // OBJECT_STRING {USHORT Length; USHORT MaximumLength; PCHAR Buffer}
    std::string object_string(uint32_t addr) const {
        struct { uint16_t len, max; uint32_t buf; } s;
        if (!read(addr, &s, sizeof s)) return "";
        std::string name(s.len, '\0');
        return read(s.buf, name.data(), s.len) ? name : "";
    }
};

class HleFs {
public:
    // Retail disk layout (bytes): partition start and length.
    static systems::xbox::HddPartition partition_geometry(int n) { return systems::xbox::retail_hdd_partition(n); }

    // Default host directory for the emulated hard disk: $XERMU_HDD_DIR,
    // else the per-user data directory.
    static std::string default_hdd_dir() {
        if (const char* e = getenv("XERMU_HDD_DIR"); e && *e) return e;
#ifdef _WIN32
        if (const char* e = getenv("LOCALAPPDATA"); e && *e) return std::string(e) + "\\xermu\\hdd";
#elif defined(__APPLE__)
        if (const char* e = getenv("HOME"); e && *e) return std::string(e) + "/Library/Application Support/xermu/hdd";
#else
        if (const char* e = getenv("XDG_DATA_HOME"); e && *e) return std::string(e) + "/xermu/hdd";
        if (const char* e = getenv("HOME"); e && *e) return std::string(e) + "/.local/share/xermu/hdd";
#endif
        return "xermu_hdd";
    }

    HleFs() = default;
    ~HleFs() { close_all(); }
    HleFs(const HleFs&) = delete;
    HleFs& operator=(const HleFs&) = delete;
    HleFs(HleFs&& o) noexcept { *this = std::move(o); }
    HleFs& operator=(HleFs&& o) noexcept {
        if (this != &o) {
            close_all();
            hdd_dir_ = std::move(o.hdd_dir_); devices_ = std::move(o.devices_);
            links_ = std::move(o.links_); handles_ = std::move(o.handles_);
            raw_sectors_ = std::move(o.raw_sectors_);
            dvd_image_ = std::move(o.dvd_image_);
            dvd_tray_open_ = o.dvd_tray_open_; dvd_medium_ = o.dvd_medium_; dvd_gen_ = o.dvd_gen_;
            dvd_layout_ = std::move(o.dvd_layout_); dvd_layout_gen_ = o.dvd_layout_gen_;
            cluster_sectors_ = std::move(o.cluster_sectors_);
            fallback_handle_ = o.fallback_handle_;
            title_updates_ = o.title_updates_;
            title_update_blocks_.store(o.title_update_blocks_.load());
            dvd_misses_.store(o.dvd_misses_.load());
            first_dvd_miss_ = o.first_dvd_miss();
            std::copy(std::begin(o.failed_opens_), std::end(o.failed_opens_), failed_opens_);
            failed_open_count_ = o.failed_open_count_;
            guest_now = std::move(o.guest_now);
            guest_times_ = std::move(o.guest_times_);
            written_ = std::move(o.written_);
            std::swap(content_hashes_, o.content_hashes_);
            o.handles_.clear();
        }
        return *this;
    }

    // (Re)configure: title media directory and hard disk directory.
    // Creates <hdd_dir>/Partition1..5 (an empty hdd_dir configures no
    // devices).  Drops links and open handles.
    void configure(const std::string& dvd_dir, const std::string& hdd_dir) {
        close_all();
        devices_.clear();
        links_.clear();
        raw_sectors_.clear();
        dvd_image_.reset();
        dvd_tray_open_ = false;
        dvd_medium_ = !dvd_dir.empty();
        dvd_gen_ = 0;
        dvd_layout_.reset();
        dvd_layout_gen_ = ~0u;
        hdd_dir_ = hdd_dir;
        content_hashes_->open(hdd_dir);
        dvd_misses_.store(0, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(dvd_miss_m_);
            first_dvd_miss_.clear();
        }
        if (hdd_dir.empty()) return;
        devices_.push_back({ "\\device\\cdrom0", dvd_dir, -1, true });
        std::error_code ec;
        for (int p = 1; p <= 5; ++p) {
            std::string dir = hdd_dir + "/Partition" + std::to_string(p);
            std::filesystem::create_directories(dir, ec);
            devices_.push_back({ "\\device\\harddisk0\\partition" + std::to_string(p), dir, p, false });
        }
        // The folders of a retail hard disk's data partition (E:).  Xbox
        // Live titles open CACHE\LocalCacheNN.bin there and fail on a
        // missing CACHE folder ("path not found").
        for (const char* d : { "CACHE", "TDATA", "UDATA" })
            std::filesystem::create_directories(join_ci(hdd_dir + "/Partition1", d), ec);
        devices_.push_back({ "\\device\\harddisk0\\partition0", "", 0, false });
        cluster_sectors_.clear();
        for (int p = 1; p <= 5; ++p) {
            uint8_t boot[16] = {};
            if (FILE* f = fopen(boot_sector_path(p).c_str(), "rb")) {
                if (fread(boot, 1, sizeof(boot), f) == sizeof(boot) && memcmp(boot, "FATX", 4) == 0)
                    note_boot_sector(p, boot);
                fclose(f);
            }
        }
    }

    const std::string& hdd_dir() const { return hdd_dir_; }

    // Serve hard disk partition `p` from the host directory `dir` (the
    // dashboard's folder as its system partition, C:).
    void set_partition_dir(int p, const std::string& dir) {
        for (auto& d : devices_)
            if (d.partition == p) d.host = dir;
    }

    // Serve the title media (\Device\CdRom0) from an XISO image instead of
    // a directory, until the next configure().  Its files are named by host
    // paths under XISO_ROOT, which only this class reads.
    // A null image takes the disc out (set_dvd_none).
    static constexpr const char* XISO_ROOT = "<xiso>";
    void set_dvd_image(std::shared_ptr<XisoImage> image) {
        if (!image) { set_dvd_none(); return; }
        dvd_image_ = std::move(image);
        set_dvd_host(XISO_ROOT, true);
    }
    // The title media from a host directory (a disc of an extracted set).
    void set_dvd_dir(const std::string& dir) {
        dvd_image_.reset();
        set_dvd_host(dir, !dir.empty());
    }
    // No disc in the drive.
    void set_dvd_none() {
        dvd_image_.reset();
        set_dvd_host("", false);
    }
    // The drive's tray (the SMC moves it: boot_hle connects them).  While
    // it is open, or closed without a disc, opens and reads on the title
    // media fail with STATUS_NO_MEDIA_IN_DEVICE (as NT's CD-ROM class driver
    // maps "medium not present"; not measured on a console).  A file opened
    // before the disc changed fails its reads with STATUS_FILE_INVALID (as
    // NT's CD file systems after a volume verify finds another disc; the
    // Xbox kernel's own answer is not measured).  Taking the same disc out
    // and back in keeps its files valid.
    void set_dvd_tray(bool open) { dvd_tray_open_ = open; }
    bool dvd_tray_open() const { return dvd_tray_open_; }
    bool dvd_medium() const { return dvd_medium_; }        // a disc in the drive (tray open or not)
    bool dvd_ready() const { return dvd_medium_ && !dvd_tray_open_; }
    const XisoImage* dvd_image() const { return dvd_image_.get(); }
    static bool in_image(const std::string& host) {
        return host.compare(0, 6, XISO_ROOT) == 0 && (host.size() == 6 || host[6] == '/');
    }
    // An image path's entry; false if there is none.
    bool image_entry(const std::string& host, XisoImage::Entry& e) const {
        return dvd_image_ && in_image(host) && dvd_image_->lookup(host.substr(6), e);
    }

    // Title updates (see the top of the file).  Kept across configure().
    void set_title_update_policy(TitleUpdatePolicy p) { title_updates_ = p; }
    TitleUpdatePolicy title_update_policy() const { return title_updates_; }
    // Guest accesses to an update directory refused so far (any thread may
    // read it: the frontend tells the user once it moves).
    uint32_t title_update_blocks() const { return title_update_blocks_.load(std::memory_order_relaxed); }

    // Files the title asked to open on the title media (D:, \Device\CdRom0)
    // that are not there, and the first of them as "D:\media\x.xpr".  A
    // lone .xbe copied away from its game folder finds none of its data:
    // the frontend says so (frontend/title_watch.hpp).  Any thread may read
    // them.  configure() resets them.
    uint32_t dvd_misses() const { return dvd_misses_.load(std::memory_order_relaxed); }
    std::string first_dvd_miss() const {
        std::lock_guard<std::mutex> lock(dvd_miss_m_);
        return first_dvd_miss_;
    }

    // The last failed opens (NtCreateFile / NtOpenFile / IoCreateFile /
    // NtQueryFullAttributesFile), for the fatal-error dialog: a fixed ring,
    // written only on a failure.  Any thread may read them; configure()
    // keeps them (a relaunch's misses stay visible).
    static constexpr uint32_t FAILED_OPENS = 8;
    void note_failed_open(const std::string& name, uint32_t status) {
        std::lock_guard<std::mutex> lock(dvd_miss_m_);
        FailedOpen& f = failed_opens_[failed_open_count_++ % FAILED_OPENS];
        snprintf(f.name, sizeof f.name, "%s", name.c_str());
        f.status = status;
    }
    // Oldest first: "y:\default.xip: not found".
    std::vector<std::string> recent_failed_opens() const {
        std::lock_guard<std::mutex> lock(dvd_miss_m_);
        std::vector<std::string> out;
        const uint32_t n = std::min(failed_open_count_, FAILED_OPENS);
        for (uint32_t i = failed_open_count_ - n; i != failed_open_count_; ++i) {
            const FailedOpen& f = failed_opens_[i % FAILED_OPENS];
            out.push_back(std::string(f.name) + ": " + open_status_name(f.status));
        }
        return out;
    }
    static std::string open_status_name(uint32_t status) {
        switch (status) {
        case 0xC0000034: return "not found";
        case 0xC000003A: return "path not found";
        case 0xC0000035: return "already exists";
        case 0xC00000A2: return "write-protected";
        case 0xC0000022: return "access denied";
        case 0xC0000043: return "sharing violation";
        case 0xC0000013: return "no disc";
        case 0xC00000BA: return "is a folder";
        case 0xC0000103: return "not a folder";
        case 0xC0000033: return "invalid name";
        default: { char b[24]; snprintf(b, sizeof b, "status 0x%08X", status); return b; }
        }
    }

    // Sectors per cluster of a partition's FATX volume: from the boot
    // sector last written to it (titles format their utility drive with
    // 16-128 KB clusters, per XBE init flags), else 32 (16 KB).
    uint32_t cluster_sectors(int partition) const {
        auto it = cluster_sectors_.find(partition);
        return it != cluster_sectors_.end() ? it->second : 32u;
    }

    // Symbolic links: "\??\D:" → "\Device\CdRom0".  Names compare
    // case-insensitively; a link may point into another device's directory
    // (T: → \Device\Harddisk0\Partition1\TDATA\<title id>).
    void create_link(const std::string& name, const std::string& target) {
        std::string n = lower(normalize(name));
        for (auto& l : links_) if (l.first == n) { l.second = normalize(target); return; }
        links_.push_back({ n, normalize(target) });
    }
    // The target of the symbolic link `name` (NtOpenSymbolicLinkObject):
    // "\??\D:", or "D:" relative to ObDosDevicesDirectory() (root -3).
    bool link_target(const std::string& name, uint32_t root_handle, std::string& target) const {
        std::string n = normalize(name);
        if (root_handle == 0xFFFFFFFDu || (n.size() == 2 && n[1] == ':')) n = "\\??\\" + n;
        else if (root_handle) return false;
        n = lower(n);
        for (auto& l : links_) if (l.first == n) { target = l.second; return true; }
        return false;
    }
    bool has_link(const std::string& name) const {
        std::string n = lower(normalize(name));
        return std::any_of(links_.begin(), links_.end(), [&](auto& l) { return l.first == n; });
    }
    bool delete_link(const std::string& name) {
        std::string n = lower(normalize(name));
        auto it = std::find_if(links_.begin(), links_.end(), [&](auto& l) { return l.first == n; });
        if (it == links_.end()) return false;
        links_.erase(it);
        return true;
    }

    // ---- Name resolution ----------------------------------------------
    struct Resolved {
        int         device = -1;      // index into devices_, -1 = no device
        std::string host;             // host path ("" for the raw partition0)
        bool        volume = false;   // the device itself (no path inside it)
    };

    // Resolve an Xbox object name, relative to `root_handle` when non-zero.
    // A name that reaches no device: a name missing from an object
    // directory (\, \??, \Device) is a missing name, one under a missing
    // component a missing path, as the object manager answers.  GTA III
    // opens a bare file name (CreateFile("x.dds")) and shows its bad-disc
    // screen on a missing path (xbased, native/kernel/io.c).
    uint32_t missing_object_status(const std::string& name, uint32_t root_handle) const {
        std::string p = normalize(name);
        if (root_handle == 0xFFFFFFFDu) p = "\\??\\" + p;
        else if (root_handle) return fs_status::OBJECT_PATH_NOT_FOUND;
        const size_t last = p.rfind('\\');
        const std::string dir = lower(p.substr(0, last == std::string::npos ? 0 : last));
        return dir.empty() || dir == "\\??" || dir == "\\device" ? fs_status::OBJECT_NAME_NOT_FOUND
                                                                  : fs_status::OBJECT_PATH_NOT_FOUND;
    }

    Resolved resolve(const std::string& name, uint32_t root_handle = 0) const {
        // "\Device\Harddisk0\Partition5" is the volume, "...Partition5\" (or
        // "Z:\") its root directory.
        bool trailing_sep = !name.empty() && (name.back() == '\\' || name.back() == '/');
        std::string path = normalize(name);
        // ObDosDevicesDirectory() — (HANDLE)-3: XAPI opens "D:\..." relative to it.
        if (root_handle == 0xFFFFFFFDu) {
            path = "\\??\\" + path;
            root_handle = 0;
        }
        if (root_handle) {
            auto it = handles_.find(root_handle);
            if (it == handles_.end()) return {};
            Resolved r;
            r.device = it->second->device;
            r.host   = join_ci(it->second->host, path);
            return r;
        }
        // Bare drive letters ("D:\foo") are the \??\ form.
        if (path.size() >= 2 && path[1] == ':') path = "\\??\\" + path;
        for (int depth = 0; depth < 8; ++depth) {
            std::string lp = lower(path);
            bool replaced = false;
            for (auto& l : links_) {
                if (prefix_match(lp, l.first)) {
                    path = l.second + path.substr(l.first.size());
                    replaced = true;
                    break;
                }
            }
            if (!replaced) break;
        }
        std::string lp = lower(path);
        for (size_t i = 0; i < devices_.size(); ++i) {
            const Device& d = devices_[i];
            if (!prefix_match(lp, d.nt)) continue;
            Resolved r;
            r.device = (int)i;
            std::string rel = path.substr(d.nt.size());
            while (!rel.empty() && rel[0] == '\\') rel.erase(0, 1);
            r.volume = rel.empty() && !trailing_sep;
            if (d.partition == 0) { r.volume = true; return r; }
            r.host = rel.empty() ? d.host : join_ci(d.host, rel);
            return r;
        }
        return {};
    }

    // A resolved name is inside a hidden update directory.
    bool title_update_hidden(const Resolved& r) const {
        if (title_updates_ != TitleUpdatePolicy::Block || r.device < 0 || r.host.empty()) return false;
        const Device& d = devices_[size_t(r.device)];
        if (d.partition != 1 || r.host.size() <= d.host.size() ||
            r.host.compare(0, d.host.size(), d.host) != 0)
            return false;
        const char c = r.host[d.host.size()];
        return (c == '/' || c == '\\') && is_title_update_rel_path(std::string_view(r.host).substr(d.host.size()));
    }

    // ---- File handles ---------------------------------------------------
    struct Handle {
        int         device   = -1;
        std::string host;             // host path
        FILE*       fp       = nullptr;
        bool        image    = false; // a file in the XISO image (img)
        XisoImage::Entry img;
        bool        dir      = false;
        bool        volume   = false; // raw partition handle
        bool        writable = false;
        bool        delete_on_close = false;
        uint32_t    access   = 0;     // the access the open asked for
        // Share access (IoCheckShareAccess): the data access this open holds
        // (read, write, delete) and what it lets others have, under share_key.
        std::string share_key;
        uint8_t     share_held = 0, share_allows = 0;
        uint64_t    pos      = 0;
        // directory enumeration
        std::vector<std::string> entries;
        size_t      next_entry = 0;
        std::string mask;
        bool        enumerated = false;
        uint32_t    dvd_gen  = 0;     // the title media's disc it was opened on (dvd_gen_)
        bool        unbuffered  = false;  // FILE_NO_INTERMEDIATE_BUFFERING (drive timing)
        bool        synchronous = true;   // FILE_SYNCHRONOUS_IO_(NON)ALERT (drive timing)
    };

    struct OpenResult { uint32_t status; uint32_t information; };

    // NtCreateFile / NtOpenFile.  `disposition`: FILE_SUPERSEDE(0), OPEN(1),
    // CREATE(2), OPEN_IF(3), OVERWRITE(4), OVERWRITE_IF(5).
    OpenResult create(const std::string& name, uint32_t root_handle, uint32_t access,
                      uint32_t disposition, uint32_t options, uint32_t& out_handle, uint32_t share = 7) {
        using namespace fs_status;
        constexpr uint32_t X_FILE_DIRECTORY_FILE     = 0x00000001;
        constexpr uint32_t X_FILE_NON_DIRECTORY_FILE = 0x00000040;
        constexpr uint32_t X_FILE_DELETE_ON_CLOSE    = 0x00001000;
        constexpr uint32_t WRITE_ACCESS = 0x40000000u /*GENERIC_WRITE*/ | 0x10000000u /*GENERIC_ALL*/ |
                                          0x0002u /*FILE_WRITE_DATA*/ | 0x0004u /*FILE_APPEND_DATA*/ |
                                          0x00010000u /*DELETE*/;
        enum { SUPERSEDED = 0, OPENED = 1, CREATED = 2, OVERWRITTEN = 3, DOES_NOT_EXIST = 5 };
        out_handle = 0;

        Resolved r = resolve(name, root_handle);
        if (r.device < 0) return { missing_object_status(name, root_handle), DOES_NOT_EXIST };
        if (title_update_hidden(r)) {
            // Not there to open; no room to create it.
            note_title_update_block(name, disposition);
            if (disposition == 1 || disposition == 4) {   // FILE_OPEN, FILE_OVERWRITE
                // The $u directory itself is a missing name, what is in it
                // a missing path.
                const bool dir_itself = lower(r.host.substr(r.host.find_last_of("/\\") + 1)) == "$u";
                return { dir_itself ? OBJECT_NAME_NOT_FOUND : OBJECT_PATH_NOT_FOUND, DOES_NOT_EXIST };
            }
            return { DISK_FULL, 0 };
        }
        const Device& dev = devices_[r.device];
        if (dev.partition < 0 && !dvd_ready()) return { NO_MEDIA_IN_DEVICE, 0 };
        if (r.volume && (options & X_FILE_DIRECTORY_FILE) && dev.partition != 0)
            r.volume = false;  // the volume's root directory

        Handle h;
        h.device = r.device;
        h.host   = r.host;
        h.access = access;
        h.dvd_gen = dvd_gen_;
        h.unbuffered  = (options & 0x00000008u) != 0;   // FILE_NO_INTERMEDIATE_BUFFERING
        h.synchronous = (options & 0x00000030u) != 0;   // FILE_SYNCHRONOUS_IO_ALERT / _NONALERT
        if (r.volume) {
            // Raw partition (or the title media root as a directory).
            h.volume   = dev.partition >= 0;
            h.dir      = dev.partition < 0;
            h.writable = !dev.read_only;
            out_handle = add_handle(std::move(h));
            return { SUCCESS, OPENED };
        }

        std::error_code ec;
        bool exists, is_dir, parent_ok;
        const bool want_dir = (options & X_FILE_DIRECTORY_FILE) != 0;
        XisoImage::Entry img;
        if (in_image(r.host)) {
            exists = image_entry(r.host, img);
            is_dir = exists && img.dir;
            XisoImage::Entry parent;
            parent_ok = image_entry(r.host.substr(0, r.host.find_last_of('/')), parent) && parent.dir;
        } else {
            auto st = std::filesystem::status(r.host, ec);
            exists = std::filesystem::exists(st);
            is_dir = std::filesystem::is_directory(st);
            parent_ok = std::filesystem::is_directory(std::filesystem::path(r.host).parent_path(), ec);
        }

        uint32_t info = OPENED;
        switch (disposition) {
        case 1: // FILE_OPEN
            if (!exists) {
                if (dev.partition < 0) note_dvd_miss(dev, r.host);
                return { parent_ok ? OBJECT_NAME_NOT_FOUND : OBJECT_PATH_NOT_FOUND, DOES_NOT_EXIST };
            }
            break;
        case 2: // FILE_CREATE
            if (exists) return { OBJECT_NAME_COLLISION, 4 /*FILE_EXISTS*/ };
            info = CREATED;
            break;
        case 3: // FILE_OPEN_IF
            info = exists ? OPENED : CREATED;
            break;
        case 4: // FILE_OVERWRITE
            if (!exists) return { parent_ok ? OBJECT_NAME_NOT_FOUND : OBJECT_PATH_NOT_FOUND, DOES_NOT_EXIST };
            info = OVERWRITTEN;
            break;
        case 0: case 5: // FILE_SUPERSEDE, FILE_OVERWRITE_IF: FILE_OVERWRITTEN for both
            info = exists ? OVERWRITTEN : CREATED;   // (the retail kernel, kernel test suite)
            break;
        default:        // not refused: an existing file opens (the retail kernel, kernel test suite)
            info = exists ? OPENED : CREATED;
            break;
        }
        if (exists && is_dir && (options & X_FILE_NON_DIRECTORY_FILE)) return { FILE_IS_A_DIRECTORY, 0 };
        if (exists && !is_dir && want_dir) return { NOT_A_DIRECTORY, 0 };
        if (exists && is_dir && info == OVERWRITTEN) return { FILE_IS_A_DIRECTORY, 0 };
        if (info != OPENED && dev.read_only) return { MEDIA_WRITE_PROTECTED, 0 };
        if (!exists && !parent_ok) return { OBJECT_PATH_NOT_FOUND, DOES_NOT_EXIST };

        h.writable = !dev.read_only && (access & WRITE_ACCESS) != 0;
        if (!in_image(r.host)) {
            h.share_key = lower(r.host);
            h.share_held = share_access_of(access);
            h.share_allows = (uint8_t)(share & 7);
            if (!share_check(h.share_key, h.share_held, h.share_allows)) return { SHARING_VIOLATION, 0 };
        }
        if (in_image(r.host)) {             // read-only media: opened as it is
            h.dir = is_dir;
            h.image = !is_dir;
            h.img = img;
        } else if ((exists && is_dir) || (!exists && want_dir)) {
            if (!exists && !std::filesystem::create_directory(r.host, ec)) return { ACCESS_DENIED, 0 };
            if (!exists) { stamp(r.host); created_order_[r.host] = new_slot(r.host); }
            h.dir = true;
        } else {
            const char* mode = (info == OPENED) ? (h.writable ? "r+b" : "rb") : "w+b";
            h.fp = fopen(r.host.c_str(), mode);
            if (!h.fp && info == OPENED && h.writable) {   // read-only host file
                h.fp = fopen(r.host.c_str(), "rb");
                h.writable = false;
            }
            if (!h.fp) return { ACCESS_DENIED, 0 };
            if (info != OPENED) { h.writable = true; stamp(r.host); }
            if (!exists) created_order_[r.host] = new_slot(r.host);
        }
        h.delete_on_close = (options & X_FILE_DELETE_ON_CLOSE) != 0 && !dev.read_only;
        share_add(h.share_key, h.share_held, h.share_allows, +1);
        out_handle = add_handle(std::move(h));
        return { SUCCESS, info };
    }

    // ---- Share access, as IoCheckShareAccess keeps it per file ----------
    // Bits: 1 read (FILE_READ_DATA, FILE_EXECUTE), 2 write (FILE_WRITE_DATA,
    // FILE_APPEND_DATA), 4 delete (DELETE), the generic rights mapped; an open
    // for none of them (attributes only) neither checks nor counts.  Share
    // flags: FILE_SHARE_READ 1, _WRITE 2, _DELETE 4.
    struct ShareCount { uint32_t open = 0, held[3] = {}, allows[3] = {}; };
    std::unordered_map<std::string, ShareCount> shares_;
    static uint8_t share_access_of(uint32_t access) {
        if (access & 0x12000000u) return 7;   // GENERIC_ALL, MAXIMUM_ALLOWED
        uint8_t a = 0;
        if (access & (0x80000000u | 0x20000000u | 0x0001u | 0x0020u)) a |= 1;   // GENERIC_READ/EXECUTE, READ_DATA, EXECUTE
        if (access & (0x40000000u | 0x0002u | 0x0004u)) a |= 2;                 // GENERIC_WRITE, WRITE_DATA, APPEND_DATA
        if (access & 0x00010000u) a |= 4;                                        // DELETE
        return a;
    }
    bool share_check(const std::string& key, uint8_t held, uint8_t allows) const {
        if (!held) return true;
        auto it = shares_.find(key);
        if (it == shares_.end() || !it->second.open) return true;
        const ShareCount& c = it->second;
        for (int i = 0; i < 3; ++i) {
            if ((held >> i & 1) && c.allows[i] < c.open) return false;   // someone does not share it
            if (!(allows >> i & 1) && c.held[i]) return false;          // someone holds what this refuses
        }
        return true;
    }
    void share_add(const std::string& key, uint8_t held, uint8_t allows, int d) {
        if (key.empty() || !held) return;
        ShareCount& c = shares_[key];
        c.open += d;
        for (int i = 0; i < 3; ++i) {
            if (held >> i & 1) c.held[i] += d;
            if (allows >> i & 1) c.allows[i] += d;
        }
        if (!c.open) shares_.erase(key);
    }

    // A handle's file as a path on its volume: "\dir\file", "\" for the
    // root directory or the volume itself.
    std::string volume_path(const Handle& h) const {
        if (h.device < 0 || h.volume) return "\\";
        const std::string& root = devices_[h.device].host;
        std::string rel = h.host.size() > root.size() && h.host.compare(0, root.size(), root) == 0
                              ? h.host.substr(root.size()) : std::string();
        for (auto& c : rel) if (c == '/') c = '\\';
        if (rel.empty() || rel[0] != '\\') rel.insert(rel.begin(), '\\');
        return rel;
    }

    bool is_file_handle(uint32_t handle) const { return handles_.count(handle) != 0; }
    // The hard disk partition a handle's file is on; -1 for other media.
    int partition_of(const Handle& h) const { return h.device >= 0 ? devices_[h.device].partition : -1; }
    size_t handle_count() const { return handles_.size(); }
    Handle* get(uint32_t handle) {
        auto it = handles_.find(handle);
        return it == handles_.end() ? nullptr : it->second.get();
    }

    // NtDuplicateObject: a second handle to the same open file (shared
    // position; the file stays open until its last handle is closed).
    // Returns 0 if `handle` is not a file handle.
    uint32_t duplicate(uint32_t handle) {
        auto it = handles_.find(handle);
        if (it == handles_.end()) return 0;
        uint32_t id = fallback_handle_;
        fallback_handle_ += 4;
        handles_[id] = it->second;
        return id;
    }

    // NtClose.  Returns false if the handle is not a file handle.
    bool close(uint32_t handle) {
        auto it = handles_.find(handle);
        if (it == handles_.end()) return false;
        std::shared_ptr<Handle> hp = std::move(it->second);
        handles_.erase(it);
        if (hp.use_count() > 1) return true;   // other handles to the file remain
        Handle& h = *hp;
        share_add(h.share_key, h.share_held, h.share_allows, -1);
        if (h.fp) fclose(h.fp);
        if (h.delete_on_close && !h.volume) {
            std::error_code ec;
            std::filesystem::remove(h.host, ec);
            move_guest_times(h.host, {});
        }
        return true;
    }

    // A read into guest memory that failed, rather than ending at the end of
    // the file: most likely a write-protected code page, which read(2) does
    // not fault on (EFAULT) - a missing Executor::prepare_host_write.
    // Logged once; only on this error path.
    static void note_read_error(FILE* f, const void* buf, size_t got, size_t want) {
        if (!ferror(f)) return;
        const int err = errno;
        clearerr(f);
        static std::atomic<bool> logged{false};
        if (logged.exchange(true)) return;
        xlog::print(xlog::Level::error,
                    "[hle] file read into guest memory at %p failed after %zu of %zu bytes: %s "
                    "(a code page without prepare_host_write?)\n", buf, got, want, std::strerror(err));
    }

    // NtReadFile.  `offset` < 0: use the current position.
    uint32_t read(uint32_t handle, uint8_t* buf, uint32_t length, int64_t offset, uint32_t& done) {
        using namespace fs_status;
        done = 0;
        Handle* h = get(handle);
        if (!h) return INVALID_HANDLE;
        if (h->device >= 0 && devices_[h->device].partition < 0) {
            if (!dvd_ready()) return NO_MEDIA_IN_DEVICE;
            if (h->dvd_gen != dvd_gen_) return FILE_INVALID;
        }
        if (h->dir) return INVALID_DEVICE_REQUEST;
        uint64_t pos = offset >= 0 ? (uint64_t)offset : h->pos;
        if (h->volume) {
            raw_read(h->device, pos, buf, length);
            done = length;
        } else if (h->image) {
            done = (uint32_t)dvd_image_->read(h->img, pos, buf, length);
            if (done == 0 && length > 0) return END_OF_FILE;
        } else {
            if (!seek(h->fp, pos)) return END_OF_FILE;
            done = (uint32_t)fread(buf, 1, length, h->fp);
            if (done < length) note_read_error(h->fp, buf, done, length);
            if (done == 0 && length > 0) return END_OF_FILE;
        }
        h->pos = pos + done;
        (h->device >= 0 && devices_[h->device].partition < 0 ? systems::xbox::io_activity::dvd_read : systems::xbox::io_activity::hdd_read).add(done);
        return SUCCESS;
    }

    // NtWriteFile.  `offset` < 0: use the current position.
    uint32_t write(uint32_t handle, const uint8_t* buf, uint32_t length, int64_t offset, uint32_t& done) {
        using namespace fs_status;
        done = 0;
        Handle* h = get(handle);
        if (!h) return INVALID_HANDLE;
        if (h->dir) return INVALID_DEVICE_REQUEST;
        if (!h->writable) return devices_[h->device].read_only ? MEDIA_WRITE_PROTECTED : ACCESS_DENIED;
        uint64_t pos = offset >= 0 ? (uint64_t)offset : h->pos;
        if (h->volume) {
            raw_write(h->device, pos, buf, length);
            done = length;
        } else {
            if (!seek(h->fp, pos)) return INVALID_PARAMETER;
            done = (uint32_t)fwrite(buf, 1, length, h->fp);
            fflush(h->fp);
            stamp(h->host);
        }
        systems::xbox::io_activity::hdd_write.add(done);
        h->pos = pos + done;
        return SUCCESS;
    }

    uint64_t file_size(Handle& h) const {
        if (h.volume) return partition_geometry(devices_[h.device].partition).length;
        if (h.dir) return 0;
        if (h.image) return h.img.size;
        std::error_code ec;
        uint64_t sz = std::filesystem::file_size(h.host, ec);
        return ec ? 0 : sz;
    }

    uint32_t set_end_of_file(Handle& h, uint64_t size) {
        if (h.dir || h.volume) return fs_status::INVALID_PARAMETER;
        if (!h.writable) return fs_status::ACCESS_DENIED;
        fflush(h.fp);
        std::error_code ec;
        std::filesystem::resize_file(h.host, size, ec);
        if (!ec) stamp(h.host);
        return ec ? fs_status::ACCESS_DENIED : fs_status::SUCCESS;
    }

    // FileRenameInformation: `new_name` resolved like an open (root handle).
    uint32_t rename(Handle& h, const std::string& new_name, uint32_t root, bool replace) {
        Resolved r = resolve(new_name, root);
        if (r.device < 0 || r.host.empty() || r.volume) return fs_status::OBJECT_PATH_NOT_FOUND;
        if (devices_[r.device].read_only || devices_[h.device].read_only) return fs_status::MEDIA_WRITE_PROTECTED;
        if (title_update_hidden(r)) { note_title_update_block(new_name, 2); return fs_status::DISK_FULL; }
        std::error_code ec;
        if (std::filesystem::exists(r.host, ec)) {
            if (!replace) return fs_status::OBJECT_NAME_COLLISION;
            std::filesystem::remove(r.host, ec);
            move_guest_times(r.host, {});
        }
        // Windows cannot rename a file that is open: close it around the
        // rename and reopen it (positions are kept in Handle::pos).
        const bool was_open = h.fp != nullptr;
        if (was_open) { fclose(h.fp); h.fp = nullptr; }
        std::filesystem::rename(h.host, r.host, ec);
        const bool ok = !ec;
        if (ok) {
            // Into another directory: a new slot there, the old one freed.
            const bool moved = parent_of(h.host) != parent_of(r.host) && created_order_.count(h.host);
            move_guest_times(h.host, r.host);
            if (moved) { free_slot(h.host, created_order_[r.host]); created_order_[r.host] = new_slot(r.host); }
            h.host = r.host;
        }
        if (was_open) {
            h.fp = fopen(h.host.c_str(), h.writable ? "r+b" : "rb");
            if (!h.fp) return fs_status::ACCESS_DENIED;
        }
        return ok ? fs_status::SUCCESS : fs_status::ACCESS_DENIED;
    }

    uint32_t remove_path(const std::string& name, uint32_t root) {
        Resolved r = resolve(name, root);
        if (r.device < 0 || r.host.empty() || r.volume) return fs_status::OBJECT_PATH_NOT_FOUND;
        if (title_update_hidden(r)) { note_title_update_block(name, 1); return fs_status::OBJECT_NAME_NOT_FOUND; }
        if (devices_[r.device].read_only) return fs_status::MEDIA_WRITE_PROTECTED;
        std::error_code ec;
        if (!std::filesystem::exists(r.host, ec)) return fs_status::OBJECT_NAME_NOT_FOUND;
        if (std::filesystem::is_directory(r.host, ec) && !std::filesystem::is_empty(r.host, ec))
            return fs_status::DIRECTORY_NOT_EMPTY;
        std::filesystem::remove(r.host, ec);
        if (!ec) move_guest_times(r.host, {});
        return ec ? fs_status::ACCESS_DENIED : fs_status::SUCCESS;
    }

    // The guest's system time (FILETIME) for the files it creates or
    // changes: their host modification time is set to it, as the Xbox
    // stamps a FATX entry from its clock.  The host's own clock never
    // reaches the guest (two runs of a title that writes files and reads
    // their times back saw different times and parted: Halo).  Unset: the
    // host time stays.
    std::function<uint64_t()> guest_now;

    // file_time_type's epoch is implementation-defined, and C++20's
    // clock_cast is not available everywhere: the offset to the system
    // clock in whole seconds (the epochs differ by whole seconds; reading
    // the two clocks one after the other adds jitter, which the rounding
    // drops, so every run converts a time the same way).
    static int64_t file_clock_offset_100ns() {
        static const int64_t off = [] {
            using namespace std::chrono;
            const int64_t f = duration_cast<nanoseconds>(std::filesystem::file_time_type::clock::now().time_since_epoch()).count();
            const int64_t u = duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
            const int64_t d = f - u, s = 1'000'000'000;
            return (d >= 0 ? (d + s / 2) / s : -((-d + s / 2) / s)) * (s / 100);
        }();
        return off;
    }
    static constexpr int64_t FILETIME_UNIX_EPOCH = 116444736000000000LL;   // 1601 -> 1970, 100 ns
    // The guest times of the files stamped in this session, by host path:
    // what the guest reads back.  The host's own record of a file's time is
    // not reliable for that: Windows reports the time of an open file from
    // its directory entry, which it updates late (and a write through a
    // buffered handle reaches the file, and sets its time, only when the
    // buffer is flushed).  The host time is set as well, for later sessions.
    std::unordered_map<std::string, uint64_t> guest_times_;
    // The files written in this process (the value is not used), moved and
    // dropped with the guest times: state_hdd holds the scratch partitions'
    // ones whole.  A load's files count as written.
    std::unordered_map<std::string, uint64_t> written_;
    // A file or directory went (`to` empty) or moved: so do the guest times
    // of it and of everything under it.
    // The directory slots of the entries created in this session: a FATX
    // directory lists its entries in slot order, so a new entry comes after
    // the older ones, or takes the slot of one deleted in the same directory
    // (the lowest such slot; both seen on the retail kernel).
    std::unordered_map<std::string, uint64_t> created_order_;
    std::unordered_map<std::string, std::vector<uint64_t>> free_slots_;   // by directory
    uint64_t created_count_ = 0;
    static std::string parent_of(const std::string& host) { return host.substr(0, host.find_last_of("/\\")); }
    void free_slot(const std::string& host, uint64_t slot) { free_slots_[parent_of(host)].push_back(slot); }
    uint64_t new_slot(const std::string& host) {
        auto it = free_slots_.find(parent_of(host));
        if (it == free_slots_.end() || it->second.empty()) return ++created_count_;
        auto low = std::min_element(it->second.begin(), it->second.end());
        const uint64_t slot = *low;
        it->second.erase(low);
        return slot;
    }
    void move_guest_times(const std::string& from, const std::string& to) {
        move_keys(guest_times_, from, to);
        move_keys(written_, from, to);
        if (to.empty()) {
            if (auto it = created_order_.find(from); it != created_order_.end()) free_slot(from, it->second);
            for (auto it = free_slots_.begin(); it != free_slots_.end(); )   // a removed directory's own
                it = it->first.compare(0, from.size(), from) == 0 &&
                     (it->first.size() == from.size() || it->first[from.size()] == '/' || it->first[from.size()] == '\\')
                     ? free_slots_.erase(it) : std::next(it);
        }
        move_keys(created_order_, from, to);
    }
    static void move_keys(std::unordered_map<std::string, uint64_t>& map, const std::string& from, const std::string& to) {
        // Inserted after the walk: an insertion may rehash and end it.
        std::vector<std::pair<std::string, uint64_t>> moved;
        for (auto it = map.begin(); it != map.end(); ) {
            const std::string& k = it->first;
            const bool under = k.size() > from.size() && k.compare(0, from.size(), from) == 0 &&
                               (k[from.size()] == '/' || k[from.size()] == '\\');
            if (k != from && !under) { ++it; continue; }
            if (!to.empty()) moved.emplace_back(to + k.substr(from.size()), it->second);
            it = map.erase(it);
        }
        for (auto& [k, t] : moved) map[k] = t;
    }
    void stamp(const std::string& host) {
        content_hashes_->dirty(host);
        written_[host] = 1;
        if (guest_now) set_time(host, guest_now());
    }
    // The file's time (FILETIME) for the guest, and the host's for later
    // sessions: a write's stamp, or NtSetInformationFile's FileBasicInformation.
    void set_time(const std::string& host, uint64_t filetime) {
        if (host.empty()) return;
        guest_times_[host] = filetime;
        set_host_time(host, filetime);
    }
    // The host's time of the file, from a guest time.
    static void set_host_time(const std::string& host, uint64_t filetime) {
        const int64_t unix_100ns = (int64_t)filetime - FILETIME_UNIX_EPOCH;
        const auto ft = std::filesystem::file_time_type(std::chrono::duration_cast<std::filesystem::file_time_type::duration>(
            std::chrono::nanoseconds((unix_100ns + file_clock_offset_100ns()) * 100)));
        std::error_code ec;
        std::filesystem::last_write_time(host, ft, ec);
    }

    // Host file metadata in guest form.
    struct Stat {
        bool     exists = false, dir = false;
        uint64_t size = 0;
        uint64_t mtime = 0;  // FILETIME (100 ns since 1601)
        uint32_t attributes = 0;
    };
    Stat stat_host(const std::string& host, bool read_only) const {
        Stat s;
        if (in_image(host)) {
            // The image's files carry the volume's time; attributes as on the disc.
            XisoImage::Entry e;
            if (!image_entry(host, e)) return s;
            s.exists = true;
            s.dir = e.dir;
            s.size = e.dir ? 0 : e.size;
            s.mtime = dvd_image_->timestamp();
            s.attributes = e.attributes ? e.attributes : (e.dir ? 0x10u : 0x80u);
            if (read_only && !s.dir) s.attributes |= 0x01u;   // READONLY
            return s;
        }
        std::error_code ec;
        auto st = std::filesystem::status(host, ec);
        if (!std::filesystem::exists(st)) return s;
        s.exists = true;
        s.dir = std::filesystem::is_directory(st);
        if (!s.dir) s.size = std::filesystem::file_size(host, ec);
        auto t = std::filesystem::last_write_time(host, ec);
        if (auto g = guest_times_.find(host); g != guest_times_.end()) {
            s.mtime = g->second;
        } else if (!ec) {
            const int64_t f_100ns = std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count() / 100;
            s.mtime = (uint64_t)(f_100ns - file_clock_offset_100ns() + FILETIME_UNIX_EPOCH);
        }
        s.attributes = s.dir ? 0x10u /*DIRECTORY*/ : 0x80u /*NORMAL*/;
        if (read_only && !s.dir) s.attributes = 0x01u; // READONLY
        return s;
    }
    Stat stat_handle(Handle& h) const {
        if (h.volume) { Stat s; s.exists = true; s.size = file_size(const_cast<Handle&>(h)); return s; }
        return stat_host(h.host, devices_[h.device].read_only);
    }
    bool device_read_only(int device) const { return device >= 0 && devices_[device].read_only; }
    int  device_partition(int device) const { return device >= 0 ? devices_[device].partition : -1; }

    // Next directory entry matching the mask.  Returns false at the end.
    bool next_dir_entry(Handle& h, const std::string& mask, bool restart, std::string& name, Stat& st) {
        if (restart || !h.enumerated) {
            h.entries.clear();
            std::error_code ec;
            XisoImage::Entry dir;
            if (in_image(h.host)) {
                // A disc lists its entries in table order (XisoImage::list).
                if (image_entry(h.host, dir))
                    for (const auto& e : dvd_image_->list(dir)) h.entries.push_back(e.name);
            } else {
                for (const auto& e : std::filesystem::directory_iterator(h.host, ec))
                    h.entries.push_back(e.path().filename().string());
                // Case-insensitive (upper-case) name order, as images built from
                // folders store their tables; a title that copies D: to a FATX drive
                // then also finds its copies in this order.  Unreal Championship
                // builds its game-type list from Z:\System\*.int in this order, and
                // its linear level streams were recorded with it.
                // Entries this session created follow, in slot order (FATX).
                auto created = [&](const std::string& n) {
                    auto it = created_order_.find(h.host + "/" + n);
                    return it == created_order_.end() ? 0 : it->second;
                };
                std::sort(h.entries.begin(), h.entries.end(), [&](const std::string& a, const std::string& b) {
                    const uint64_t ca = created(a), cb = created(b);
                    if (ca != cb) return ca < cb;
                    return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(), [](char x, char y) {
                        return std::toupper((unsigned char)x) < std::toupper((unsigned char)y); }); });
            }
            h.next_entry = 0;
            h.enumerated = true;
            h.mask = mask.empty() ? "*" : mask;
        }
        while (h.next_entry < h.entries.size()) {
            const std::string& n = h.entries[h.next_entry++];
            if (!wildcard_match(h.mask, n)) continue;
            if (title_update_hidden(Resolved{ h.device, h.host + "/" + n, false })) continue;
            name = n;
            st = stat_host(h.host + "/" + n, devices_[h.device].read_only);
            return true;
        }
        return false;
    }

    // Case-insensitive '*' / '?' match (Xbox masks; "*.*" matches all).  At
    // the end of the name, a '.' followed only by '*' matches too: "~*.*"
    // finds a name without a dot (50 Cent: Bulletproof's save "~P49E71C1B").
    static bool wildcard_match(const std::string& mask, const std::string& name) {
        if (mask == "*" || mask == "*.*") return true;
        size_t m = 0, n = 0, star = std::string::npos, back = 0;
        while (n < name.size()) {
            if (m < mask.size() && (mask[m] == '?' || tolower((unsigned char)mask[m]) == tolower((unsigned char)name[n]))) {
                ++m; ++n;
            } else if (m < mask.size() && mask[m] == '*') {
                star = m++; back = n;
            } else if (star != std::string::npos) {
                m = star + 1; n = ++back;
            } else {
                return false;
            }
        }
        while (m < mask.size()) {
            if (mask[m] == '*') ++m;
            else if (mask[m] == '.' && mask.find_first_not_of('*', m + 1) == std::string::npos) m = mask.size();
            else break;
        }
        return m == mask.size();
    }

    // Join an Xbox-relative path ('\' separated) onto a host directory.
    // Xbox file systems ignore case, host file systems may not: when the
    // exact path does not exist, match each component case-insensitively.
    // Components that match nothing keep the guest's spelling (a file
    // about to be created).
    static std::string join_ci(const std::string& dir, const std::string& rel_in) {
        std::string rel = rel_in;
        for (auto& c : rel) if (c == '\\') c = '/';
        while (!rel.empty() && rel[0] == '/') rel.erase(0, 1);
        if (rel.empty()) return dir;
        if (in_image(dir)) return dir + "/" + rel;   // the image's lookup ignores case
        std::error_code ec;
        std::string exact = dir + "/" + rel;
        if (std::filesystem::exists(exact, ec)) return exact;
        std::string cur = dir;
        size_t pos = 0;
        while (pos <= rel.size()) {
            size_t end = rel.find('/', pos);
            if (end == std::string::npos) end = rel.size();
            std::string comp = rel.substr(pos, end - pos);
            pos = end + 1;
            if (comp.empty() || comp == ".") continue;
            std::string next = cur + "/" + comp;
            if (!std::filesystem::exists(next, ec)) {
                for (const auto& e : std::filesystem::directory_iterator(cur, ec)) {
                    std::string n = e.path().filename().string();
                    if (n.size() == comp.size() && lower(n) == lower(comp)) { next = cur + "/" + n; break; }
                }
            }
            cur = next;
        }
        return cur;
    }

    // ---- Save states (doc/design/save-states.md) ----------------------
    // A state names a host file by its drive and the path below the drive's
    // folder ('/'-separated), never by the host path: the drives' folders
    // are the boot's (configure).  A file outside every drive cannot be
    // named; the save is refused (save_blocker).
    using SavedPath = std::pair<int32_t, std::string>;   // device index, path below its folder
    SavedPath saved_path(const std::string& host, int device = -1) const {
        for (size_t i = 0; i < devices_.size(); ++i) {
            if (device >= 0 && size_t(device) != i) continue;
            const std::string& d = devices_[i].host;
            if (host == d) return {int32_t(i), std::string()};
            if (!d.empty() && host.size() > d.size() + 1 && host.compare(0, d.size(), d) == 0 &&
                (host[d.size()] == '/' || host[d.size()] == '\\'))
                return {int32_t(i), host.substr(d.size() + 1)};
        }
        return {-1, host};
    }
    std::string host_path(const SavedPath& p) const {
        const std::string& d = devices_[size_t(p.first)].host;
        return p.second.empty() ? d : d + "/" + p.second;
    }
    // Why the file system's state cannot be saved, or "".
    std::string save_blocker() const {
        for (const auto& [id, h] : handles_)
            if (saved_path(h->host, h->device).first < 0) return "a file open outside the emulated drives (" + h->host + ")";
        for (const auto* m : {&guest_times_, &created_order_})
            for (const auto& [host, v] : *m)
                if (saved_path(host).first < 0) return "a file outside the emulated drives (" + host + ")";
        for (const auto& [dir, slots] : free_slots_)
            if (saved_path(dir).first < 0) return "a folder outside the emulated drives (" + dir + ")";
        return {};
    }
    uint32_t dvd_gen() const { return dvd_gen_; }   // the discs put in so far

    // The open files (handles: a file each, duplicates sharing it), the
    // links, the tray, the volumes' cluster sizes, the times and directory
    // slots of what this session wrote.  Not the host's FILE handles (opened
    // again, reopen_files), the share counts (counted again from the files)
    // or the host's caches and notes (dvd_layout_, the misses and failed
    // opens).  The disc is the boot's (save_state.cpp refuses a save after
    // another was put in).  A load checks that every open file is there.
    template<class Ar> friend void state(Ar& ar, HleFs& fs) {
        std::map<uint32_t, uint32_t> ids;   // handle -> its file, an index into `files`
        std::vector<Handle> files;          // host: the path below its drive's folder
        std::map<SavedPath, uint64_t> times, created;
        std::map<SavedPath, std::vector<uint64_t>> free_slots;
        if constexpr (!Ar::loading) {
            std::map<const Handle*, uint32_t> index;
            for (const auto& [id, h] : std::map<uint32_t, std::shared_ptr<Handle>>(fs.handles_.begin(), fs.handles_.end())) {
                const auto [it, fresh] = index.emplace(h.get(), uint32_t(files.size()));
                if (fresh) {
                    files.push_back(*h);
                    files.back().host = fs.saved_path(h->host, h->device).second;
                }
                ids[id] = it->second;
            }
            for (const auto& [host, t] : fs.guest_times_) times[fs.saved_path(host)] = t;
            for (const auto& [host, n] : fs.created_order_) created[fs.saved_path(host)] = n;
            for (const auto& [dir, s] : fs.free_slots_) free_slots[fs.saved_path(dir)] = s;
        }
        ar.local(ids, files, times, created, free_slots);
        ar(fs.fallback_handle_, fs.links_, fs.dvd_tray_open_, fs.cluster_sectors_, fs.created_count_);
        if constexpr (Ar::loading) {
            const size_t nd = fs.devices_.size();
            for (const auto& [id, f] : ids) ar.check(f < files.size(), "a handle names no open file");
            for (const Handle& h : files) ar.check(h.device >= 0 && size_t(h.device) < nd, "an open file is on no drive");
            for (const auto* m : {&times, &created})
                for (const auto& [p, v] : *m) ar.check(p.first >= 0 && size_t(p.first) < nd, "a file time is on no drive");
            for (const auto& [p, v] : free_slots) ar.check(p.first >= 0 && size_t(p.first) < nd, "a folder is on no drive");
            if (!ar.ok()) return;
            if (!ar.stores()) {   // the dry pass: the open files are on this host
                for (const Handle& h : files) {
                    std::error_code ec;
                    const std::string host = fs.host_path({h.device, h.host});
                    // (A scratch partition's file: the HDD section puts it back.)
                    ar.check(h.dir || h.volume || h.image || is_scratch(fs.devices_[size_t(h.device)].partition) ||
                                 std::filesystem::is_regular_file(host, ec),
                             "the open file " + host + " is not there");
                }
                return;
            }
            fs.close_all();
            fs.shares_.clear();
            std::vector<std::shared_ptr<Handle>> made;
            for (Handle& h : files) {
                h.host = fs.host_path({h.device, h.host});
                if (!h.share_key.empty()) h.share_key = lower(h.host);
                h.fp = nullptr;
                made.push_back(std::make_shared<Handle>(std::move(h)));
            }
            for (const auto& [id, f] : ids) fs.handles_[id] = made[f];
            fs.guest_times_.clear();
            fs.created_order_.clear();
            fs.free_slots_.clear();
            for (const auto& [p, t] : times) fs.guest_times_[fs.host_path(p)] = t;
            for (const auto& [p, n] : created) fs.created_order_[fs.host_path(p)] = n;
            for (const auto& [p, s] : free_slots) fs.free_slots_[fs.host_path(p)] = s;
        }
    }
    // After a load: the open files' host handles and share counts.
    void reopen_files() {
        std::vector<Handle*> once;
        for (auto& [id, h] : handles_)
            if (std::find(once.begin(), once.end(), h.get()) == once.end()) once.push_back(h.get());
        for (Handle* h : once) {
            if (!h->dir && !h->volume && !h->image) {
                h->fp = fopen(h->host.c_str(), h->writable ? "r+b" : "rb");
                if (!h->fp && h->writable) {   // as create(): a read-only host file
                    h->fp = fopen(h->host.c_str(), "rb");
                    h->writable = false;
                }
            }
            share_add(h->share_key, h->share_held, h->share_allows, +1);
        }
    }

    // The hard disk, in three parts:
    //  - the sectors written to its raw volumes this session (raw_sectors_:
    //    kept in memory, the disk's only overlay);
    //  - the scratch partitions (3-5, the utility and cache drives X:, Y:,
    //    Z:) and every partition's boot sector, as state content: a title
    //    formats or fills them at each boot (a utility drive's new FATX boot
    //    sector holds a clock-derived volume ID), so they must not decide
    //    whether a state loads.  A load puts them back as they were.  The
    //    files this process wrote (their guest times are the HLEF section's)
    //    are in the state whole; the others by their SHA-1, and must be on
    //    the disk as they were;
    //  - a digest of the persistent partitions as the guest sees them
    //    (hdd_digest), which a load compares: they are written in place and
    //    cannot be put back, so a state loads only onto the ones it was
    //    saved with.
    struct ScratchFile {
        bool dir = false;
        bool held = false;                  // its contents are in the state
        std::array<uint8_t, 20> sha1 = {};  // (not held)
        std::vector<uint8_t> data;          // (held)
        template<class Ar> friend void state(Ar& ar, ScratchFile& f) {
            ar(f.dir, f.held, f.sha1);
            uint32_t n = uint32_t(f.data.size());
            ar.count(n);
            if constexpr (Ar::loading) {
                if (!ar.ok()) return;
                std::vector<uint8_t> d(n);
                const bool dry = ar.set_dry(false);
                ar.bytes(d.data(), n);
                ar.set_dry(dry);
                if (ar.ok()) f.data = std::move(d);   // (the load reads it into a new entry)
            } else {
                ar.bytes(f.data.data(), n);
            }
        }
    };
    static bool is_scratch(int part) { return part >= 3 && part <= 5; }
    // The scratch partitions' files and folders, by "Partition<N>/<path>":
    // with_contents, the files this process wrote with their contents and
    // the others' hashes; without, every file's hash.
    std::map<std::string, ScratchFile> scratch_files(bool with_contents) const {
        // The files this process wrote, by host path ('/' separators: a
        // host path may name the same file with either).
        auto slashed = [](std::string h) {
            for (char& ch : h) if (ch == '\\') ch = '/';
            return h;
        };
        std::set<std::string> written;
        for (const auto& [host, t] : written_) written.insert(slashed(host));
        std::map<std::string, ScratchFile> out;
        for (size_t i = 0; i < devices_.size(); ++i) {
            const Device& d = devices_[i];
            if (!is_scratch(d.partition) || d.host.empty()) continue;
            std::error_code ec;
            for (auto it = std::filesystem::recursive_directory_iterator(d.host, ec);
                 !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
                const std::string rel = it->path().lexically_relative(d.host).generic_string();
                ScratchFile f;
                std::error_code e2;
                f.dir = it->is_directory(e2);
                if (!f.dir) {
                    f.held = written.count(slashed(d.host + "/" + rel)) != 0;
                    if (f.held && with_contents) f.data = read_whole(it->path());
                    else {
                        const uint64_t size = uint64_t(std::filesystem::file_size(it->path(), e2));
                        content_hashes_->get(it->path(), size,
                                             std::filesystem::last_write_time(it->path(), e2).time_since_epoch().count(),
                                             f.sha1.data());
                    }
                }
                out.emplace("Partition" + std::to_string(d.partition) + "/" + rel, std::move(f));
            }
        }
        return out;
    }
    static std::vector<uint8_t> read_whole(const std::filesystem::path& p) {
        std::ifstream f(p, std::ios::binary);
        return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    }
    // The scratch partition `part`'s host folder, or "".
    std::string scratch_dir(int part) const {
        for (const Device& d : devices_)
            if (d.partition == part && is_scratch(part)) return d.host;
        return {};
    }
    template<class Ar> friend void state_hdd(Ar& ar, HleFs& fs) {
        std::map<std::string, ScratchFile> scratch;
        std::map<int32_t, std::vector<uint8_t>> boot;   // partition -> its boot sector file (none: not listed)
        if constexpr (!Ar::loading) {
            scratch = fs.scratch_files(true);
            for (int p = 1; p <= 5; ++p) {
                std::error_code ec;
                if (std::filesystem::is_regular_file(fs.boot_sector_path(p), ec)) boot[p] = read_whole(fs.boot_sector_path(p));
            }
            std::string digest = fs.hdd_digest();
            ar(fs.raw_sectors_, scratch, boot, digest);
        } else {
            decltype(fs.raw_sectors_) raw;
            std::string digest;
            ar.local(raw, scratch, boot, digest);
            for (const auto& [part, sectors] : raw)
                for (const auto& [at, s] : sectors)
                    ar.check(part >= 1 && part <= 5 && !(at & 511) && s.size() == 512, "a written sector is not one");
            for (const auto& [p, b] : boot) ar.check(p >= 1 && p <= 5 && b.size() <= 512, "a boot sector is not one");
            for (const auto& [rel, f] : scratch) {
                const bool scratch_part = rel.size() > 11 && rel.compare(0, 9, "Partition") == 0 && is_scratch(rel[9] - '0') &&
                                          rel[10] == '/';
                ar.check(scratch_part && rel.find("..") == std::string::npos && rel.find('\\') == std::string::npos &&
                             !fs.scratch_dir(rel[9] - '0').empty(),
                         "a scratch partition entry is not one: " + rel);
            }
            if (ar.ok() && !ar.stores()) {
                ar.check(digest == fs.hdd_digest(),
                         "the hard disk's files (" + fs.hdd_dir_ +
                             ") changed since the state was saved: the state predates the disk's current contents, "
                             "so load a newer state or restore the disk from when the state was made (a state holds "
                             "no copy of the disk's persistent files)");
                // The scratch files the state has by their hash only must be there as they were.
                const std::map<std::string, ScratchFile> now = fs.scratch_files(false);
                for (const auto& [rel, f] : scratch) {
                    if (f.dir || f.held) continue;
                    const auto n = now.find(rel);
                    ar.check(n != now.end() && !n->second.dir && n->second.sha1 == f.sha1,
                             "the hard disk's scratch file " + rel + " (" + fs.hdd_dir_ +
                                 ") changed since the state was saved, and the state holds only its hash: load a "
                                 "newer state");
                }
            }
            if (ar.stores()) {
                fs.raw_sectors_ = std::move(raw);
                fs.restore_scratch(scratch, boot);
            }
        }
    }
    // A load: the scratch partitions and the boot sectors as the state has
    // them (the open files were closed by the HLEF section's load).
    void restore_scratch(const std::map<std::string, ScratchFile>& scratch, const std::map<int32_t, std::vector<uint8_t>>& boot) {
        std::error_code ec;
        for (int p = 3; p <= 5; ++p) {   // what the state does not list goes
            const std::string dir = scratch_dir(p);
            if (dir.empty()) continue;
            std::vector<std::filesystem::path> gone;
            for (auto it = std::filesystem::recursive_directory_iterator(dir, ec);
                 !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
                const std::string rel = "Partition" + std::to_string(p) + "/" + it->path().lexically_relative(dir).generic_string();
                const auto s = scratch.find(rel);
                std::error_code e2;
                if (s == scratch.end() || s->second.dir != it->is_directory(e2)) gone.push_back(it->path());
            }
            for (const auto& g : gone) std::filesystem::remove_all(g, ec);
        }
        for (const auto& [rel, f] : scratch) {
            const std::string host = scratch_dir(rel[9] - '0') + rel.substr(10);
            if (f.dir) { std::filesystem::create_directories(host, ec); continue; }
            if (!f.held) continue;
            std::filesystem::create_directories(std::filesystem::path(host).parent_path(), ec);
            if (FILE* fp = fopen(host.c_str(), "wb")) {
                if (!f.data.empty()) fwrite(f.data.data(), 1, f.data.size(), fp);
                fclose(fp);
            }
            content_hashes_->dirty(host);
            written_[host] = 1;
            if (auto g = guest_times_.find(host); g != guest_times_.end()) set_host_time(host, g->second);
        }
        for (int p = 1; p <= 5; ++p) {
            const std::string bp = boot_sector_path(p);
            const auto b = boot.find(p);
            if (b == boot.end()) {
                std::filesystem::remove(bp, ec);
            } else if (FILE* fp = fopen(bp.c_str(), "wb")) {
                fwrite(b->second.data(), 1, b->second.size(), fp);
                fclose(fp);
            }
            content_hashes_->dirty(bp);
        }
    }
    // SHA-1 (hex) over the hard disk's persistent host folders: each
    // persistent partition's (1, 2) files and folders (path below the
    // partition, kind, size, contents) and partition0.bin.  Not the scratch
    // partitions or the boot sectors (state_hdd holds them).  No host times: a copy, backup or
    // sync of the folders that leaves names and contents alone keeps the
    // states made on them loadable.  Each file's contents hash is kept by its
    // size and host time (HddContentHashes, persisted next to the folders),
    // so an unchanged file is not read again.
    std::string hdd_digest() const {
        sha1_detail::SHA1_CTX c;
        sha1_detail::sha1_init(&c);
        auto mix = [&](const void* p, size_t n) { sha1_detail::sha1_update(&c, static_cast<const uint8_t*>(p), n); };
        auto mix_u64 = [&](uint64_t v) {
            uint8_t b[8];
            for (int i = 0; i < 8; ++i) b[i] = uint8_t(v >> (8 * i));
            mix(b, 8);
        };
        auto mix_file = [&](const std::string& rel, const std::filesystem::path& p) {
            std::error_code ec;
            const auto st = std::filesystem::status(p, ec);
            if (!std::filesystem::exists(st)) return;
            const bool dir = std::filesystem::is_directory(st);
            mix(rel.c_str(), rel.size() + 1);
            mix_u64(dir);
            if (dir) return;
            // The length hashed, not the listed size (HddContentHashes: on
            // Windows it lags while a handle writes the file).
            const uint64_t size = uint64_t(std::filesystem::file_size(p, ec));
            uint8_t h[20];
            mix_u64(content_hashes_->get(p, size, std::filesystem::last_write_time(p, ec).time_since_epoch().count(), h));
            mix(h, sizeof h);
        };
        for (const Device& d : devices_) {
            if (d.partition < 1 || is_scratch(d.partition) || d.host.empty()) continue;
            const std::string tag = "Partition" + std::to_string(d.partition);
            std::vector<std::pair<std::string, std::filesystem::path>> named;
            std::error_code ec;
            for (auto it = std::filesystem::recursive_directory_iterator(d.host, ec);
                 !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
                named.emplace_back(tag + "/" + it->path().lexically_relative(d.host).generic_string(), it->path());
            std::sort(named.begin(), named.end());
            mix_file(tag, d.host);
            for (const auto& [rel, p] : named) mix_file(rel, p);
        }
        mix_file("partition0.bin", hdd_dir_ + "/partition0.bin");
        uint8_t d[20];
        content_hashes_->persist();
        sha1_detail::sha1_final(&c, d);
        static const char* hexd = "0123456789abcdef";
        std::string s;
        for (uint8_t b : d) { s += hexd[b >> 4]; s += hexd[b & 15]; }
        return s;
    }

private:
    struct Device {
        std::string nt;        // lower-case NT device name
        std::string host;      // host directory ("" for the raw disk)
        int         partition; // -1 = title media, 0 = raw disk, 1-5
        bool        read_only;
    };

    static std::string lower(std::string s) {
        for (auto& c : s) c = (char)tolower((unsigned char)c);
        return s;
    }
    static std::string normalize(std::string s) {
        for (auto& c : s) if (c == '/') c = '\\';
        while (s.size() > 1 && s.back() == '\\') s.pop_back();
        return s;
    }
    // `path` starts with `prefix` and ends there or at a separator.
    static bool prefix_match(const std::string& path, const std::string& prefix) {
        if (path.compare(0, prefix.size(), prefix) != 0) return false;
        return path.size() == prefix.size() || path[prefix.size()] == '\\';
    }
    static bool seek(FILE* fp, uint64_t pos) {
#ifdef _WIN32
        return _fseeki64(fp, (long long)pos, SEEK_SET) == 0;
#else
        return fseeko(fp, (off_t)pos, SEEK_SET) == 0;
#endif
    }

    // FATX boot sector: "FATX", volume id, sectors per cluster (offset 8).
    void note_boot_sector(int part, const uint8_t* boot) {
        uint32_t spc = 0;
        memcpy(&spc, boot + 8, 4);
        if (spc >= 1 && spc <= 1024 && (spc & (spc - 1)) == 0) cluster_sectors_[part] = spc;
    }
    std::string boot_sector_path(int part) const {
        return hdd_dir_ + "/Partition" + std::to_string(part) + ".fatx";
    }

    void note_title_update_block(const std::string& name, uint32_t disposition) {
        const uint32_t n = title_update_blocks_.fetch_add(1, std::memory_order_relaxed);
        if (n < 8)
            xlog::print(xlog::Level::warning,
                        "[hle-fs] title update blocked: %s %s (XERMU_TITLE_UPDATES=allow lets it through)\n",
                        disposition == 1 || disposition == 4 ? "hid" : "refused to create", name.c_str());
    }

    void note_dvd_miss(const Device& dev, const std::string& host) {
        std::string rel = host.size() > dev.host.size() ? host.substr(dev.host.size()) : std::string();
        for (char& c : rel) if (c == '/') c = '\\';
        while (!rel.empty() && rel[0] == '\\') rel.erase(0, 1);
        const std::string shown = "D:\\" + rel;
        const uint32_t n = dvd_misses_.fetch_add(1, std::memory_order_relaxed);
        if (n == 0) {
            std::lock_guard<std::mutex> lock(dvd_miss_m_);
            first_dvd_miss_ = shown;
        }
        if (n < 8)
            xlog::print(xlog::Level::warning, "[hle-fs] title media: %s not found (in %s)\n", shown.c_str(),
                        dvd_image_ ? dvd_image_->path().c_str() : dev.host.c_str());
    }

    uint32_t add_handle(Handle&& h) {
        uint32_t id = fallback_handle_;
        fallback_handle_ += 4;
        handles_[id] = std::make_shared<Handle>(std::move(h));
        return id;
    }

    void close_all() {
        for (auto& [id, h] : handles_) {   // the file's last handle closes it
            if (h.use_count() == 1 && h->fp) fclose(h->fp);
            h.reset();
        }
        handles_.clear();
    }

 public:
    // Raw sectors: partition0 persists in <hdd_dir>/partition0.bin (the
    // cache partition table lives there); the other partitions keep what
    // was written in memory for the session.
    void raw_read(int device, uint64_t pos, uint8_t* buf, uint32_t len) {
        memset(buf, 0, len);
        int part = devices_[device].partition;
        if (part == 0) {
            if (FILE* f = fopen((hdd_dir_ + "/partition0.bin").c_str(), "rb")) {
                if (seek(f, pos)) {
                    const size_t n = fread(buf, 1, len, f);
                    if (n < len) note_read_error(f, buf, n, len);
                }
                fclose(f);
            }
            return;
        }
        auto& m = raw_sectors_[part];
        for (uint32_t i = 0; i < len; ++i) {
            auto it = m.find((pos + i) & ~511ull);
            if (it != m.end()) buf[i] = it->second[(pos + i) & 511];
        }
    }
    void raw_write(int device, uint64_t pos, const uint8_t* buf, uint32_t len) {
        int part = devices_[device].partition;
        if (part == 0) {
            std::string p = hdd_dir_ + "/partition0.bin";
            FILE* f = fopen(p.c_str(), "r+b");
            if (!f) f = fopen(p.c_str(), "w+b");
            if (f) { if (seek(f, pos)) fwrite(buf, 1, len, f); fclose(f); }
            content_hashes_->dirty(p);
            return;
        }
        // A FATX boot sector at offset 0 formats the volume.
        if (pos == 0 && len >= 16 && memcmp(buf, "FATX", 4) == 0) {
            std::error_code ec;
            for (const auto& e : std::filesystem::directory_iterator(devices_[device].host, ec))
                std::filesystem::remove_all(e.path(), ec);
            move_guest_times(devices_[device].host, {});
            raw_sectors_[part].clear();
            note_boot_sector(part, buf);
            if (FILE* f = fopen(boot_sector_path(part).c_str(), "wb")) {
                fwrite(buf, 1, std::min<uint32_t>(len, 512), f);
                fclose(f);
            }
            content_hashes_->dirty(boot_sector_path(part));
        }
        auto& m = raw_sectors_[part];
        for (uint32_t i = 0; i < len; ++i) {
            auto& sec = m[(pos + i) & ~511ull];
            if (sec.empty()) sec.assign(512, 0);
            sec[(pos + i) & 511] = buf[i];
        }
    }

 private:
    // File handles use a range of their own, apart from the kernel's other
    // (event, thread) handles.
    uint32_t fallback_handle_ = 0x10000;
    std::string hdd_dir_;
    // hdd_digest's per-file contents hashes.
    std::unique_ptr<HddContentHashes> content_hashes_ = std::make_unique<HddContentHashes>();
    std::vector<Device> devices_;
    std::vector<std::pair<std::string, std::string>> links_;
    // Handles to the same file object (NtDuplicateObject) share it.
    std::unordered_map<uint32_t, std::shared_ptr<Handle>> handles_;
    std::map<int, std::map<uint64_t, std::vector<uint8_t>>> raw_sectors_;
    std::shared_ptr<XisoImage> dvd_image_;   // the title media's XISO, if any
    bool     dvd_tray_open_ = false;
    bool     dvd_medium_    = false;          // a disc in the title media's drive
    uint32_t dvd_gen_       = 0;              // counts the discs put in (Handle::dvd_gen)
    void set_dvd_host(const std::string& host, bool medium) {
        for (auto& d : devices_)
            if (d.partition < 0) d.host = host;
        dvd_medium_ = medium;
        ++dvd_gen_;
    }
    // The title media directory as the XDVDFS image the VFS builds for a
    // folder (systems::xbox::media::build_xdvdfs_from_host, the layout the DVD drive reads a
    // folder disc in), for the sector of each file (dvd_extent); built for
    // the disc dvd_layout_gen_ (~0: none yet; null if it cannot be built).
    std::shared_ptr<XisoImage> dvd_layout_;
    uint32_t dvd_layout_gen_ = ~0u;
    // Files left out of dvd_layout_ (a case clash on a case-sensitive host,
    // 4 GiB or more): the layout's lookup, which ignores case, would give
    // them another file's place, so they go untimed.
    std::vector<std::string> dvd_left_out_;
    bool left_out_of_layout(const std::string& rel) const {
        return !dvd_image_ && std::find(dvd_left_out_.begin(), dvd_left_out_.end(), rel) != dvd_left_out_.end();
    }
    void build_dvd_layout(const std::string& root) {
        dvd_layout_.reset();
        dvd_layout_gen_ = dvd_gen_;
        std::string err;
        auto img = std::make_shared<XisoImage>();
        // (Lenient: a file XDVDFS cannot hold only loses its timing.)
        dvd_left_out_.clear();
        vfs::FilePtr built = systems::xbox::media::build_xdvdfs_from_host(root, err, &dvd_left_out_);
        if (built && !err.empty())
            xlog::print(xlog::Level::warning, "[hle] DVD timing: left out of the disc's layout: %s\n", err.c_str());
        std::string e2;
        if (img->open(std::move(built), root, e2)) dvd_layout_ = std::move(img);
    }

public:
    // ---- Drive timing (accurate IDE timing; drive_mechanics.hpp) ----
    // Where a read of `length` bytes at `offset` (< 0: the position) of a
    // file on the title media lies on the disc: the byte offset from the
    // XDVDFS partition's start and the bytes the read gets.  An image's
    // files (XISO, or a folder or archive opened through systems::xbox::media::open_disc) lie
    // where the image has them.  A host directory's files lie where the
    // VFS's image of it has them (build_xdvdfs_from_host: directory tables
    // breadth-first from sector 33, then the files' data in path order),
    // as for the same folder in an archive or in the DVD drive: an
    // estimate, the original disc's layout is not known.  False: not a
    // read of the title media, or nothing to read.
    // A synchronous unbuffered read of a hard disk file (drive timing): its
    // sectors, at a stand-in position on the disk (the host folder keeps no
    // sector layout: each file gets a fixed place from the hash of its guest
    // path, the partition and the path below it in upper case, its data
    // contiguous from there).  Not the host path: where the hard disk's
    // folder lies, and the host's separators, would move the file and so
    // change the seek times a title sees.
    struct HddExtent { uint32_t lba = 0, count = 0; };
    static constexpr uint32_t HDD_STAND_IN_SECTORS = 15'633'072;   // an 8 GB disk
    bool hdd_extent(uint32_t handle, int64_t offset, uint32_t length, HddExtent& e) {
        Handle* h = get(handle);
        if (!h || h->device < 0 || devices_[h->device].partition < 1 || h->dir || h->volume || !length) return false;
        if (!h->unbuffered || !h->synchronous) return false;
        const uint64_t pos = offset >= 0 ? (uint64_t)offset : h->pos;
        uint32_t hash = 2166136261u;   // FNV-1a
        auto mix = [&](char c) { hash = (hash ^ (uint8_t)c) * 16777619u; };
        for (const char c : std::to_string(devices_[h->device].partition)) mix(c);
        for (const char c : saved_path(h->host, h->device).second)
            mix(c == '/' ? '\\' : (char)std::toupper((unsigned char)c));
        e.lba = (uint32_t)((hash % (HDD_STAND_IN_SECTORS / 2) + pos / 512) % HDD_STAND_IN_SECTORS);
        e.count = (uint32_t)((pos % 512 + length + 511) / 512);
        return true;
    }
    struct DvdExtent { uint64_t disc_offset = 0; uint32_t length = 0; bool unbuffered = false, synchronous = true; };
    bool dvd_extent(uint32_t handle, int64_t offset, uint32_t length, DvdExtent& e) {
        Handle* h = get(handle);
        if (!h || h->device < 0 || devices_[h->device].partition >= 0 || h->dir || !length) return false;
        if (!dvd_ready() || h->dvd_gen != dvd_gen_) return false;
        const uint64_t pos = offset >= 0 ? (uint64_t)offset : h->pos;
        uint64_t size, start;
        if (h->volume) {
            return false;                         // raw title media reads: not timed
        } else if (h->image) {
            size = h->img.size;
            start = uint64_t(h->img.sector) * XisoImage::SECTOR;
        } else {
            if (dvd_layout_gen_ != dvd_gen_) build_dvd_layout(devices_[h->device].host);
            const auto rel = std::filesystem::path(h->host).lexically_relative(devices_[h->device].host);
            XisoImage::Entry f;
            if (!dvd_layout_ || left_out_of_layout(rel.generic_string()) || !dvd_layout_->lookup(rel.generic_string(), f) || f.dir)
                return false;
            size = f.size;
            start = uint64_t(f.sector) * XisoImage::SECTOR;
        }
        if (pos >= size) return false;
        e.disc_offset = start + pos;
        e.length = (uint32_t)std::min<uint64_t>(length, size - pos);
        e.unbuffered = h->unbuffered;
        e.synchronous = h->synchronous;
        return true;
    }
    // The title media's image holding the host path `host` (the XISO, or
    // the VFS's image of the media folder) and the path in it; null if
    // `host` is not on the title media or no disc is ready.
    const XisoImage* dvd_image_of(const std::string& host, std::string& rel) {
        if (!dvd_ready()) return nullptr;
        if (dvd_image_) {
            if (!in_image(host)) return nullptr;
            rel = host.substr(6);
            return dvd_image_.get();
        }
        const Device* dvd = nullptr;
        for (const auto& d : devices_) if (d.partition < 0) { dvd = &d; break; }
        if (!dvd || dvd->host.empty()) return nullptr;
        const auto r = std::filesystem::path(host).lexically_relative(dvd->host);
        if (r.empty() || *r.begin() == "..") return nullptr;
        rel = r == "." ? std::string() : r.generic_string();
        if (dvd_layout_gen_ != dvd_gen_) build_dvd_layout(dvd->host);
        return dvd_layout_.get();
    }
    // Where the title media's file `host` lies: its byte offset from the
    // XDVDFS partition's start and its size.  False if it is not a file on
    // the title media.
    bool dvd_file_extent(const std::string& host, uint64_t& start, uint64_t& size) {
        std::string rel;
        const XisoImage* img = dvd_image_of(host, rel);
        XisoImage::Entry e;
        if (!img || left_out_of_layout(rel) || !img->lookup(rel, e) || e.dir) return false;
        start = uint64_t(e.sector) * XisoImage::SECTOR;
        size = e.size;
        return true;
    }
    // The directory sectors the file system reads to find `r` on the title
    // media (each component's search from the root directory, as the XDVDFS
    // driver walks a path), also when the name is not there.  False if `r`
    // is not on the title media.
    bool dvd_lookup_sectors(const Resolved& r, std::vector<uint32_t>& sectors) {
        if (r.device < 0 || r.device >= (int)devices_.size() || devices_[r.device].partition >= 0 || r.volume) return false;
        std::string rel;
        const XisoImage* img = dvd_image_of(r.host, rel);
        if (!img || left_out_of_layout(rel)) return false;
        XisoImage::Entry e;
        img->lookup(rel, e, &sectors);
        return true;
    }
private:
    std::map<int, uint32_t> cluster_sectors_;
    TitleUpdatePolicy title_updates_ = TitleUpdatePolicy::Block;
    std::atomic<uint32_t> title_update_blocks_{0};
    std::atomic<uint32_t> dvd_misses_{0};
    struct FailedOpen { char name[96]; uint32_t status; };
    FailedOpen failed_opens_[FAILED_OPENS] = {};
    uint32_t failed_open_count_ = 0;
    mutable std::mutex dvd_miss_m_;
    std::string first_dvd_miss_;
};

// Save states: an open file (HleFs's state: `host` holds the path below its
// drive's folder there, share_key only whether the file counts in the
// share checks).
template<class Ar> void state(Ar& ar, HleFs::Handle& h) {
    uint64_t next = h.next_entry;
    bool shared = !h.share_key.empty();
    ar(h.device, h.host, h.image, h.img, h.dir, h.volume, h.writable, h.delete_on_close, h.access, h.share_held,
       h.share_allows, h.pos, h.entries, h.mask, h.enumerated, h.dvd_gen, h.unbuffered, h.synchronous);
    ar.local(next, shared);
    if (ar.stores()) {
        h.next_entry = size_t(next);
        h.share_key = shared ? "1" : "";
    }
}

} // namespace xbe
