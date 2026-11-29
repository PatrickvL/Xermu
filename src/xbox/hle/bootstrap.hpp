#pragma once
#include <algorithm>
// ---------------------------------------------------------------------------
// bootstrap.hpp — Xbox system bootstrap (shared between GUI and test runner).
//
// Provides XBE loading, BIOS boot, HLE kernel setup, and KPCR initialisation.
// Used by both the interactive emulator (main.cpp) and the headless test
// runner (test_runner.cpp).
// ---------------------------------------------------------------------------

#include "cpu/executor.hpp"
#include "cpu/log.hpp"
#include "xbox/xbox.hpp"
#include "xbox/pe_loader.hpp"
#include "xbox/hle/hle_kernel.hpp"
#include "xbox/eeprom.hpp"
#include "xbox/hle/kernel_image.hpp"
#include "xbox/nboxkrnl_boot.hpp"
#include "xbox/nboxkrnl_host.hpp"
#include "xbox/nboxkrnl_io.hpp"
#include "xbox/nboxkrnl_paths.hpp"
#include "xbox/nboxkrnl_keys.hpp"
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <set>
#include <memory>
#include <string>
#include <functional>
#include <filesystem>

namespace xbox {

using xbe::gptr;   // guest memory access (hle_kernel.hpp)
using xbe::pptr;

// ---------------------------------------------------------------------------
// BootConfig — describes what to boot and how.
// ---------------------------------------------------------------------------
struct BootConfig {
    std::string xbe_path;          // XBE file to load (HLE or LLE-kernel mode)
    std::string bios_path;         // BIOS image for LLE boot
    std::string mcpx_path;         // optional MCPX ROM for LLE boot
    std::string xiso_path;         // XISO image to mount as D:
    std::string kernel_path;       // xboxkrnl.exe for LLE-kernel mode
    std::string nboxkrnl_path;     // nboxkrnl.exe for nboxkrnl mode
    std::string rc4_key_path;      // 16-byte RC4 key file for 2BL decryption
    std::string inner_key_path;    // 16-byte inner RC4 key (restores NOP-filled key)
    std::string dump_kernel_path;  // output path for dumped kernel image
    std::string hdd_dir;           // HLE hard disk directory ("" = HleFs::default_hdd_dir())
    // The user's own console EEPROM (256-byte eeprom.bin) and, to decrypt
    // its security section (HDD key, game region), their BIOS's EEPROM key
    // (16 bytes, or a 32-byte nboxkrnl key file).  Empty: XERMU_EEPROM /
    // XERMU_EEPROM_KEY, else no EEPROM (built-in defaults).
    std::string eeprom_path;
    std::string eeprom_key_path;
    XboxOptions options;           // machine options (RAM size, device threads)
    // Title updates (title_updates.hpp); XERMU_TITLE_UPDATES makes the default.
    xbe::TitleUpdatePolicy title_updates = xbe::title_update_policy_from_env();
    // A relaunch (HalReturnToFirmware with a launch path, HLE): the image's
    // Xbox object name, the D: directory when it is not the XBE's own (an
    // image on the hard disk), and the LaunchDataPage to hand it.
    std::string image_nt_path;
    std::string media_dir;
    std::vector<uint8_t> launch_data_page;

    bool is_nboxkrnl()   const { return !xbe_path.empty() && !nboxkrnl_path.empty(); }
    bool is_hle()        const { return !xbe_path.empty() && kernel_path.empty() && nboxkrnl_path.empty(); }
    bool is_lle()        const { return !bios_path.empty(); }
    bool is_lle_kernel() const { return !xbe_path.empty() && !kernel_path.empty(); }
};

// ---------------------------------------------------------------------------
// probe_file — returns true if a file exists and can be opened for reading.
// ---------------------------------------------------------------------------
inline bool probe_file(const char* path) {
    FILE* f = fopen(path, "rb");
    if (f) { fclose(f); return true; }
    return false;
}

// ---------------------------------------------------------------------------
// probe_path — returns the first existing file from a list of candidates.
// ---------------------------------------------------------------------------
inline std::string probe_path(const std::string& base,
                              const char* const* candidates, int count) {
    for (int i = 0; i < count; ++i) {
        std::string full = base + "/" + candidates[i];
        if (probe_file(full.c_str())) return full;
    }
    return {};
}

// ---------------------------------------------------------------------------
// scan_boot_files — populate a BootConfig with auto-detected paths.
// Looks for nboxkrnl.exe, xboxkrnl.exe, BIOS, MCPX, dashboard XBE, and keys.
// data_root is the path to the data/ directory.
// ---------------------------------------------------------------------------
inline void scan_boot_files(BootConfig& cfg, const std::string& data_root) {
    // nboxkrnl.exe — nboxkrnl replacement kernel
    {
        static const char* paths[] = {
            "nboxkrnl.exe",
            "nboxkrnl/nboxkrnl.exe",
        };
        cfg.nboxkrnl_path = probe_path(data_root, paths, 2);
    }
    // xboxkrnl.exe — extracted original kernel PE
    {
        static const char* paths[] = {
            "xboxkrnl.exe",
            "xboxkrnl_5838.exe",
            "xboxkrnl_5960.exe",
            "xboxkrnl_4627.exe",
        };
        cfg.kernel_path = probe_path(data_root, paths, 4);
    }
    // Dashboard XBE
    {
        static const char* paths[] = {
            "xbox dash orig_5960/xboxdash.xbe",
            "xboxdash.xbe",
            "dashboard/xboxdash.xbe",
        };
        cfg.xbe_path = probe_path(data_root, paths, 3);
    }
    // BIOS ROM images
    {
        static const char* paths[] = {
            "bios.bin",
            "xbox5838.bin",
            "xbox5960.bin",
            "xbox4627.bin",
            "xbox4034.bin",
            "complex_4627.bin",
            "complex_5838.bin",
            "xboxrom.bin",
        };
        cfg.bios_path = probe_path(data_root, paths, 8);
    }
    // MCPX boot ROM
    {
        static const char* paths[] = {
            "mcpx_1.0.bin",
            "mcpx_1.1.bin",
            "mcpx.bin",
        };
        cfg.mcpx_path = probe_path(data_root, paths, 3);
    }
    // RC4 key file
    {
        static const char* paths[] = {
            "rc4_key.bin",
            "mcpx_key.bin",
        };
        cfg.rc4_key_path = probe_path(data_root, paths, 2);
    }
}

// ---------------------------------------------------------------------------
// BootMode — result of auto_boot indicating which mode was used.
// ---------------------------------------------------------------------------
enum class BootMode { None, Nboxkrnl, Lle, LleKernel, Hle };

// ---------------------------------------------------------------------------
// XboxSystem — owns the executor, hardware, and HLE heap.
// ---------------------------------------------------------------------------

// Saved CPU context for cooperative thread scheduling.
struct ThreadSlot {
    uint32_t gp[8]   = {};    // EAX..EDI
    uint32_t eip     = 0;
    uint32_t eflags  = 0x202;
    uint32_t fs_base = 0;
    uint32_t handle  = 0;     // kernel thread handle (0 = main thread)
    bool     alive   = true;  // false = finished, can be removed
    // x87/SSE state (FXSAVE image): FNINIT-like for a new thread.
    alignas(16) uint8_t fpu[512] = {};
    ThreadSlot() {
        uint16_t fcw = 0x037F;
        uint32_t mxcsr = 0x1F80;
        memcpy(fpu + 0, &fcw, 2);
        memcpy(fpu + 24, &mxcsr, 4);
    }
};

struct XboxSystem {
    std::unique_ptr<Executor> exec;
    XboxHardware*             hw       = nullptr;
    xbe::XbeHeap              hle_heap;
    xbe::XbeInfo              xbe_info {};
    XboxEeprom                eeprom;       // imported, or not (HLE defaults)
    bool                      running  = false;
    bool                      started  = false;   // true after first run_step
    uint32_t                  entry_eip = 0;

    // Cooperative round-robin thread slots.
    std::vector<ThreadSlot>   threads;
    int                       current_thread = -1; // index, or -1 = no threads
    // Consecutive run_step calls that ended in a wait still to be retried,
    // with no object signaled in between (see the deadlock breaker).
    int                       wait_streak = 0;
    std::set<uint32_t>        waiting;     // FS bases of threads retrying a wait

    XboxSystem() : exec(std::make_unique<Executor>()) {}

    ~XboxSystem() { shutdown(); }

    // Non-copyable, movable
    XboxSystem(const XboxSystem&) = delete;
    XboxSystem& operator=(const XboxSystem&) = delete;
    XboxSystem(XboxSystem&&) = default;
    XboxSystem& operator=(XboxSystem&&) = default;

    void shutdown() {
        if (hw) hw->stop_device_threads();   // they use guest RAM
        if (exec) exec->destroy();
        delete hw;
        hw = nullptr;
        running = false;
    }

    // Save current CPU context into the thread slot at `idx`.
    void save_thread(int idx) {
        if (idx < 0 || idx >= (int)threads.size()) return;
        auto& t = threads[idx];
        memcpy(t.gp, exec->ctx.gp, sizeof(t.gp));
        t.eip     = exec->ctx.eip;
        t.eflags  = exec->ctx.eflags;
        t.fs_base = exec->ctx.fs_base;
        exec->save_fpu_state(t.fpu);
    }

    // Restore CPU context from the thread slot at `idx`.
    void restore_thread(int idx) {
        if (idx < 0 || idx >= (int)threads.size()) return;
        auto& t = threads[idx];
        memcpy(exec->ctx.gp, t.gp, sizeof(t.gp));
        exec->ctx.eip     = t.eip;
        exec->ctx.eflags  = t.eflags;
        exec->ctx.fs_base = t.fs_base;
        exec->load_fpu_state(t.fpu);
    }

    // Find the next alive thread after `from` (wraps around).
    // Returns -1 if none alive.
    bool runnable(int idx) const {
        const ThreadSlot& t = threads[idx];
        if (!t.alive) return false;
        auto it = hle_heap.thread_suspend.find(t.handle);
        return t.handle == 0 || it == hle_heap.thread_suspend.end() || it->second == 0;
    }
    // Next runnable thread after `from` (wrapping, may return `from`).
    int next_alive_thread(int from) const {
        int n = (int)threads.size();
        if (n == 0) return -1;
        for (int i = 1; i <= n; i++) {
            int idx = (from + i) % n;
            if (runnable(idx)) return idx;
        }
        return -1;
    }
};

// ---------------------------------------------------------------------------
// read_file_to_vec — load a host file into a byte vector.
// ---------------------------------------------------------------------------
inline std::vector<uint8_t> read_file_to_vec(const std::string& path) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return {};
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return {}; }
    std::vector<uint8_t> buf(sz);
    if (fread(buf.data(), 1, sz, f) != (size_t)sz) { fclose(f); return {}; }
    fclose(f);
    return buf;
}

// ---------------------------------------------------------------------------
// setup_kpcr — initialise a minimal KPCR + KTHREAD at the given FS base.
// ---------------------------------------------------------------------------
inline void setup_kpcr(Executor& exec, uint32_t fs_base, uint32_t stack_top) {
    uint32_t kthread_base = fs_base + 0x1000;
    memset(gptr(exec, fs_base), 0, 0x2000);

    // KPCR.NtTib.ExceptionList = -1
    uint32_t neg1 = 0xFFFFFFFF;
    memcpy(gptr(exec, fs_base) + 0x00, &neg1, 4);
    // KPCR.NtTib.StackBase
    memcpy(gptr(exec, fs_base) + 0x04, &stack_top, 4);
    // KPCR.NtTib.StackLimit
    uint32_t stack_limit = stack_top - 0x10000;
    memcpy(gptr(exec, fs_base) + 0x08, &stack_limit, 4);
    // KPCR.NtTib.Self = fs_base
    memcpy(gptr(exec, fs_base) + 0x18, &fs_base, 4);
    // KPCR.SelfPcr = fs_base
    memcpy(gptr(exec, fs_base) + 0x1C, &fs_base, 4);
    // KPCR.Prcb (offset 0x20) — points into KPCR
    uint32_t prcb = fs_base + 0x28;
    memcpy(gptr(exec, fs_base) + 0x20, &prcb, 4);
    // KPCR.CurrentThread (offset 0x28)
    memcpy(gptr(exec, fs_base) + 0x28, &kthread_base, 4);

    // KTHREAD.TlsData (offset 0x28)
    uint32_t tls_data = kthread_base + 0x200;
    memcpy(gptr(exec, kthread_base) + 0x28, &tls_data, 4);
    memset(gptr(exec, kthread_base) + 0x200, 0, 0x100);
}

// ---------------------------------------------------------------------------
// TLS data size the kernel reserves for the title's threads (as the real
// kernel computes it for the main thread from the XBE TLS directory).
// ---------------------------------------------------------------------------
inline uint32_t xbe_tls_data_size(Executor& exec, uint32_t tls_dir) {
    if (tls_dir == 0 || tls_dir + sizeof(xbe::TlsDirectory) > exec.ram_size) return 0;
    xbe::TlsDirectory tls;
    memcpy(&tls, xbe::gptr(exec, tls_dir), sizeof(tls));
    uint32_t raw = tls.raw_data_end > tls.raw_data_start ? tls.raw_data_end - tls.raw_data_start : 0;
    return ((raw + tls.size_of_zero_fill + 15) & ~15u) + 4;
}

// ---------------------------------------------------------------------------
// init_thread — KPCR + KTHREAD (at fs_base, 8 KB) and the TLS block of a
// thread whose stack ends at stack_top.  Returns the initial ESP.
//
// Layout below stack_top, as the Xbox kernel builds it: the FX save area
// (0x210 bytes), then TlsData.  KPCR.NtTib.StackBase points just above
// TlsData: compiled TLS accesses read [StackBase + _tls_index * 4] with a
// negative index (set by XAPI) to reach TlsData[0], which points at the
// thread's copy of the TLS template (TlsData + 4).
// ---------------------------------------------------------------------------
inline uint32_t init_thread(Executor& exec, uint32_t fs_base, uint32_t stack_top,
                            uint32_t stack_size, uint32_t tls_size, uint32_t tls_dir) {
    constexpr uint32_t FX_SAVE_AREA = 0x210;
    uint32_t tib_stack_base = stack_top - FX_SAVE_AREA;
    tls_size = (tls_size + 3) & ~3u;
    uint32_t tls_data = tib_stack_base - tls_size;
    setup_kpcr(exec, fs_base, tib_stack_base);
    memset(gptr(exec, tls_data), 0, stack_top - tls_data);

    uint32_t kthread = fs_base + 0x1000;
    uint32_t stack_limit = stack_top - stack_size;
    memcpy(gptr(exec, fs_base) + 0x08, &stack_limit, 4);   // NtTib.StackLimit
    memcpy(gptr(exec, kthread) + 0x1C, &stack_top, 4);     // KTHREAD.StackBase
    memcpy(gptr(exec, kthread) + 0x20, &stack_limit, 4);   // KTHREAD.StackLimit
    uint32_t tls_ptr = tls_size ? tls_data : 0;
    memcpy(gptr(exec, kthread) + 0x28, &tls_ptr, 4);       // KTHREAD.TlsData
    if (tls_size >= 4) {
        uint32_t data = tls_data + 4;
        memcpy(gptr(exec, tls_data), &data, 4);            // TlsData[0] → the copy
        xbe::TlsDirectory tls {};
        if (tls_dir && tls_dir + sizeof(tls) <= exec.ram_size)
            memcpy(&tls, gptr(exec, tls_dir), sizeof(tls));
        uint32_t raw = tls.raw_data_end > tls.raw_data_start ? tls.raw_data_end - tls.raw_data_start : 0;
        raw = std::min(raw, tls_size - 4);
        if (raw && tls.raw_data_start + raw <= exec.ram_size)
            memmove(gptr(exec, data), gptr(exec, tls.raw_data_start), raw);
    }
    return tls_data;
}

// ---------------------------------------------------------------------------
// setup_hle_fs — devices and base drive letters for the HLE file system.
// True when the image is the dashboard.
// ---------------------------------------------------------------------------
inline bool setup_hle_fs(XboxSystem& sys, const BootConfig& cfg, const std::string& xbe_dir) {
    std::string media_dir = !cfg.media_dir.empty() ? cfg.media_dir : xbe_dir;
    if (!cfg.xiso_path.empty()) {
        size_t sep = cfg.xiso_path.find_last_of("/\\");
        media_dir = (sep != std::string::npos) ? cfg.xiso_path.substr(0, sep) : ".";
    }
    std::string hdd = cfg.hdd_dir.empty() ? xbe::HleFs::default_hdd_dir() : cfg.hdd_dir;
    auto& fs = sys.hle_heap.fs;
    fs.configure(media_dir, hdd);
    fs.set_title_update_policy(cfg.title_updates);
    fs.create_link("\\??\\D:", "\\Device\\CdRom0");
    fs.create_link("\\??\\CdRom0:", "\\Device\\CdRom0");
    fs.create_link("CDROM0:", "\\Device\\CdRom0");
    fs.create_link("\\??\\E:", "\\Device\\Harddisk0\\Partition1");
    // The dashboard runs from C: and finds xodash/ on Y:; titles see the
    // system and cache partitions there.
    std::error_code ec;
    bool dashboard = std::filesystem::exists(xbe_dir + "/xboxdashdata.185ead00", ec) ||
                     cfg.xbe_path.find("xboxdash.xbe") != std::string::npos;
    fs.create_link("\\??\\C:", dashboard ? "\\Device\\CdRom0" : "\\Device\\Harddisk0\\Partition2");
    fs.create_link("\\??\\Y:", std::filesystem::exists(xbe_dir + "/xodash", ec)
                                     ? "\\Device\\CdRom0" : "\\Device\\Harddisk0\\Partition4");
    xlog::print(xlog::Level::info, "[boot] HLE file system: D: = %s, hard disk = %s, title updates: %s\n",
                media_dir.c_str(), hdd.c_str(), xbe::title_update_policy_name(cfg.title_updates));
    return dashboard;
}

// ---------------------------------------------------------------------------
// boot_hle — load an XBE and set up HLE stubs.
// Returns false on error; fills sys.entry_eip on success.
// ---------------------------------------------------------------------------
// The user's EEPROM, if configured: its values back ExQueryNonVolatileSetting,
// the SMBus EEPROM and, when its security section decrypts, XboxHDKey.
template <typename Say>
inline void load_eeprom(XboxSystem& sys, const BootConfig& cfg, Say&& say) {
    auto env = [](const char* name) { const char* e = getenv(name); return std::string(e ? e : ""); };
    std::string path = cfg.eeprom_path.empty() ? env("XERMU_EEPROM") : cfg.eeprom_path;
    std::string key_path = cfg.eeprom_key_path.empty() ? env("XERMU_EEPROM_KEY") : cfg.eeprom_key_path;
    sys.eeprom = XboxEeprom{};
    if (path.empty()) return;
    std::string err;
    char msg[512];
    if (!sys.eeprom.load(path, err)) {
        snprintf(msg, sizeof msg, "[boot] EEPROM not imported: %s", err.c_str());
        say(msg);
        return;
    }
    const char* security = "not decrypted (no EEPROM key)";
    if (!key_path.empty()) {
        uint8_t key[XboxEeprom::KEY_SIZE];
        if (!XboxEeprom::load_key(key_path, key, err)) security = "not decrypted (key file unreadable)";
        else if (!sys.eeprom.decrypt_security(key)) security = "not decrypted (the key does not match)";
        else security = "decrypted (HDD key, game region)";
        memset(key, 0, sizeof key);
    }
    snprintf(msg, sizeof msg, "[boot] EEPROM imported from %s: factory checksum %s, user checksum %s, security section %s",
             path.c_str(), sys.eeprom.factory_checksum_ok() ? "ok" : "BAD",
             sys.eeprom.user_checksum_ok() ? "ok" : "BAD", security);
    say(msg);
    memcpy(sys.hw->smbus.eeprom, sys.eeprom.raw, XboxEeprom::SIZE);
    if (sys.eeprom.security_valid)
        memcpy(xbe::pptr(*sys.exec, xbe::KDATA_XboxHDKey()), sys.eeprom.hdd_key, 16);
    sys.hle_heap.eeprom = &sys.eeprom;
}

inline bool boot_hle(XboxSystem& sys, const BootConfig& cfg,
                     std::function<void(const char*)> log = nullptr)
{
    if (!apply_ram_size(*sys.exec, cfg.options)) {
        xlog::print(xlog::Level::error, "[boot] unsupported RAM size %u MB\n", cfg.options.ram_size >> 20);
        return false;
    }
    auto say = [&](const char* msg) { if (log) log(msg); else xlog::print(xlog::Level::info, "%s\n", msg); };

    // HLE runs unpaged but titles use the contiguous (0x80000000) and
    // write-combined (0xF0000000) views of RAM directly (e.g. D3D's push
    // buffer setup).
    sys.exec->unpaged_aliases = true;
    // The kernel range shows the HLE kernel image (kernel_image.hpp), kept
    // at the top of RAM.
    const uint32_t kimage_pa = xbe::kernel_image_pa(sys.exec->ram_size);
    if (!sys.exec->set_unpaged_overlay(xbe::KIMAGE_VA, xbe::KIMAGE_SIZE, kimage_pa)) {
        say("[boot] cannot map the HLE kernel image");
        return false;
    }

    // Load XBE file.
    auto xbe_data = read_file_to_vec(cfg.xbe_path);
    if (xbe_data.empty()) {
        say("[boot] Failed to read XBE file");
        return false;
    }

    // The kernel pages the XBE image: its virtual addresses (from 0x10000)
    // are not its physical pages, and titles claim that physical memory
    // with MmAllocateContiguousMemoryEx (Halo: [0x61000, 0x19A6000)).  Here
    // the image's pages are RAM just below the kernel image, reached
    // through an identity remap of its virtual range; the physical RAM under
    // that range is free.
    uint32_t image_lo = 0, image_size = 0, image_ram = 0;
    if (xbe_data.size() >= 0x110 && memcmp(xbe_data.data(), "XBEH", 4) == 0) {
        uint32_t base = 0, size_of_image = 0;
        memcpy(&base, xbe_data.data() + 0x104, 4);
        memcpy(&size_of_image, xbe_data.data() + 0x10C, 4);
        image_lo = base & ~0xFFFFu;
        const uint64_t hi = (uint64_t(base) + size_of_image + 0xFFFFu) & ~0xFFFFull;
        if (image_lo && hi > image_lo && hi <= kimage_pa) image_size = uint32_t(hi - image_lo);
    }
    if (image_size) {
        image_ram = (kimage_pa - image_size) & ~0xFFFFu;
        if (image_ram < image_lo + image_size ||
            !sys.exec->set_identity_remap(image_lo, image_size, image_ram)) {
            say("[boot] cannot remap the XBE image");
            return false;
        }
    }
    sys.hw = xbox_setup(*sys.exec, cfg.options);

    // Copy raw file into RAM at the load PA for load_xbe to parse.
    uint32_t load_pa = 0x1000;
    sys.exec->load_guest(load_pa, xbe_data.data(), xbe_data.size());

    // Parse XBE headers and map sections.
    sys.xbe_info = xbe::load_xbe(sys.exec->phys, sys.exec->ram_size, xbe_data.data(), xbe_data.size(), kimage_pa);
    if (image_size) {
        // The loader wrote the image at its virtual addresses as physical
        // ones: move it to its pages, leaving that physical RAM free.
        memcpy(sys.exec->phys + image_ram, sys.exec->phys + image_lo, image_size);
        memset(sys.exec->phys + image_lo, 0, image_size);
    }
    sys.hw->ke_tick_addr = xbe::KDATA_KeTickCount();  // in the kernel image
    sys.hw->ke_interrupt_time_addr = xbe::KDATA_KeInterruptTime();
    sys.hw->ke_system_time_addr    = xbe::KDATA_KeSystemTime();
    sys.hw->ke_boot_system_time    = xbe::XBOX_BOOT_SYSTEM_TIME;
    if (!sys.xbe_info.valid) {
        say("[boot] XBE parsing failed");
        return false;
    }
    xbe::write_kernel_image(sys.exec->phys);

    char msg[256];
    snprintf(msg, sizeof(msg), "[boot] XBE entry=0x%08X sections=%u",
             sys.xbe_info.entry_point, sys.xbe_info.num_sections);
    say(msg);

    // Memory: the allocator hands out all RAM between the XBE image (its
    // virtual range; its physical pages are free memory, see above) and
    // the system's (image pages, HLE kernel image) top-down, as the
    // kernel's allocators do, so low physical memory stays free for the
    // fixed regions titles claim.  The main thread's stack (the size the
    // XBE asks for, in 64 KB units, 1 MB at most, like the kernel's) and its
    // KPCR come from it too.
    const uint32_t image_end =
        (sys.xbe_info.base_address + sys.xbe_info.image_size + 0xFFFFu) & ~0xFFFFu;
    constexpr uint32_t MAIN_STACK_GRANULE = 0x1'0000u;   // 64 KB units
    constexpr uint32_t MAIN_STACK_MIN     = 0x1'0000u;   // 64 KB
    constexpr uint32_t MAIN_STACK_MAX     = 0x10'0000u;  // 1 MB
    const uint32_t STACK_RESERVE = std::clamp<uint32_t>(
        (sys.xbe_info.stack_size + MAIN_STACK_GRANULE - 1) & ~(MAIN_STACK_GRANULE - 1),
        MAIN_STACK_MIN, MAIN_STACK_MAX);
    sys.hle_heap.reset(image_size ? image_lo : image_end);
    sys.hle_heap.set_ram(sys.exec->ram_size, sys.xbe_info.init_flags);
    if (image_size) {
        sys.hle_heap.image_pa_lo = image_lo;
        sys.hle_heap.image_pa_hi = image_lo + image_size;
    }
    sys.hle_heap.reserve_top(image_size ? image_ram : kimage_pa);
    const uint32_t STACK_BASE = sys.hle_heap.alloc(STACK_RESERVE, 0x10000);
    const uint32_t FS_BASE    = sys.hle_heap.alloc(0x2000, 0x1000);
    if (!STACK_BASE || !FS_BASE) {
        say("[boot] no memory for the main thread");
        return false;
    }
    const uint32_t STACK_TOP = STACK_BASE + STACK_RESERVE;
    constexpr uint32_t SENTINEL  = 0xFFFF'FFFFu;
    sys.exec->ctx.eflags = 0x0000'0202;

    sys.exec->ctx.fs_base = FS_BASE;
    sys.exec->ctx.gs_base = 0;
    {
        uint32_t tls_size = xbe_tls_data_size(*sys.exec, sys.xbe_info.tls_addr);
        uint32_t esp = init_thread(*sys.exec, FS_BASE, STACK_TOP, STACK_RESERVE, tls_size,
                                   sys.xbe_info.tls_addr) - 4;
        memcpy(gptr(*sys.exec, esp), &SENTINEL, 4);   // entry point's return address
        sys.exec->ctx.gp[GP_ESP] = esp;
    }

    // Write HLE stubs and install handler.
    xbe::write_hle_stubs(sys.exec->phys);
    sys.hle_heap.set_xbe_path(cfg.xbe_path);
    // DSP DMA warning (apu.hpp): the image's physical pages.
    sys.hw->apu.image_lo = image_size ? image_ram : sys.xbe_info.base_address;
    sys.hw->apu.image_hi = image_size ? image_ram + image_size : image_end;
    const std::string& xbe_dir = sys.hle_heap.xbe_directory;

    // ---- Xbox devices and drive letters ----
    // D: is the title media (the XBE's directory, or an XISO's), the
    // hard disk partitions live under cfg.hdd_dir.  XAPI links T:, U: and
    // Z: itself (IoCreateSymbolicLink) when the title starts.
    const bool dashboard = setup_hle_fs(sys, cfg, xbe_dir);
    // XeImageFileName, as the kernel sets it (the dashboard keeps its own).
    if (!dashboard) {
        std::string image = cfg.image_nt_path;
        if (image.empty() && cfg.xiso_path.empty())
            image = "\\Device\\CdRom0\\" + std::filesystem::path(cfg.xbe_path).filename().string();
        if (!image.empty()) xbe::set_image_file_name(*sys.exec, image);
    }

    sys.exec->hle_handler = xbe::default_hle_handler;
    sys.exec->hle_user    = &sys.hle_heap;
    sys.hle_heap.nv2a_ptr = &sys.hw->nv2a;  // for PRAMIN mapping in MmClaimGpuInstanceMemory
    sys.hle_heap.nvnet = &sys.hw->nvnet;    // PhyInitialize / PhyGetLinkState
    load_eeprom(sys, cfg, say);
    sys.hle_heap.device_clock = &sys.hw->device_time;   // kernel time (KeQuery*)
    // After a relaunch: the launch data page the last image wrote (the
    // kernel keeps it across the quick reboot), in contiguous memory.
    if (cfg.launch_data_page.size() == xbe::LAUNCH_DATA_PAGE_SIZE) {
        const uint32_t page = sys.hle_heap.alloc(xbe::LAUNCH_DATA_PAGE_SIZE, 0x1000, true,
                                                 0xFFFFFFFFu, 0, true);
        if (page) {
            memcpy(xbe::pptr(*sys.exec, page), cfg.launch_data_page.data(), xbe::LAUNCH_DATA_PAGE_SIZE);
            const uint32_t va = sys.hle_heap.contiguous_va(page, xbe::LAUNCH_DATA_PAGE_SIZE);
            memcpy(xbe::pptr(*sys.exec, xbe::KDATA_LaunchDataPage()), &va, 4);
        }
    }
    xbe::watch_kernel_image(*sys.exec);     // report kernel patches

    snprintf(msg, sizeof(msg), "[boot] HLE kernel image: 0x%08X-0x%08X at RAM 0x%08X (stubs 0x%08X, data 0x%08X)",
             xbe::KIMAGE_VA, xbe::KIMAGE_VA + xbe::KIMAGE_USED - 1, kimage_pa,
             xbe::hle_stub_addr(0), xbe::hle_guest_addr(xbe::KDATA_BASE));
    say(msg);

    sys.entry_eip = sys.xbe_info.entry_point;
    sys.running = true;
    return true;
}

// ---------------------------------------------------------------------------
// RC4 stream cipher — used by the MCPX ROM to decrypt the 2BL.
// ---------------------------------------------------------------------------
inline void rc4_crypt(const uint8_t* key, size_t key_len,
                      uint8_t* data, size_t data_len)
{
    uint8_t S[256];
    for (int i = 0; i < 256; i++) S[i] = (uint8_t)i;
    int j = 0;
    for (int i = 0; i < 256; i++) {
        j = (j + S[i] + key[i % key_len]) & 0xFF;
        uint8_t tmp = S[i]; S[i] = S[j]; S[j] = tmp;
    }
    int si = 0; j = 0;
    for (size_t n = 0; n < data_len; n++) {
        si = (si + 1) & 0xFF;
        j  = (j + S[si]) & 0xFF;
        uint8_t tmp = S[si]; S[si] = S[j]; S[j] = tmp;
        data[n] ^= S[(S[si] + S[j]) & 0xFF];
    }
}

// 2BL constants
static constexpr uint32_t BL2_LOAD_ADDR = 0x00090000u;  // RAM address where MCPX 1.0 loads 2BL
static constexpr uint32_t BL2_SIZE      = 0x6000u;       // MCPX 1.0 decrypts 24 KB
static constexpr uint32_t MCPX_KEY_OFF  = 0x1A5u;        // RC4 key offset in MCPX 1.0 ROM
static constexpr uint32_t MCPX_KEY_LEN  = 16u;           // RC4 key length

// ---------------------------------------------------------------------------
// find_2bl_code_entry — scan flash for the 2BL executable code entry point.
// In a pre-decrypted BIOS, the code section is in a lower-entropy region
// of the flash (typically near offset 0x3D400 for 256KB images).
// The entry is identified by a JMP near (E9) instruction at the start of the
// code section, surrounded by 24KB of data with internal CALL references.
// Returns the flash offset of the entry, or 0 on failure.
// ---------------------------------------------------------------------------
inline uint32_t find_2bl_code_entry(const uint8_t* flash, uint32_t flash_size)
{
    // Scan for E9 xx xx xx xx (JMP near rel32) followed by data/padding,
    // in the region where entropy drops (typically 0x30000-0x3FE00 for 256KB).
    // We look for the JMP and verify there are CALL near instructions nearby.
    uint32_t scan_start = flash_size > 0x40000 ? flash_size - 0x10000 : flash_size / 2;
    uint32_t scan_end   = flash_size - 0x200; // leave room for MCPX overlay

    for (uint32_t off = scan_start; off < scan_end; off += 0x10) {
        if (flash[off] != 0xE9) continue;

        // Decode JMP target — must land within reasonable range
        int32_t rel;
        memcpy(&rel, flash + off + 1, 4);
        uint32_t target = off + 5 + (uint32_t)rel;
        if (target <= off || target >= scan_end) continue;

        // Verify: count CALL near (E8) with in-range targets in the next 8KB
        uint32_t check_end = off + 0x2000;
        if (check_end > flash_size) check_end = flash_size;
        int call_count = 0;
        for (uint32_t ci = off; ci + 5 < check_end; ci++) {
            if (flash[ci] != 0xE8) continue;
            int32_t crel;
            memcpy(&crel, flash + ci + 1, 4);
            uint32_t ctarget = ci + 5 + (uint32_t)crel;
            if (ctarget >= off && ctarget < check_end)
                call_count++;
        }
        if (call_count >= 5) // real code has many internal calls
            return off;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// is_bios_pre_decrypted — check if the BIOS 2BL region appears to already
// be decrypted (e.g., copyright string visible in first 24KB).
// ---------------------------------------------------------------------------
inline bool is_bios_pre_decrypted(const uint8_t* flash, uint32_t flash_size)
{
    // Check first 24KB for "Microsoft" copyright string (visible in plaintext)
    uint32_t check_len = BL2_SIZE < flash_size ? BL2_SIZE : flash_size;
    const char* sig = "Microsoft";
    size_t sig_len = 9;
    for (uint32_t i = 0; i + sig_len <= check_len; i++) {
        if (memcmp(flash + i, sig, sig_len) == 0)
            return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// scan_and_dump_kernel — scan guest RAM for a valid PE image and write it to
// a file.  Returns the PA of the first kernel-sized PE found, or 0.
// ---------------------------------------------------------------------------
inline uint32_t scan_and_dump_kernel(const uint8_t* ram, uint32_t ram_size,
                                     const std::string& dump_path,
                                     std::function<void(const char*)> log = nullptr)
{
    auto say = [&](const char* msg) { if (log) log(msg); else xlog::print(xlog::Level::info, "%s\n", msg); };
    uint32_t found_pa = 0;

    for (uint32_t pa = 0; pa + 0x200 < ram_size; pa += 0x1000) {
        if (ram[pa] != 'M' || ram[pa + 1] != 'Z') continue;

        uint32_t e_lfanew;
        memcpy(&e_lfanew, ram + pa + 0x3C, 4);
        if (e_lfanew == 0 || e_lfanew >= 0x1000 || pa + e_lfanew + 0x100 >= ram_size)
            continue;

        uint32_t pe_sig;
        memcpy(&pe_sig, ram + pa + e_lfanew, 4);
        if (pe_sig != 0x00004550u) continue; // 'PE\0\0'

        uint16_t machine, num_sec;
        memcpy(&machine,  ram + pa + e_lfanew + 4, 2);
        memcpy(&num_sec,  ram + pa + e_lfanew + 6, 2);

        uint32_t opt = pa + e_lfanew + 24;
        uint32_t img_base, img_size, entry_rva;
        memcpy(&entry_rva, ram + opt + 16, 4);
        memcpy(&img_base,  ram + opt + 28, 4);
        memcpy(&img_size,  ram + opt + 56, 4);

        // Filter: must be i386, reasonable size for xboxkrnl.exe
        if (machine != 0x014C) continue;
        if (img_size < 0x10000 || img_size > 0x400000) continue;

        char msg[256];
        snprintf(msg, sizeof(msg),
                 "[kernel] PE at PA=0x%08X: base=0x%08X size=0x%X entry=0x%X sections=%u",
                 pa, img_base, img_size, entry_rva, num_sec);
        say(msg);

        if (found_pa == 0) found_pa = pa;

        // Dump to file if requested
        if (!dump_path.empty()) {
            uint32_t dump_sz = img_size;
            if (pa + dump_sz > ram_size) dump_sz = ram_size - pa;

            FILE* df = fopen(dump_path.c_str(), "wb");
            if (df) {
                fwrite(ram + pa, 1, dump_sz, df);
                fclose(df);
                snprintf(msg, sizeof(msg),
                         "[kernel] Dumped %u bytes to %s", dump_sz, dump_path.c_str());
                say(msg);
            } else {
                snprintf(msg, sizeof(msg),
                         "[kernel] Failed to write %s", dump_path.c_str());
                say(msg);
            }
            break; // dump only the first match
        }
    }
    return found_pa;
}

// ---------------------------------------------------------------------------
// boot_lle — load BIOS (+ optional MCPX) and enter via reset vector.
// Returns false on error; fills sys.entry_eip on success.
// ---------------------------------------------------------------------------
inline bool boot_lle(XboxSystem& sys, const BootConfig& cfg,
                     std::function<void(const char*)> log = nullptr)
{
    if (!apply_ram_size(*sys.exec, cfg.options)) {
        xlog::print(xlog::Level::error, "[boot] unsupported RAM size %u MB\n", cfg.options.ram_size >> 20);
        return false;
    }
    auto say = [&](const char* msg) { if (log) log(msg); else xlog::print(xlog::Level::info, "%s\n", msg); };

    sys.hw = xbox_setup(*sys.exec, cfg.options);

    if (!sys.hw->flash.load_bios(cfg.bios_path.c_str())) {
        say("[boot] Failed to load BIOS image");
        return false;
    }
    say("[boot] BIOS loaded into flash");

    // --- Restore inner RC4 key if provided ---
    // Pre-decrypted BIOS dumps often have the inner key at flash offset
    // 0x3FF9C NOP-filled (0x90) to prevent key redistribution.  If the
    // correct 16-byte inner key is supplied, write it into the flash to
    // restore the 2BL's kernel verification + decryption chain.
    bool inner_key_restored = false;
    if (!cfg.inner_key_path.empty()) {
        auto ik = read_file_to_vec(cfg.inner_key_path);
        if (ik.size() == 16) {
            constexpr uint32_t INNER_KEY_OFF = 0x3FF9C;
            memcpy(sys.hw->flash.data + INNER_KEY_OFF, ik.data(), 16);
            // Mirror into all 4 copies
            for (uint32_t m = 1; m < 4; ++m)
                memcpy(sys.hw->flash.data + m * 0x40000 + INNER_KEY_OFF,
                       ik.data(), 16);
            say("[boot] Inner RC4 key restored in flash");
            inner_key_restored = true;
        } else {
            char msg[256];
            snprintf(msg, sizeof(msg),
                     "[boot] Inner key file must be 16 bytes (got %zu)",
                     ik.size());
            say(msg);
        }
    }

    // --- Patch 2BL: bypass SHA-1 hash verification (if no inner key) ---
    // The 2BL at offset 0x3D7AC has "JE fail" (0F 84 9C 00 00 00) that
    // checks the SHA-1 integrity hash of the kernel data.  Pre-decrypted
    // BIOSes with NOP-filled inner keys will always fail this check.
    // Bypass it so the boot continues (the kernel decryption will still
    // fail without the correct inner key, but at least the code path
    // exercises the full 2BL flow).
    if (!inner_key_restored) {
        constexpr uint32_t PATCH_OFF = 0x3D7AC;
        uint8_t* p = sys.hw->flash.data + PATCH_OFF;
        if (p[0] == 0x0F && p[1] == 0x84) {
            memset(p, 0x90, 6);
            for (uint32_t m = 1; m < 4; ++m)
                memcpy(sys.hw->flash.data + m * 0x40000 + PATCH_OFF,
                       p, 6);
            say("[boot] Patched 2BL: bypassed SHA-1 hash verification (no inner key)");
        }
    }

    // --- Obtain the RC4 key for 2BL decryption ---
    // Priority: explicit key file > extract from MCPX ROM > none (skip decrypt)
    uint8_t rc4_key[MCPX_KEY_LEN] = {};
    bool have_key = false;

    if (!cfg.rc4_key_path.empty()) {
        // Load raw 16-byte key file
        auto key_data = read_file_to_vec(cfg.rc4_key_path);
        if (key_data.size() == MCPX_KEY_LEN) {
            memcpy(rc4_key, key_data.data(), MCPX_KEY_LEN);
            have_key = true;
            say("[boot] RC4 key loaded from key file");
        } else {
            char msg[256];
            snprintf(msg, sizeof(msg),
                     "[boot] RC4 key file must be %u bytes (got %zu)",
                     MCPX_KEY_LEN, key_data.size());
            say(msg);
            return false;
        }
    } else if (!cfg.mcpx_path.empty()) {
        // Extract key from MCPX ROM at known offset
        if (!sys.hw->flash.load_mcpx(cfg.mcpx_path.c_str())) {
            say("[boot] Failed to load MCPX ROM");
            return false;
        }
        say("[boot] MCPX ROM loaded");
        if (MCPX_KEY_OFF + MCPX_KEY_LEN <= FlashState::MCPX_ROM_SIZE) {
            memcpy(rc4_key, sys.hw->flash.mcpx_rom + MCPX_KEY_OFF, MCPX_KEY_LEN);
            have_key = true;
            say("[boot] RC4 key extracted from MCPX ROM");
        }
    }

    // --- Decrypt and load the 2BL ---
    bool pre_decrypted = false;
    if (have_key) {
        // Check if the BIOS is already decrypted (copyright string visible)
        if (is_bios_pre_decrypted(sys.hw->flash.data, FLASH_SIZE)) {
            say("[boot] BIOS appears pre-decrypted (copyright string found) — skipping RC4");
            pre_decrypted = true;
        } else {
            // Copy 2BL from flash offset 0 into RAM at BL2_LOAD_ADDR
            if (BL2_LOAD_ADDR + BL2_SIZE <= sys.exec->ram_size) {
                memcpy(gptr(*sys.exec, BL2_LOAD_ADDR),
                       sys.hw->flash.data, BL2_SIZE);
                // RC4-decrypt the 2BL in-place
                rc4_crypt(rc4_key, MCPX_KEY_LEN,
                          gptr(*sys.exec, BL2_LOAD_ADDR), BL2_SIZE);

                char msg[256];
                snprintf(msg, sizeof(msg),
                         "[boot] 2BL decrypted: first bytes %02X %02X %02X %02X at 0x%08X",
                         (*gptr(*sys.exec, BL2_LOAD_ADDR + 0)),
                         (*gptr(*sys.exec, BL2_LOAD_ADDR + 1)),
                         (*gptr(*sys.exec, BL2_LOAD_ADDR + 2)),
                         (*gptr(*sys.exec, BL2_LOAD_ADDR + 3)),
                         BL2_LOAD_ADDR);
                say(msg);

                // Check if decryption produced valid code
                uint8_t first = (*gptr(*sys.exec, BL2_LOAD_ADDR));
                if (first == 0xCC || first == 0xFF || first == 0x00) {
                    say("[boot] WARNING: decrypted 2BL starts with suspicious byte — wrong key?");
                }
            }
        }
    } else {
        // No key provided — check if BIOS is pre-decrypted
        if (is_bios_pre_decrypted(sys.hw->flash.data, FLASH_SIZE)) {
            say("[boot] No RC4 key, but BIOS appears pre-decrypted — will boot from flash");
            pre_decrypted = true;
        } else {
            say("[boot] No RC4 key — 2BL is still encrypted.");
            say("[boot] Provide --rc4-key <key.bin> or --mcpx <mcpx.bin> for full LLE boot.");
        }
    }

    // Real-mode prologue → protected mode
    if (!sys.exec->interpret_real_mode_boot()) {
        say("[boot] Real-mode boot failed");
        return false;
    }

    char msg[256];
    if (pre_decrypted) {
        // Pre-decrypted BIOS: find the 2BL code entry in flash and execute
        // from the flash-mapped address (MMIO code fetch).
        uint32_t entry_off = find_2bl_code_entry(sys.hw->flash.data, FLASH_SIZE);
        if (entry_off == 0) {
            say("[boot] Could not find 2BL code entry in pre-decrypted BIOS");
            return false;
        }
        // Flash maps at both FLASH_BASE and BIOS_BASE; use FLASH_BASE for simplicity.
        uint32_t entry_addr = FLASH_BASE + entry_off;
        sys.entry_eip = entry_addr;
        // Set up stack in low RAM (the 2BL will set up its own eventually)
        sys.exec->ctx.gp[GP_ESP] = 0x00090000;
        snprintf(msg, sizeof(msg),
                 "[boot] Pre-decrypted BIOS: 2BL code at flash+0x%X -> EIP=0x%08X",
                 entry_off, entry_addr);
    } else if (have_key) {
        // Skip MCPX ROM — jump directly to decrypted 2BL
        sys.entry_eip = BL2_LOAD_ADDR;
        // Set up minimal CPU state that the 2BL expects:
        // - Protected mode (already set by interpret_real_mode_boot)
        // - ESP at a sane location
        sys.exec->ctx.gp[GP_ESP] = BL2_LOAD_ADDR - 4; // stack just below 2BL
        snprintf(msg, sizeof(msg), "[boot] Entering decrypted 2BL at EIP=0x%08X",
                 BL2_LOAD_ADDR);
    } else {
        snprintf(msg, sizeof(msg), "[boot] PM entry EIP=0x%08X CR0=0x%08X",
                 sys.exec->ctx.eip, sys.exec->ctx.cr0);
    }
    say(msg);

    if (!have_key && !pre_decrypted) sys.entry_eip = sys.exec->ctx.eip;
    sys.running = true;
    return true;
}

// ---------------------------------------------------------------------------
// boot_lle_kernel — load the real xboxkrnl.exe as a PE, then load an XBE
// and resolve its kernel thunks against the real kernel's export table.
// Ordinals not found in the kernel fall back to HLE stubs.
// Returns false on error; fills sys.entry_eip on success.
// ---------------------------------------------------------------------------
inline bool boot_lle_kernel(XboxSystem& sys, const BootConfig& cfg,
                            std::function<void(const char*)> log = nullptr)
{
    if (!apply_ram_size(*sys.exec, cfg.options)) {
        xlog::print(xlog::Level::error, "[boot] unsupported RAM size %u MB\n", cfg.options.ram_size >> 20);
        return false;
    }
    auto say = [&](const char* msg) { if (log) log(msg); else xlog::print(xlog::Level::info, "%s\n", msg); };

    sys.hw = xbox_setup(*sys.exec, cfg.options);

    // ---- Load xboxkrnl.exe into guest RAM ----
    pe::LoadResult krnl = pe::load_pe(sys.exec->ram, sys.exec->ram_size, cfg.kernel_path.c_str());
    if (!krnl.ok) {
        say("[boot] Failed to load xboxkrnl.exe");
        return false;
    }

    char msg[256];
    snprintf(msg, sizeof(msg), "[boot] Kernel loaded: base=0x%08X entry=0x%08X size=0x%08X sections=%u",
             krnl.image_base, krnl.entry_point, krnl.image_size, krnl.num_sections);
    say(msg);

    // ---- Load XBE file ----
    auto xbe_data = read_file_to_vec(cfg.xbe_path);
    if (xbe_data.empty()) {
        say("[boot] Failed to read XBE file");
        return false;
    }

    // Copy raw XBE into RAM for load_xbe to parse
    uint32_t load_pa = 0x1000;
    sys.exec->load_guest(load_pa, xbe_data.data(), xbe_data.size());

    // Parse XBE (this also writes HLE stubs and resolves thunks to HLE)
    sys.xbe_info = xbe::load_xbe(sys.exec->ram, sys.exec->ram_size, xbe_data.data(), xbe_data.size());
    sys.hw->ke_tick_addr = xbe::KDATA_KeTickCount();  // KDATA follows the image
    if (!sys.xbe_info.valid) {
        say("[boot] XBE parsing failed");
        return false;
    }

    snprintf(msg, sizeof(msg), "[boot] XBE entry=0x%08X thunks=0x%08X sections=%u",
             sys.xbe_info.entry_point, sys.xbe_info.kernel_thunk_va, sys.xbe_info.num_sections);
    say(msg);

    // ---- Re-resolve kernel thunks against real kernel exports ----
    // load_xbe already resolved all thunks to HLE stubs.  Now re-patch
    // each one: if the real kernel exports that ordinal, use the real VA;
    // otherwise keep the HLE stub (fallback).
    uint32_t thunk_va = sys.xbe_info.kernel_thunk_va;
    uint32_t resolved_lle = 0, fallback_hle = 0;
    for (uint32_t off = thunk_va; off + 4 <= sys.exec->ram_size; off += 4) {
        uint32_t current_va;
        memcpy(&current_va, gptr(*sys.exec, off), 4);
        if (current_va == 0) break;

        // Determine which ordinal this thunk was for by checking if it
        // points into the HLE stub region
        const uint32_t stubs = xbe::hle_stub_addr(0);
        if (current_va >= stubs &&
            current_va < stubs + xbe::MAX_KERNEL_ORDINALS * xbe::HLE_STUB_SIZE) {
            uint32_t ordinal = (current_va - stubs) / xbe::HLE_STUB_SIZE;

            // Also check if it's a data export (those point to KDATA_BASE area)
            // — skip re-resolving those, they're fine as-is
            uint32_t data_va = xbe::kernel_data_addr(ordinal);
            if (data_va) continue;  // data export — keep kernel data pointer

            // Try to resolve from real kernel
            uint32_t real_va = pe::resolve_export_by_ordinal(
                sys.exec->ram, krnl.image_base, ordinal);
            if (real_va != 0) {
                memcpy(gptr(*sys.exec, off), &real_va, 4);
                ++resolved_lle;
            } else {
                ++fallback_hle;
            }
        }
        // If it points to KDATA area, it's a data export — leave it
    }

    snprintf(msg, sizeof(msg), "[boot] Thunks: %u resolved to kernel, %u HLE fallback",
             resolved_lle, fallback_hle);
    say(msg);

    // ---- Stack and KPCR setup (same as HLE mode) ----
    constexpr uint32_t STACK_TOP = 0x00B0'0000u;
    constexpr uint32_t SENTINEL  = 0xFFFF'FFFFu;
    sys.exec->ctx.eflags = 0x0000'0202;

    constexpr uint32_t FS_BASE = 0x00D0'0000u;
    sys.exec->ctx.fs_base = FS_BASE;
    sys.exec->ctx.gs_base = 0;
    {
        uint32_t tls_size = xbe_tls_data_size(*sys.exec, sys.xbe_info.tls_addr);
        uint32_t esp = init_thread(*sys.exec, FS_BASE, STACK_TOP, 0x10000, tls_size,
                                   sys.xbe_info.tls_addr) - 4;
        memcpy(gptr(*sys.exec, esp), &SENTINEL, 4);   // entry point's return address
        sys.exec->ctx.gp[GP_ESP] = esp;
    }

    // ---- Install HLE handler for fallback stubs ----
    // HLE stubs are still present in RAM — if the guest calls an ordinal
    // that wasn't in the real kernel, INT 0x20 fires and we handle it.
    sys.hle_heap.reset();
    sys.hle_heap.set_xbe_path(cfg.xbe_path);

    setup_hle_fs(sys, cfg, sys.hle_heap.xbe_directory);

    sys.exec->hle_handler = xbe::default_hle_handler;
    sys.exec->hle_user    = &sys.hle_heap;

    // ---- Choose entry point ----
    // The real Xbox boot has the kernel run first (KiSystemStartup), which
    // then loads and calls the XBE.  For now, we start at the XBE entry
    // point since the kernel's init depends on hardware state we don't
    // fully emulate.  The thunks point into real kernel code, so when the
    // XBE calls kernel functions they execute natively.
    sys.entry_eip = sys.xbe_info.entry_point;
    sys.running = true;

    say("[boot] LLE-kernel mode ready — starting at XBE entry point");
    return true;
}

// ---------------------------------------------------------------------------
// run_step — run the executor for a batch of steps with cooperative
// round-robin thread scheduling.
//
// Each call runs the current thread until it yields (spin/wait), hits
// max_steps, or terminates.  On yield, the context is saved and the next
// alive thread is resumed.  Pending threads from PsCreateSystemThread are
// promoted to live thread slots.
// ---------------------------------------------------------------------------
inline bool run_step(XboxSystem& sys, uint32_t max_steps = 500'000) {
    if (!sys.running) return false;

    // --- Helper: promote pending threads to live thread slots ---
    auto promote_pending = [&]() {
        while (!sys.hle_heap.pending_threads.empty()) {
            xbe::PendingThread t = sys.hle_heap.pending_threads.front();
            sys.hle_heap.pending_threads.erase(sys.hle_heap.pending_threads.begin());

            // Stack (with the FX save area and TLS data at its top) and a
            // KPCR + KTHREAD of its own.
            uint32_t stack_size = std::max<uint32_t>(t.stack_size, 0x10000u);
            uint32_t total = (stack_size + 0x210 + t.tls_size + 0xFFF) & ~0xFFFu;
            uint32_t stack_base = sys.hle_heap.alloc(total);
            uint32_t fs = sys.hle_heap.alloc(0x2000);
            if (!stack_base || !fs) {
                xlog::print(xlog::Level::error, "[sched] out of memory for a thread\n");
                continue;
            }
            uint32_t esp = init_thread(*sys.exec, fs, stack_base + total, stack_size,
                                       t.tls_size, sys.xbe_info.tls_addr);

            // SystemRoutine(StartRoutine, StartContext) or
            // StartRoutine(StartContext), returning into PsTerminateSystemThread.
            auto push = [&](uint32_t v) {
                esp -= 4;
                if (esp + 4 <= sys.exec->ram_size) memcpy(gptr(*sys.exec, esp), &v, 4);
            };
            push(t.start_context);
            if (t.system_routine) push(t.start_routine);
            push(xbe::hle_stub_addr(xbe::ORD_PsTerminateSystemThread));


            ThreadSlot slot;
            memset(slot.gp, 0, sizeof(slot.gp));
            slot.gp[GP_ESP] = esp;
            slot.eip     = t.system_routine ? t.system_routine : t.start_routine;
            slot.handle  = t.handle;
            sys.hle_heap.thread_fs[t.handle] = fs;
            if (auto pa = sys.hle_heap.pending_apcs.find(t.handle); pa != sys.hle_heap.pending_apcs.end()) {
                sys.hle_heap.apcs[fs] = std::move(pa->second);
                sys.hle_heap.pending_apcs.erase(pa);
            }
            slot.eflags  = 0x0000'0202u;
            slot.fs_base = fs;
            slot.alive   = true;
            sys.threads.push_back(slot);

            xlog::print(xlog::Level::info, "[sched] Thread %d created: routine=%08X ctx=%08X esp=%08X fs=%08X\n",
                    (int)sys.threads.size() - 1, t.start_routine, t.start_context, esp, fs);
        }
    };

    // --- Promote any pending threads queued before this call ---
    promote_pending();

    // --- Initialize thread 0 from current CPU state if needed ---
    if (sys.threads.empty()) {
        // First call: the main thread becomes thread 0.
        ThreadSlot main_t;
        memcpy(main_t.gp, sys.exec->ctx.gp, sizeof(main_t.gp));
        main_t.eip     = sys.started ? sys.exec->ctx.eip : sys.entry_eip;
        main_t.eflags  = sys.exec->ctx.eflags;
        main_t.fs_base = sys.exec->ctx.fs_base;
        main_t.alive   = true;
        sys.exec->save_fpu_state(main_t.fpu);
        sys.threads.push_back(main_t);
        sys.current_thread = 0;
    }
    sys.started = true;

    // --- Device interrupts: call the connected ISR while its device's
    // interrupt is pending: the NV2A (bus level 3; vblank, for D3D), the
    // APU (level 5; DirectSound's voice notifications), the USB host
    // controllers (levels 1 and 9; XAPI's USB stack), the AC'97
    // controller (level 6; DirectSound's output buffer service) and the NIC
    // (level 4; XNet's driver).  The ISR runs on the
    // current thread's stack, like a DPC, and queues its DPC for the loop
    // below.  The lines are level triggered: one that a DPC raises or
    // unmasks again is taken before the thread runs on, as on hardware,
    // where the interrupt preempts the DPC.  (D3D's DPC acknowledges a
    // software method trap, the pusher reaches the next one, and the DPC
    // re-enables the NV2A interrupt; the main thread then reuses push
    // buffer memory right behind that trap.)
    auto call_isr = [&](uint32_t level) {
        auto it = sys.hle_heap.isrs.find(level);
        if (it == sys.hle_heap.isrs.end()) return;
        uint32_t esp = sys.exec->ctx.gp[GP_ESP];
        auto push = [&](uint32_t v) {
            esp -= 4;
            if (esp + 4 <= sys.exec->ram_size) memcpy(gptr(*sys.exec, esp), &v, 4);
        };
        push(it->second.context);
        push(it->second.object);
        push(xbe::hle_stub_addr(xbe::HLE_CALLBACK_RETURN));  // ends the run
        sys.exec->ctx.gp[GP_ESP] = esp;
        sys.exec->ctx.halted = false;
        sys.exec->ctx.stop_reason = StopReason::none;
        sys.exec->run(it->second.routine, max_steps);
    };
    auto line_pending = [&](uint32_t level) {
        switch (level) {
        case 3: {
            const auto& nv = sys.hw->nv2a;
            return nv.pmc_regs[pmc::INTR_0 / 4] != 0 && (nv.pmc_regs[pmc::INTR_EN / 4] & 1) != 0;
        }
        case 5: return sys.hw->apu.irq_pending();
        case 1: return sys.hw->usb0.irq_pending();
        case 9: return sys.hw->usb1.irq_pending();
        case 6: return sys.hw->ac97.irq_pending();
        case 4: return sys.hw->nvnet.irq_pending();
        default: return false;
        }
    };
    // The first delivery takes every pending line; later ones only a line
    // that was not still pending when its ISR last returned (an ISR that
    // leaves its line asserted is not called again in this step).
    struct Line { uint32_t level; bool after_isr; };
    Line lines[] = {{3, false}, {5, false}, {1, false}, {9, false}, {6, false}, {4, false}};
    auto deliver = [&](bool first) {
        bool any = false;
        for (Line& l : lines) {
            if (!line_pending(l.level)) { l.after_isr = false; continue; }
            if (!first && l.after_isr) continue;
            call_isr(l.level);
            l.after_isr = line_pending(l.level);
            any = true;
        }
        return any;
    };
    deliver(true);

    // --- Kernel timers that are due: signaled, their DPCs queued ---
    xbe::hle_fire_timers(sys.hle_heap, sys.exec->phys, sys.exec->ram_size, xbe::XBOX_BOOT_SYSTEM_TIME, sys.exec->ctx);

    // --- Fire pending DPCs (run on current thread's stack), then the
    // interrupts they raised or unmasked, and so on (bounded) ---
    for (int round = 0; round < 8; ++round) {
        while (!sys.hle_heap.pending_dpcs.empty()) {
            xbe::PendingDpc dpc = sys.hle_heap.pending_dpcs.front();
            sys.hle_heap.pending_dpcs.erase(sys.hle_heap.pending_dpcs.begin());

            uint32_t esp = sys.exec->ctx.gp[GP_ESP];
            esp -= 4; if (esp + 4 <= sys.exec->ram_size) memcpy(gptr(*sys.exec, esp), &dpc.arg2, 4);
            esp -= 4; if (esp + 4 <= sys.exec->ram_size) memcpy(gptr(*sys.exec, esp), &dpc.timer_va, 4);
            esp -= 4; if (esp + 4 <= sys.exec->ram_size) memcpy(gptr(*sys.exec, esp), &dpc.context, 4);
            esp -= 4; if (esp + 4 <= sys.exec->ram_size) memcpy(gptr(*sys.exec, esp), &dpc.dpc_va, 4);
            uint32_t sentinel = xbe::hle_stub_addr(xbe::HLE_CALLBACK_RETURN);  // ends the run
            esp -= 4; if (esp + 4 <= sys.exec->ram_size) memcpy(gptr(*sys.exec, esp), &sentinel, 4);
            sys.exec->ctx.gp[GP_ESP] = esp;

            sys.exec->ctx.halted = false;
            sys.exec->ctx.stop_reason = StopReason::none;
            sys.exec->run(dpc.routine, max_steps);
        }
        if (!deliver(false)) break;
    }

    // --- Wire PRAMIN if needed ---
    if (sys.hle_heap.gpu_instance_base && !sys.hw->nv2a.pramin_ram) {
        sys.hw->nv2a.pramin_ram      = sys.exec->phys;
        sys.hw->nv2a.pramin_ram_base = sys.hle_heap.gpu_instance_base;
        sys.hw->nv2a.pramin_ram_size = sys.hle_heap.gpu_instance_size;
    }

    // --- Run the current thread ---
    int cur = sys.current_thread;
    if (cur < 0 || cur >= (int)sys.threads.size() || !sys.runnable(cur)) {
        cur = sys.next_alive_thread(cur >= 0 ? cur : 0);
        if (cur < 0) { sys.running = false; return false; }
        sys.current_thread = cur;
    }

    sys.restore_thread(cur);
    sys.exec->ctx.halted = false;
    sys.exec->ctx.stop_reason = StopReason::none;
    sys.hle_heap.wait_retry = false;
    const RunExit why = sys.exec->run(sys.exec->ctx.eip, max_steps);

    // Deadlock breaker: when the runnable threads keep retrying waits (or
    // spinning, like a main thread parked in `jmp $`) and nothing gets
    // signaled, release the wait of the first waiting thread (the main
    // thread, when it waits).  It stands in for the events only hardware
    // signals here (vblank, GPU, audio).
    // A thread blocked in a wait runs almost no instructions, and device time
    // only advances with executed instructions: advance it by about 1 ms
    // (716 device ticks, see hw_tick_callback) per blocked step, so sleeps
    // and timeouts end and vblanks keep coming while every thread waits.
    // The same when a spin heuristic yielded: the guest is polling for
    // something (a DSP, a timer, the GPU) that only device time brings.
    if ((sys.hle_heap.wait_retry || why == RunExit::yielded) && sys.exec->tick_fn)
        for (int t = 0; t < 716; ++t) sys.exec->tick_fn(sys.exec->tick_user);
    if (sys.hle_heap.wait_retry) sys.waiting.insert(sys.exec->ctx.fs_base);
    else if (why != RunExit::yielded) sys.waiting.erase(sys.exec->ctx.fs_base);
    if (sys.hle_heap.sync_progress) {
        sys.wait_streak = 0;
    } else if (sys.hle_heap.wait_retry) {
        int runnable = 0;
        for (int i = 0; i < (int)sys.threads.size(); ++i) runnable += sys.runnable(i);
        if (++sys.wait_streak >= 2 * runnable + 2) {
            for (int i = 0; i < (int)sys.threads.size(); ++i) {
                uint32_t fs = (i == cur) ? sys.exec->ctx.fs_base : sys.threads[i].fs_base;
                if (sys.runnable(i) && sys.waiting.count(fs)) {
                    sys.hle_heap.wake_fs = fs;
                    break;
                }
            }
            sys.wait_streak = 0;
        }
    } else if (why != RunExit::yielded) {
        sys.wait_streak = 0;   // a thread did real work
    }
    sys.hle_heap.sync_progress = false;

    // Save back
    sys.save_thread(cur);

    // --- Check for error stops ---
    const StopReason sr = sys.exec->ctx.stop_reason;
    if (sr == StopReason::invalid_opcode || sr == StopReason::divide_error) {
        sys.running = false;
        return false;
    }

    // --- Check for permanent halt (thread exit) ---
    uint32_t eip = sys.exec->ctx.eip;
    bool real_halt = sys.exec->ctx.halted &&
        (eip == 0xFFFFFFFF ||
         eip == xbe::hle_stub_addr(xbe::ORD_HalReturnToFirmware));

    if (real_halt) {
        // This thread is done
        sys.threads[cur].alive = false;
        sys.hle_heap.signal_thread_object(sys.exec->phys, sys.threads[cur].handle);
        xlog::print(xlog::Level::info, "[sched] Thread %d exited (EIP=%08X)\n", cur, eip);

        // Promote any threads that were queued during this execution
        promote_pending();

        // Switch to next alive thread
        int next = sys.next_alive_thread(cur);
        if (next < 0) {
            // No threads left
            sys.running = false;
            return false;
        }
        sys.current_thread = next;
        sys.restore_thread(next);
        return true;
    }

    // --- Yield (spin-wait or max_steps exhausted): switch to next thread ---
    if (sys.exec->ctx.halted || why == RunExit::yielded || sys.threads.size() > 1) {
        int next = sys.next_alive_thread(cur);
        // A thread NtResumeThread just released runs next (see there).
        if (const uint32_t h = sys.hle_heap.resume_handle) {
            sys.hle_heap.resume_handle = 0;
            for (int i = 0; i < (int)sys.threads.size(); ++i)
                if (sys.threads[i].alive && sys.threads[i].handle == h && sys.runnable(i)) { next = i; break; }
        }
        if (next >= 0 && next != cur) {
            sys.current_thread = next;
            // Context for `next` will be restored on the next run_step call
        }
    }

    // Check for bad jump (the kernel image and other RAM aliases are fine)
    if (unpaged_alias(sys.exec->ctx, eip) >= sys.exec->ram_size && eip < 0xF0000000u) {
        sys.running = false;
        return false;
    }

    return true;
}

// ---------------------------------------------------------------------------
// boot_nboxkrnl — boot a nboxkrnl PE binary with full host-side support.
//
// Sets up Xbox hardware, host I/O ports (0x200-0x210), async file I/O,
// disk partitions, EEPROM keys, loads the kernel PE, configures page tables
// and CPU state, and returns with sys.entry_eip set to KernelEntry.
// ---------------------------------------------------------------------------

struct NboxkrnlState {
    nboxkrnl::HostState    host;
    nboxkrnl::IoSystem     io;
    nboxkrnl::KeyConfig    keys;
};

inline bool boot_nboxkrnl_system(XboxSystem& sys, const BootConfig& cfg,
                                 NboxkrnlState& nbox,
                                 std::function<void(const char*)> log = nullptr)
{
    if (!apply_ram_size(*sys.exec, cfg.options)) {
        xlog::print(xlog::Level::error, "[boot] unsupported RAM size %u MB\n", cfg.options.ram_size >> 20);
        return false;
    }
    auto say = [&](const char* msg) { if (log) log(msg); else xlog::print(xlog::Level::info, "%s\n", msg); };

    // ---- Xbox hardware (MMIO, PIC, PIT, SMBus, NV2A, etc.) ----
    sys.hw = xbox_setup(*sys.exec, cfg.options);

    // ---- Keys ----
    nbox.keys = nboxkrnl::default_keys();
    char kmsg[256];
    snprintf(kmsg, sizeof(kmsg), "[nboxkrnl] keys: %s",
             nbox.keys.is_zero() ? "zero (unencrypted EEPROM)" : "loaded from file");
    say(kmsg);

    // ---- Paths (set up partitions, XBE path) + I/O system ----
    if (!nboxkrnl::setup_paths(nbox.host, nbox.io, cfg.xbe_path.c_str())) {
        say("[nboxkrnl] path setup failed");
        return false;
    }

    // Initialize the I/O system (sets exec pointer, starts worker thread).
    nbox.io.init(sys.exec.get(), nbox.io.dvd_dir, nbox.io.hdd_dir);

    // ---- Host I/O ports ----
    nbox.host.exec = sys.exec.get();
    nbox.host.io   = &nbox.io;
    nboxkrnl::register_host_ports(*sys.exec, nbox.host);

    // ---- Load kernel PE ----
    nboxkrnl::BootConfig bcfg;
    bcfg.kernel_pe_path = cfg.kernel_path.c_str();
    bcfg.input_path     = cfg.xbe_path.c_str();
    bcfg.keys           = nbox.keys.data;

    uint32_t entry = nboxkrnl::boot_nboxkrnl(*sys.exec, bcfg);
    if (!entry) {
        say("[nboxkrnl] boot failed — could not load kernel PE");
        return false;
    }

    sys.entry_eip = entry;
    sys.exec->ctx.eip = entry;   // Set EIP so the first run() call starts here.
    sys.running   = true;

    snprintf(kmsg, sizeof(kmsg), "[nboxkrnl] boot ready — EIP=0x%08X ESP=0x%08X CR3=0x%08X",
             entry, sys.exec->ctx.gp[GP_ESP], sys.exec->ctx.cr3);
    say(kmsg);

    return true;
}

// ---------------------------------------------------------------------------
// auto_boot — try boot methods in priority order:
//   1. nboxkrnl (if nboxkrnl_path + xbe_path present)
//   2. BIOS LLE (if bios_path present)
//   3. HLE      (if xbe_path present)
// Returns the mode that succeeded, or None.
// The caller owns `nbox` and must keep it alive for nboxkrnl mode.
// ---------------------------------------------------------------------------
inline BootMode auto_boot(XboxSystem& sys, BootConfig& cfg,
                          NboxkrnlState& nbox,
                          std::function<void(const char*)> log = nullptr)
{
    auto say = [&](const char* msg) { if (log) log(msg); else xlog::print(xlog::Level::info, "%s\n", msg); };

    // 1. nboxkrnl — preferred
    if (!cfg.nboxkrnl_path.empty() && !cfg.xbe_path.empty()) {
        say("[auto] trying nboxkrnl boot...");
        // boot_nboxkrnl_system uses cfg.kernel_path for the PE path
        std::string saved_kernel = cfg.kernel_path;
        cfg.kernel_path = cfg.nboxkrnl_path;
        if (boot_nboxkrnl_system(sys, cfg, nbox, log)) {
            cfg.kernel_path = saved_kernel;
            return BootMode::Nboxkrnl;
        }
        cfg.kernel_path = saved_kernel;
        say("[auto] nboxkrnl boot failed, trying next...");
    }

    // 2. BIOS LLE
    if (!cfg.bios_path.empty()) {
        say("[auto] trying BIOS LLE boot...");
        if (boot_lle(sys, cfg, log))
            return BootMode::Lle;
        say("[auto] BIOS LLE boot failed, trying next...");
    }

    // 3. HLE fallback
    if (!cfg.xbe_path.empty()) {
        say("[auto] trying HLE boot...");
        if (boot_hle(sys, cfg, log))
            return BootMode::Hle;
        say("[auto] HLE boot failed");
    }

    return BootMode::None;
}

} // namespace xbox
