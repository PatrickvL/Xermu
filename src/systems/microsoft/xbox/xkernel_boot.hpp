#pragma once
// ---------------------------------------------------------------------------
// xkernel_boot.hpp — boot a guest kernel through the loader hand-off of the
// open Xbox kernel (oxkrnl/, doc/design/oxkrnl.md).
//
// What a real boot's 2BL leaves behind, plus the launch XBE preloaded:
//   - the kernel PE at its link address (0x80010000 = physical 0x10000);
//   - page tables at physical 0xF000: low RAM identity mapped and all of
//     RAM again at 0x80000000, with 4 MB pages;
//   - protected mode, flat segments, interrupts off, EIP = KernelEntry;
//   - EAX = XK_BOOT_MAGIC, EBX = physical address of an XkBootInfo naming
//     the RAM size and the raw XBE file, copied below the top of RAM.
// No emulator I/O ports: the kernel drives the emulated hardware.
// ---------------------------------------------------------------------------

#include "systems/microsoft/xbox/cert_keys.hpp"
#include "systems/microsoft/xbox/hle/bootstrap.hpp"
#include "systems/microsoft/xbox/pe_loader.hpp"
#include "systems/microsoft/xbox/hdd_image.hpp"
#include "systems/microsoft/xbox/hdd_layout.hpp"
#include "systems/microsoft/xbox/fatx_volume.hpp"
#include "systems/microsoft/xbox/media/dashboard.hpp"
#include "vfs/qcow2_image.hpp"
#include "vfs/vfs.hpp"
#include "../../../../oxkrnl/include/xboxkrnl/bootinfo.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace systems::inline microsoft::xbox {

namespace xkernel {
static constexpr uint32_t CONTIGUOUS_VA = 0x80000000u;  // RAM mirrored here
static constexpr uint32_t PAGE_DIR_PA   = 0x0000F000u;  // where the 2BL puts it
static constexpr uint32_t TOP_RESERVE   = 0x00100000u;  // kept free below the top of RAM
}

// The kernel's entry state, as the 2BL leaves it.
inline void xkernel_setup_2bl_state(Executor& exec) {
    auto* pd = reinterpret_cast<uint32_t*>(exec.ram + xkernel::PAGE_DIR_PA);
    memset(pd, 0, 0x1000);
    for (uint32_t pa = 0; pa < exec.ram_size; pa += 0x400000u) {
        pd[pa >> 22] = pa | 0xE3u;                                  // identity
        pd[(xkernel::CONTIGUOUS_VA + pa) >> 22] = pa | 0xE3u;       // contiguous view
    }
    auto& ctx = exec.ctx;
    ctx.cr0 = 0x80000031u;   // PE, ET, NE, PG
    ctx.cr3 = xkernel::PAGE_DIR_PA;
    ctx.cr4 = 0x00000610u;   // PSE, OSFXSR, OSXMMEXCPT
    ctx.cs_sel = 0x08;
    ctx.ds_sel = ctx.es_sel = ctx.ss_sel = ctx.fs_sel = ctx.gs_sel = 0x10;
    ctx.fs_base = ctx.gs_base = 0;
    ctx.gp[GP_ESP] = xkernel::CONTIGUOUS_VA + xkernel::PAGE_DIR_PA;   // below the page directory
    ctx.gp[GP_EBP] = 0;
    ctx.eflags = 0x00000002u;
    ctx.virtual_if = false;
}

// The XBE's Xbox object name: \Device\CdRom0\<file name>.
inline std::string xkernel_xbe_nt_path(const std::string& host_path) {
    size_t sep = host_path.find_last_of("/\\");
    return "\\Device\\CdRom0\\" + (sep == std::string::npos ? host_path : host_path.substr(sep + 1));
}

// A hard disk for titles booted from a disc: the five partitions of a
// retail disk (1 data E:, 2 shell C:, 3-5 cache X: Y: Z:), freshly
// formatted FATX with 16 KiB clusters, as retail disks have (XAPI checks
// the cluster size), and empty roots.  The data partition has 512 MiB
// (32 K blocks; titles refuse to save, or ask to free blocks, when it has
// fewer than they need: Halo asks for 2600), the shell partition a retail
// disk's 500 MiB (room for a dashboard: install_dashboard),
// and the three cache partitions a retail disk's 750 MiB each (titles
// copy their data to the utility drive: Halo's maps, Galleon's resources,
// Blowout's 83 MB sound archive).  The image is held in RAM, zero pages
// mapped lazily, so only what the title writes takes memory.
// XERMU_XKERNEL_CACHE_MB: smaller cache partitions for the tools (16 to
// 750 MiB; 750 without it).
inline uint32_t xkernel_cache_mb_from_env() {
    const char* e = getenv("XERMU_XKERNEL_CACHE_MB");
    return e && *e ? (uint32_t)strtoul(e, nullptr, 10) : 750;
}

// A zero-filled disk image whose pages the host maps when first written
// (calloc of a large block maps zero pages), unlike a std::vector, which
// writes every byte.  On Windows, where calloc would commit the whole
// block, it is reserved and committed in chunks as touched
// (xkernel_disk.cpp).
uint8_t* xkernel_disk_alloc(size_t bytes);
void xkernel_disk_free(uint8_t* p, size_t bytes);

class XkernelDisk {
public:
    XkernelDisk() = default;
    explicit XkernelDisk(size_t bytes) : ptr_(xkernel_disk_alloc(bytes)), size_(ptr_ ? bytes : 0) {}
    XkernelDisk(XkernelDisk&& o) noexcept : ptr_(o.ptr_), size_(o.size_) { o.ptr_ = nullptr; o.size_ = 0; }
    XkernelDisk& operator=(XkernelDisk&& o) noexcept {
        if (this != &o) { xkernel_disk_free(ptr_, size_); ptr_ = o.ptr_; size_ = o.size_; o.ptr_ = nullptr; o.size_ = 0; }
        return *this;
    }
    XkernelDisk(const XkernelDisk&) = delete;
    XkernelDisk& operator=(const XkernelDisk&) = delete;
    ~XkernelDisk() { xkernel_disk_free(ptr_, size_); }
    uint8_t* data() { return ptr_; }
    size_t size() const { return size_; }
    uint8_t& operator[](size_t i) { return ptr_[i]; }
private:
    uint8_t* ptr_ = nullptr;
    size_t size_ = 0;
};

inline XkernelDisk xkernel_title_disk(uint32_t cache_mb = 750) {
    constexpr uint32_t PARTS = 5, FIRST_LBA = 8, DATA_SECTORS = 512 * 2048;
    constexpr uint32_t SHELL_SECTORS = uint32_t(retail_hdd_partition(2).length / 512);
    if (cache_mb < 16) cache_mb = 16;
    if (cache_mb > 750) cache_mb = 750;
    const uint32_t cache = cache_mb * 2048;
    uint32_t sectors[PARTS] = {DATA_SECTORS, SHELL_SECTORS, cache, cache, cache};
    auto put32 = [](XkernelDisk& v, size_t off, uint32_t x) { memcpy(&v[off], &x, 4); };
    uint64_t total = FIRST_LBA;
    for (uint32_t s : sectors) total += s;
    XkernelDisk disk(total * 512);
    if (!disk.data()) return disk;
    vfs::MemDisk md(disk.data(), disk.size());
    memcpy(&disk[0], "****PARTINFO****", 16);
    const char* names[PARTS] = {"XBOX DATA       ", "XBOX SHELL      ", "XBOX GAME SWAP 1", "XBOX GAME SWAP 2",
                                "XBOX GAME SWAP 3"};
    uint32_t lba = FIRST_LBA;
    for (uint32_t p = 0; p < PARTS; ++p) {
        const size_t e = 48 + p * 32;
        memcpy(&disk[e], names[p], 16);
        put32(disk, e + 16, 0x80000000u);   // PE_PARTFLAGS_IN_USE
        put32(disk, e + 20, lba);
        put32(disk, e + 24, sectors[p]);
        fatx_format(md, (uint64_t)lba * 512, (uint64_t)sectors[p] * 512, 0x10000000u + p);
        lba += sectors[p];
    }
    return disk;
}

// A retail-layout hard disk (hdd_layout.hpp) with its five partitions
// freshly formatted, as a retail console's disk comes, written to the
// zeroed disk `disk`.
inline bool retail_disk_format(vfs::BlockDisk& disk) {
    bool ok = true;
    for (int p = 1; p <= 5; ++p) {
        const HddPartition g = retail_hdd_partition(p);
        ok = fatx_format(disk, g.start, g.length, 0x10000000u + uint32_t(p)) && ok;
    }
    return ok;
}

// The --hdd value that asks for a disk held in RAM and dropped at exit (a
// clean disk for each run, as tests want) instead of the persistent one.
constexpr const char* HDD_IN_MEMORY = ":memory:";

// The persistent disk of retail kernel boots in the hard disk directory
// `dir` ("" = HleFs::default_hdd_dir, $XERMU_HDD_DIR when set):
// retail_disk.qcow2, or retail_disk.img (raw, `raw`).  Without `raw`, a
// retail_disk.img made before qcow2 was the default stays in use while
// there is no retail_disk.qcow2.
inline std::string retail_disk_path(bool raw, const std::string& dir = {}) {
    const std::filesystem::path d = vfs::u8path(dir.empty() ? xbe::HleFs::default_hdd_dir() : dir);
    const std::filesystem::path img = d / "retail_disk.img", q = d / "retail_disk.qcow2";
    std::error_code ec;
    return vfs::u8str(raw || (!std::filesystem::exists(q, ec) && std::filesystem::exists(img, ec)) ? img : q);
}

// Creates the persistent disk at `path` when it does not exist, formatted:
// a qcow2 image (".qcow2": it holds only what was written) or a sparse raw
// file of the retail size, formatted through a mapping.  It is made under
// a temporary name and renamed when complete, so an interrupted creation
// is not reused.
inline bool ensure_retail_disk(const std::string& path, std::string& err) {
    std::error_code ec;
    const std::filesystem::path fp = vfs::u8path(path);
    if (std::filesystem::exists(fp, ec)) return true;
    std::filesystem::create_directories(fp.parent_path(), ec);
    const std::string tmp = path + ".new";
    std::filesystem::remove(vfs::u8path(tmp), ec);
    const uint64_t size = retail_hdd_partition(0).length;
    bool ok;
    if (vfs::extension(path) == ".qcow2") {
        if (!vfs::create_qcow2(tmp, size, err)) return false;
        const auto disk = vfs::open_qcow2_disk(tmp, err);
        ok = disk && retail_disk_format(*disk) && disk->flush();
    } else {
        if (!HddImageFile::create_sparse(tmp, size, err)) return false;
        HddImageFile f;
        if (!f.open(tmp, err)) return false;
        vfs::MemDisk md(f.data(), f.size());
        ok = retail_disk_format(md);
    }
    if (!ok) {
        if (err.empty()) err = tmp + ": cannot be formatted";
        return false;
    }
    std::filesystem::rename(vfs::u8path(tmp), fp, ec);
    if (ec) {
        err = path + ": " + ec.message();
        return false;
    }
    return true;
}

// A retail-layout disk held in RAM (HDD_IN_MEMORY); the guest's writes
// last until the machine stops.
inline XkernelDisk retail_title_disk() {
    XkernelDisk disk(retail_hdd_partition(0).length);
    if (disk.data()) {
        vfs::MemDisk md(disk.data(), disk.size());
        retail_disk_format(md);
    }
    return disk;
}

// Whether the image at `path` (a VFS path) is a qcow2 image.
inline bool is_qcow2(const std::string& path) {
    std::string err;
    const vfs::FilePtr f = vfs::open(path, err);
    uint8_t magic[4] = {};
    return f && f->read(0, magic, 4) == 4 && memcmp(magic, "QFI\xfb", 4) == 0;
}

// The machine's hard disk: the user's image file when one is given, raw
// or qcow2 (guest writes land in it; a qcow2 inside an archive is first
// imported to a raw image next to the archive; a host path that does not
// exist gets a new formatted disk, qcow2 when it ends in ".qcow2").  Otherwise a retail kernel
// (`retail`) gets the persistent disk (retail_disk_path, hdd_raw),
// created on first use, and the guest kernel a generated disk in RAM;
// HDD_IN_MEMORY gives either kind a disk in RAM.  Kept until the machine
// stops.
struct MachineHdd {
    XkernelDisk  generated;
    HddImageFile file;
    std::shared_ptr<vfs::BlockDisk> disk;   // what the drive reads and writes
};
inline bool attach_hdd(XboxSystem& sys, MachineHdd& d, const BootConfig& cfg, bool retail, std::string& err) {
    const bool in_memory = cfg.hdd_path == HDD_IN_MEMORY;
    std::string path = in_memory ? std::string() : cfg.hdd_path;
    if (path.empty() && retail && !in_memory) {
        path = retail_disk_path(cfg.hdd_raw, cfg.hdd_dir);
    }
    if (!path.empty() && !vfs::is_archive_path(path) && !ensure_retail_disk(path, err)) return false;
    std::error_code ec;
    if (!path.empty() && is_qcow2(path) && std::filesystem::is_regular_file(vfs::u8path(path), ec)) {
        if (!(d.disk = vfs::open_qcow2_disk(path, err))) return false;
    } else if (!path.empty()) {
        if (is_qcow2(path)) {   // in an archive: imported once
            const std::string raw = vfs::disk_import_path(path);
            if (!std::filesystem::exists(vfs::u8path(raw), ec) && !vfs::qcow2_import(path, raw, err)) return false;
            path = raw;
        }
        if (!d.file.open(path, err)) return false;
        d.disk = std::make_shared<vfs::MemDisk>(d.file.data(), d.file.size());
    } else {
        d.generated = retail ? retail_title_disk() : xkernel_title_disk(xkernel_cache_mb_from_env());   // XERMU_XKERNEL_CACHE_MB
        d.disk = std::make_shared<vfs::MemDisk>(d.generated.data(), d.generated.size());
    }
    // A disk larger than the default reports its own size (LBA28 limit).
    const uint64_t sectors = std::min<uint64_t>(d.disk->size() / 512, 0x0FFFFFFFu);
    if (!path.empty() && sectors > sys.hw->ide.hdd.capacity) sys.hw->ide.hdd.capacity = uint32_t(sectors);
    sys.hw->ide.hdd.disk = d.disk.get();
    sys.hw->ide.hdd.image_size = d.disk->size();
    return true;
}

// The attached hard disk's system partition gets a dashboard when it has
// none (media::provide_dashboard, cfg.dashboards): what a retail kernel,
// or oxkrnl, reboots into.  Returns the log line ("" nothing to say).
inline std::string provide_hdd_dashboard(XboxSystem& sys, const BootConfig& cfg) {
    uint32_t title_id = 0;
    if (!cfg.xbe_path.empty()) xbe::xbe_file_title_id(cfg.xbe_path, title_id);
    vfs::BlockDisk* disk = sys.hw->ide.hdd.disk;
    return disk ? media::provide_dashboard(cfg.dashboards, cfg.dashboard_choice, title_id, *disk) : std::string();
}

// Puts a file in the root directory of partition `part` (1-5) of a disk
// from xkernel_title_disk (FatxVolume: contiguous clusters after the last
// used one).  False if it does not fit or is there already.
inline bool xkernel_disk_put_file(XkernelDisk& disk, uint32_t part, const std::string& name,
                                  const std::vector<uint8_t>& data) {
    if (!disk.data() || part < 1 || part > 5) return false;
    vfs::MemDisk md(disk.data(), disk.size());
    const HddPartition g = disk_partition(md, int(part));
    FatxVolume v;
    return g.length && v.open(md, g.start, g.length) &&
           v.add_file(FatxVolume::ROOT, name, data.size(), [&](uint8_t* dst, uint64_t off, size_t n) {
               memcpy(dst, data.data() + off, n);
               return true;
           });
}

// For an XBE booted as if from the hard disk (XERMU_XKERNEL_LAUNCH_PATH =
// \Device\Harddisk0\Partition<N>\<name>, in a partition's root): the XBE
// itself goes there, with the files XERMU_XKERNEL_HDD_FILES names
// ("name=host path;..."), so that the title finds its own file and any
// configuration next to it.  Returns false on a file that cannot be read or
// placed.
inline bool xkernel_disk_put_launch_files(XkernelDisk& disk, const std::string& xbe_host_path,
                                          std::function<void(const char*)> log = nullptr) {
    const char* launch = getenv("XERMU_XKERNEL_LAUNCH_PATH");
    static const char prefix[] = "\\Device\\Harddisk0\\Partition";
    if (!launch || strncmp(launch, prefix, sizeof prefix - 1) != 0) return true;
    const char* rest = launch + sizeof prefix - 1;
    if (rest[0] < '1' || rest[0] > '5' || rest[1] != '\\' || strchr(rest + 2, '\\')) return true;
    const uint32_t part = (uint32_t)(rest[0] - '0');
    auto put = [&](const std::string& name, const std::string& host) {
        std::vector<uint8_t> bytes = read_file_to_vec(host);
        const bool ok = !bytes.empty() && xkernel_disk_put_file(disk, part, name, bytes);
        if (log) {
            char msg[600];
            snprintf(msg, sizeof msg, "[xkernel] %s %s as Partition%u\\%s", ok ? "placed" : "cannot place",
                     host.c_str(), part, name.c_str());
            log(msg);
        }
        return ok;
    };
    bool ok = put(rest + 2, xbe_host_path);
    if (const char* files = getenv("XERMU_XKERNEL_HDD_FILES")) {
        std::string list = files;
        for (size_t at = 0; at < list.size();) {
            size_t end = list.find(';', at);
            if (end == std::string::npos) end = list.size();
            const std::string item = list.substr(at, end - at);
            const size_t eq = item.find('=');
            if (eq != std::string::npos) ok = put(item.substr(0, eq), item.substr(eq + 1)) && ok;
            at = end + 1;
        }
    }
    return ok;
}

// Load cfg.kernel_path and cfg.xbe_path and leave the CPU at KernelEntry.
inline bool boot_xkernel(XboxSystem& sys, const BootConfig& cfg,
                         std::function<void(const char*)> log = nullptr) {
    auto say = [&](const char* msg) { if (log) log(msg); else xlog::print(xlog::Level::info, "%s\n", msg); };
    char msg[320];
    sys.patch_video_modes = 0;
    // A retail console's 64 MB unless the configuration asks for more (a
    // development kit's 128 MB).
    XboxOptions options = cfg.options;
    if (!options.ram_size) options.ram_size = 64u << 20;
    // Guest kernels run with cycle time (the P6 table, not yet calibrated
    // against hardware); XERMU_CYCLE_TIME=0 turns it off.
    options.cycle_time = true;
    if (!apply_ram_size(*sys.exec, options)) {
        say("[xkernel] unsupported RAM size");
        return false;
    }
    xbe::XisoImage disc;   // open until the drive has it
    options.board = choose_board(cfg, 0, boot_xdk_build(cfg, disc), XK_KERNEL_BUILD, say);
    sys.hw = xbox_setup(*sys.exec, options);
    Executor& exec = *sys.exec;
    // PRAMIN as the hardware maps it: the kernel tells D3D where instance
    // memory is (MmClaimGpuInstanceMemory's padding from the RAM top).
    sys.hw->nv2a.pramin_reversed = true;
    sys.hw->nv2a.pramin_top = exec.ram_size;
    load_eeprom(sys, cfg, say);   // the SMBus EEPROM the kernel reads
    vfs::FilePtr served_disc;
    if (!attach_dvd_image(sys, cfg, say, &served_disc)) return false;

    pe::LoadResult krnl = pe::load_pe(exec.ram, exec.ram_size, cfg.kernel_path.c_str(), xkernel::CONTIGUOUS_VA);
    if (!krnl.ok) {
        snprintf(msg, sizeof msg, "[xkernel] cannot load the kernel image %s", cfg.kernel_path.c_str());
        say(msg);
        return false;
    }
    const uint32_t kernel_end_pa = krnl.image_base - xkernel::CONTIGUOUS_VA + krnl.image_size;

    // The XBE, if any, below the top of RAM; the boot information below it.
    std::vector<uint8_t> xbe, trainer;
    const xbe::patches::Planner planner(xbe::patches::default_patch_dir());
    if (!cfg.xbe_path.empty()) {
        xbe = read_file_to_vec(cfg.xbe_path);
        if (xbe.empty()) {
            snprintf(msg, sizeof msg, "[xkernel] cannot read %s", cfg.xbe_path.c_str());
            say(msg);
            return false;
        }
        // The enabled game patches for it (game_patch_boot.hpp); the disc's
        // own XBEs are patched in the DVD drive (attach_dvd_image).
        apply_game_patches(planner, xbe, std::filesystem::path(cfg.xbe_path).filename().string(), say, &sys.patch_video_modes);
    }
    // The trainer for the XBE the kernel starts: this one, else the disc's
    // default.xbe (as served, patched).
    const std::vector<uint8_t> launch_xbe = xbe.empty() ? disc_default_xbe(served_disc) : std::vector<uint8_t>();
    const std::vector<uint8_t>& lx = xbe.empty() ? launch_xbe : xbe;
    const uint32_t launch_entry = xbe::xbe_entry_point(lx.data(), lx.size());
    if (launch_entry) trainer = game_trainer(planner, lx, launch_entry, say);
    // The video modes the applied patches need (the disc's, from
    // attach_dvd_image, and this XBE's), now that load_eeprom has run.
    apply_patch_video_modes(sys, say);
    const uint32_t xbe_pa = (exec.ram_size - xkernel::TOP_RESERVE - (uint32_t)xbe.size()) & ~0xFFFu;
    const uint32_t info_pa = xbe_pa - 0x1000;
    // The trainer's blob (game_trainer) below it: the kernel keeps those
    // pages and starts the title there.
    const uint32_t trainer_pa = info_pa - ((uint32_t(trainer.size()) + 0xFFFu) & ~0xFFFu);
    if (xbe.size() > exec.ram_size / 2 || trainer_pa < kernel_end_pa) {
        say("[xkernel] the XBE does not fit in RAM");
        return false;
    }
    if (!xbe.empty()) memcpy(exec.ram + xbe_pa, xbe.data(), xbe.size());
    if (!trainer.empty()) memcpy(exec.ram + trainer_pa, trainer.data(), trainer.size());

    XkBootInfo info{};
    info.magic = XK_BOOT_MAGIC;
    info.version = XK_BOOT_VERSION;
    info.size = sizeof info;
    info.ram_size = exec.ram_size;
    info.xbe_pa = xbe.empty() ? 0 : xbe_pa;
    info.xbe_size = (uint32_t)xbe.size();
    info.kernel_build = options.board.kernel_build;
    info.pre_entry_pa = trainer.empty() ? 0 : trainer_pa;
    info.pre_entry_size = uint32_t(trainer.size());
    info.pre_entry_for = launch_entry;   // the title's era (choose_board); 0: its own
    // XERMU_XKERNEL_LAUNCH_PATH names the XBE elsewhere, e.g.
    // \Device\Harddisk0\Partition1\default.xbe: nxdk programs map D: to
    // the XBE's directory and some write their logs there.
    if (!xbe.empty()) {
        const char* launch = getenv("XERMU_XKERNEL_LAUNCH_PATH");
        snprintf(info.xbe_path, sizeof info.xbe_path, "%s",
                 launch && *launch ? launch : xkernel_xbe_nt_path(cfg.xbe_path).c_str());
    }
    // The EEPROM key and the certificate key, as the 2BL passes them (the
    // user's own: cert_keys.hpp says where the certificate key comes from).
    const char* key_env = getenv("XERMU_EEPROM_KEY");
    const std::string key_path = !cfg.eeprom_key_path.empty() ? cfg.eeprom_key_path : key_env ? key_env : "";
    if (!key_path.empty()) {
        uint8_t key[XboxEeprom::KEY_SIZE];
        std::string err;
        if (XboxEeprom::load_key(key_path, key, err)) {
            static_assert(sizeof info.eeprom_key == XboxEeprom::KEY_SIZE, "EEPROM key size");
            memcpy(info.eeprom_key, key, sizeof info.eeprom_key);
            info.flags |= XK_BOOT_HAVE_KEYS;
            // A console's EEPROM holds its security section encrypted with
            // that key (nxbx b6e26e8): so does the built-in one, then.
            if (!sys.eeprom.imported) XboxEeprom::encrypt_security(sys.hw->smbus.eeprom.data, key);
            memset(key, 0, sizeof key);
        }
    }
    {
        uint8_t cert[cert_keys::KEY_SIZE];
        std::string how;
        if (cert_keys::load_user_cert_key(cfg.cert_key_path, key_path, cert, how)) {
            memcpy(info.cert_key, cert, sizeof info.cert_key);
            info.flags |= XK_BOOT_HAVE_KEYS;   // (an EEPROM key not given stays zero, as without keys)
            memset(cert, 0, sizeof cert);
            snprintf(msg, sizeof msg, "[xkernel] certificate key: %s", how.c_str());
            say(msg);
        } else if (how != "no certificate key given") {
            snprintf(msg, sizeof msg, "[xkernel] certificate key not used: %s", how.c_str());
            say(msg);
        }
    }
    // The XBE signing public key, from the user's own BIOS when one is
    // given (the 2BL would hand over a kernel that has it built in); the
    // test stub key only on request (load_kernel_public_key).
    {
        bios_pubkey::Blob key;
        std::string how;
        bool stub;
        if (load_kernel_public_key(cfg, key, how, stub)) {
            memcpy(info.public_key, key.data(), sizeof info.public_key);
            info.flags |= XK_BOOT_HAVE_PUBKEY;
            snprintf(msg, sizeof msg, "[xkernel] XBE public key: %s",
                     stub ? "the test stub key (XERMU_STUB_PUBKEY), not a console key" : how.c_str());
            say(msg);
        } else if (how != "no BIOS image given") {
            snprintf(msg, sizeof msg, "[xkernel] XBE public key: %s", how.c_str());
            say(msg);
        }
    }
    // XERMU_XKERNEL_TRACE=1 asks the kernel to log the title's kernel calls
    // (the first ones of each export), =all every call.
    if (const char* t = getenv("XERMU_XKERNEL_TRACE"); t && *t && strcmp(t, "0") != 0)
        info.flags |= XK_BOOT_TRACE | (strcmp(t, "all") == 0 ? XK_BOOT_TRACE_ALL : 0u);
    memcpy(exec.ram + info_pa, &info, sizeof info);

    xkernel_setup_2bl_state(exec);
    exec.ctx.gp[GP_EAX] = XK_BOOT_MAGIC;
    exec.ctx.gp[GP_EBX] = info_pa;
    exec.ctx.eip = krnl.entry_point;
    sys.entry_eip = krnl.entry_point;
    sys.running = true;

    snprintf(msg, sizeof msg,
             "[xkernel] kernel at %08X (%u KB), entry %08X; XBE %u bytes at PA %08X; boot info at PA %08X",
             krnl.image_base, krnl.image_size >> 10, krnl.entry_point, info.xbe_size, info.xbe_pa, info_pa);
    say(msg);
    return true;
}

} // namespace systems::xbox
