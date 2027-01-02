#pragma once
#include "systems/microsoft/xbox/bios_pubkey.hpp"
#include "systems/microsoft/xbox/stub_pubkey.hpp"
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
#include "systems/microsoft/xbox/xbox.hpp"
#include "systems/microsoft/xbox/pe_loader.hpp"
#include "systems/microsoft/xbox/hle/hle_kernel.hpp"
#include "systems/microsoft/xbox/hle/hle_paging.hpp"
#include "systems/microsoft/xbox/eeprom.hpp"
#include "systems/microsoft/xbox/mcpx_boot.hpp"
#include "systems/microsoft/xbox/known_images.hpp"
#include "systems/microsoft/xbox/hle/kernel_image.hpp"
#include "systems/microsoft/xbox/nboxkrnl_boot.hpp"
#include "systems/microsoft/xbox/nboxkrnl_host.hpp"
#include "systems/microsoft/xbox/nboxkrnl_io.hpp"
#include "systems/microsoft/xbox/nboxkrnl_paths.hpp"
#include "systems/microsoft/xbox/nboxkrnl_keys.hpp"
#include "systems/microsoft/xbox/cert_keys.hpp"
#include "systems/microsoft/xbox/bios_cert_key.hpp"
#include "systems/microsoft/xbox/hle/game_patch_boot.hpp"
#include "systems/microsoft/xbox/hle/xbe_integrity.hpp"
#include "systems/microsoft/xbox/media/dashboard.hpp"
#include "systems/microsoft/xbox/online_session.hpp"
#include "systems/microsoft/xbox/save_state.hpp"
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <set>
#include <memory>
#include <string>
#include <functional>
#include <filesystem>

namespace systems::inline microsoft::xbox {

using xbe::gptr;   // guest memory access (hle_kernel.hpp)
using xbe::pptr;

// The HLE kernel's time in its image: KeTickCount, KeInterruptTime and
// KeSystemTime (boot time `boot`), set now and kept by the device clock
// (hw_tick_kernel_time); the image's KeQuerySystemTime reads KeSystemTime.
inline void hle_kernel_time_setup(XboxHardware* hw, uint64_t boot) {
    hw->ke_tick_addr = xbe::KDATA_KeTickCount();
    hw->ke_interrupt_time_addr = xbe::KDATA_KeInterruptTime();
    hw->ke_system_time_addr = xbe::KDATA_KeSystemTime();
    hw->ke_boot_system_time = boot;
    hw_put_kernel_time(hw);
}

// Guest RAM a quick reboot keeps (MmPersistContiguousMemory): its physical
// address and contents.
struct PersistedRange {
    uint32_t pa = 0;
    std::vector<uint8_t> data;
};

// ---------------------------------------------------------------------------
// BootConfig — describes what to boot and how.
// ---------------------------------------------------------------------------
struct BootConfig {
    std::string xbe_path;          // XBE file to load (HLE or LLE-kernel mode)
    std::string bios_path;         // BIOS image for LLE boot
    std::string mcpx_path;         // optional MCPX ROM for LLE boot
    std::string xiso_path;         // disc to mount as D: (XISO, or a disc / game folder in an archive: systems::xbox::media::open_disc)
    // Disc image (XISO, full dump or ISO) in the emulated DVD drive for the
    // LLE boots (BIOS, guest kernel), read through ATAPI.  HLE ignores it
    // and keeps its host-folder D:.
    std::string dvd_path;
    // Hard-disk image for the LLE boots (BIOS, guest kernel), raw or qcow2,
    // written in place (attach_hdd).  Empty: the boot mode's default;
    // HDD_IN_MEMORY: a disk in RAM.  hdd_raw: a retail kernel's persistent
    // disk is retail_disk.img (raw) instead of retail_disk.qcow2.
    std::string hdd_path;
    bool hdd_raw = false;
    // Dashboards (media/dashboard.hpp): their sources (folders, archives)
    // and the chosen xboxdash.xbe ("" = the highest version found).
    std::vector<std::string> dashboards;
    std::string dashboard_choice;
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
    // The console's MAC address ("00:50:F2:12:34:56") for the built-in
    // EEPROM: the frontend's, from its settings file (Settings::mac).
    // XERMU_MAC wins over it (as the other XERMU_ variables over settings);
    // neither: the built-in XboxEeprom::DEFAULT_MAC (xermu_capture and the
    // tests: the same in every run).  An imported EEPROM keeps its own.
    std::string mac;
    // The user's own BIOS image to take the XBE signing public key from
    // (bios_pubkey.hpp) for kernels that boot without it (the open kernel;
    // the HLE).  Empty: XERMU_KEY_BIOS, else bios_path.  The RC4 keys tried
    // on it: rc4_key_path, inner_key_path, the MCPX ROM's, the image's own.
    std::string key_bios_path;
    // The console's certificate key (XboxCERTKey, a 16-byte file of the
    // user's own) the title keys derive from (cert_keys.hpp).  Empty:
    // XERMU_CERT_KEY, else the second half of a 32-byte eeprom_key_path.
    std::string cert_key_path;
    // Opt-in: take the certificate key from that BIOS (bios_cert_key.hpp)
    // when no key file gives one.  Off by default: titles then keep the
    // zero key's title keys, and saves signed under one key do not verify
    // under the other.  XERMU_CERT_KEY_BIOS=1 turns it on.
    bool cert_key_from_bios = false;
    // With it on, the BIOS files the key is read from when not those above
    // (the frontend's title boots: the BIOS, MCPX ROM and RC4 key file it
    // found for BIOS boots, App::cert_key_files).  Empty: key_bios_path /
    // XERMU_KEY_BIOS / bios_path, mcpx_path, rc4_key_path.
    std::string cert_bios_path, cert_mcpx_path, cert_rc4_key_path;
    // The console's audio setting the title reads (the EEPROM's AudioFlags):
    // 0 the EEPROM's own (default: stereo without one), 1 surround, 2 Dolby
    // Digital (surround + AC-3).  0 here: XERMU_AUDIO_MODE=surround|dolby_digital.
    int audio_mode = 0;
    // HLE: tell a title a game region its certificate allows when the
    // console's is not one of them (as if the console were from there).  A
    // console never does this; off by default.  XERMU_REGION=title turns it
    // on.  Guest kernels read the region from the EEPROM themselves: not
    // switched there.
    bool region_follow_title = false;
    // The console language (EEPROM user section Language, XDK XC_LANGUAGE_*
    // 1-9): 0 keeps the EEPROM's own (English without one).
    int language = 0;
    XboxOptions options;           // machine options (RAM size, device threads)
    // The console board setting (Auto or a board); resolved at boot into
    // options.board (choose_board).  board_carried: options.board is the
    // first image's, kept over a relaunch (the board never changes in a run).
    Board board = Board::Auto;
    bool board_carried = false;
    // Title updates (title_updates.hpp); XERMU_TITLE_UPDATES makes the default.
    xbe::TitleUpdatePolicy title_updates = xbe::title_update_policy_from_env();
    // A relaunch (HalReturnToFirmware with a launch path, HLE): the image's
    // Xbox object name, the D: directory when it is not the XBE's own (an
    // image on the hard disk), and the LaunchDataPage to hand it.
    std::string image_nt_path;
    std::string media_dir;
    std::vector<uint8_t> launch_data_page;
    // A quick reboot (HalReturnToFirmware(QuickReboot), relaunch.hpp): the
    // pages the last image persisted, put back at the same physical
    // addresses and kept allocated, and its AvSetSavedDataAddress (the
    // loading-screen frame buffer, among those pages).  Nothing else of the
    // last machine reaches the next (doc/design/cpu-jit.md, "Machine lifetime").
    std::vector<PersistedRange> persisted_memory;
    uint32_t av_saved_data = 0;
    // Any relaunch (HLE): the EEPROM user settings the last image saved
    // (ExSaveNonVolatileSetting; offset in the user section, value), e.g.
    // the dashboard's video modes (VideoFlags, 0x34).  carry_saved_settings.
    std::vector<std::pair<uint32_t, uint32_t>> saved_settings;
    // The console's video modes (the EEPROM's VideoFlags >> 16: widescreen
    // 0x01, 720p 0x02, 1080i 0x04, 480p 0x08; the other VideoFlags bits
    // stay), -1 for the EEPROM's own.  Applied at boot (load_eeprom) only
    // while the EEPROM has no mode of its own (none of those bits set, none
    // saved by ExSaveNonVolatileSetting), unless video_flags_override.
    int  video_flags = -1;
    bool video_flags_override = false;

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
// A thread's quantum and what a wait charges of it, in device ticks (716
// per ms): 20 ms and a sixth of that (the retail kernel's 60 quantum units,
// 3 per clock tick, 10 per wait: kernel test suite 234, 6 zero-timeout polls
// end it; see hle_charge_quantum).
constexpr int64_t HLE_QUANTUM_TICKS = 20 * 716, HLE_WAIT_QUANTUM_TICKS = (HLE_QUANTUM_TICKS + 5) / 6;

struct ThreadSlot {
    uint32_t gp[8]   = {};    // EAX..EDI
    uint32_t eip     = 0;
    uint32_t eflags  = 0x202;
    uint32_t fs_base = 0;
    uint32_t handle  = 0;     // kernel thread handle (0 = main thread)
    uint32_t stack   = 0;     // its stack's allocation (freed when it exits)
    bool     alive   = true;  // false = finished, can be removed
    // Scheduling (hle_choose_thread): the device time this thread's last
    // step ended, and the signal generation its last wait failed at
    // (~0: it is not blocked).
    uint64_t last_run    = 0;
    uint64_t blocked_gen = ~0ull;
    bool     alertable   = false;   // that wait is alertable (XbeHeap::wait_alertable)
    int64_t  quantum     = HLE_QUANTUM_TICKS;   // device ticks left of its quantum (hle_charge_quantum)
    // x87/SSE state (FXSAVE image) of a new thread: FNINIT, then the
    // kernel's control word 027F (53-bit precision; hardware and oxkrnl).
    alignas(16) uint8_t fpu[512] = {};
    ThreadSlot() {
        uint16_t fcw = 0x027F;
        uint32_t mxcsr = 0x1F80;
        memcpy(fpu + 0, &fcw, 2);
        memcpy(fpu + 24, &mxcsr, 4);
    }
};

struct XboxSystem {
    std::unique_ptr<Executor> exec;
    XboxHardware*             hw       = nullptr;
    xbe::XbeHeap              hle_heap;
    xbe::HlePaging            hle_paging;   // page tables a title keeps itself
    xbe::XbeInfo              xbe_info {};
    XboxEeprom                eeprom;       // imported, or not (HLE defaults)
    int                       patch_video_modes = 0;   // the video modes applied game patches need (load_eeprom)
    // What boot_hle knows of the save-state key (save_state.hpp): the XBE's
    // SHA-1, the disc, the kernel, the patches and trainer, the call time.
    // The host adds its own (GPU model, input script).
    SaveStateIdentity         state_id;
    bool                      running  = false;
    bool                      started  = false;   // true after first run_step
    uint32_t                  entry_eip = 0;

    // Cooperative round-robin thread slots.
    std::vector<ThreadSlot>   threads;
    int                       current_thread = -1; // index, or -1 = no threads
    // The device time since which every step ended in a wait still to be
    // retried (or a yield), with no object signaled (~0: none; see the
    // deadlock breaker in run_step).
    uint64_t                  quiet_since = ~0ull;
    std::set<uint32_t>        waiting;     // FS bases of threads retrying a wait
    // Device interrupt lines with a connected ISR (bit = bus level), as last
    // seen pending, and the device time they were last looked at (see
    // hle_irq_check).
    uint32_t                  irq_lines_seen = 0;
    uint64_t                  irq_checked_at = ~0ull;
    bool                      in_isr_phase = false;   // run_step is calling ISRs and DPCs
    bool                      callback_overrun_logged = false;   // (run_step's warning, once)
    bool                      in_callback = false;   // run_step runs an ISR or a DPC (no thread's own run)
    bool                      timer_exit = false;     // the run ended for a kernel timer (hle_irq_check)
    // Device time the current thread has kept running past waits that the
    // GPU ended (see run_step): bounded so the other threads still run.
    uint64_t                  gpu_wait_run_ticks = 0;
    // Counts the steps (and ISR phases) in which an object was signaled: a
    // thread whose wait failed is blocked until it changes (or its timeout
    // is due), see hle_choose_thread.
    uint64_t                  signal_gen = 0;
    int                       last_ran = -1;        // the thread of the last step
    bool                      last_ran_keeps = false;   // it may run on (GPU wait)
    bool                      last_ran_raised = false;  // it is at DISPATCH_LEVEL or above: it runs on
    uint64_t                  run_end_at = ~0ull;   // the device time the running thread's run ends: its quantum's end (hle_irq_check)
    int                       preempted = -1;       // a thread preempted with quantum left: it runs next at its priority

    // The MCPX's RAM aliases, the spin fast-forward and the HLE halt
    // sentinels (Executor::set_machine_options).
    XboxSystem() : exec(std::make_unique<Executor>()) { exec->set_machine_options(true); }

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

// Save states (doc/design/save-states.md, save_state.cpp): the scheduler and
// its threads.  The kernel (hle_heap, hle_paging) and the file system have
// sections of their own; xbe_info, eeprom, patch_video_modes and
// callback_overrun_logged (a warning's) are the boot's.
template<class Ar> void state(Ar& ar, ThreadSlot& t) {
    ar(t.gp, t.eip, t.eflags, t.fs_base, t.handle, t.stack, t.alive, t.last_run, t.blocked_gen, t.alertable, t.quantum);
    state_fxsave_image(ar, t.fpu);
}
template<class Ar> void state(Ar& ar, XboxSystem& s) {
    std::vector<ThreadSlot> threads;
    int current = s.current_thread, last = s.last_ran, preempted = s.preempted;
    if constexpr (!Ar::loading) threads = s.threads;
    ar.local(threads, current, last, preempted);
    const int n = int(threads.size());
    ar.check(current < n && last < n && preempted < n, "a thread index past the threads");
    if (ar.stores()) {
        s.threads = std::move(threads);
        s.current_thread = current, s.last_ran = last, s.preempted = preempted;
    }
    ar(s.running, s.started, s.entry_eip, s.quiet_since, s.waiting, s.irq_lines_seen, s.irq_checked_at, s.in_isr_phase,
       s.in_callback, s.timer_exit, s.gpu_wait_run_ticks, s.signal_gen, s.last_ran_keeps, s.last_ran_raised,
       s.run_end_at);
}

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
// setup_hle_fs — devices and base drive letters for the HLE file system.
// True when the image is the dashboard.
// ---------------------------------------------------------------------------
// The folder of an XBE named in an archive ("a.7z!/x.xbe": "a.7z!/"), or
// "" when `path` names no such XBE.
inline std::string archive_xbe_folder(const std::string& path) {
    if (!vfs::is_archive_path(path) || vfs::extension(path) != ".xbe") return {};
    std::string dir = vfs::parent_path(path);
    if (!vfs::is_archive_path(dir)) dir += vfs::ARCHIVE_DELIMITER;   // the archive's root folder
    return dir;
}

// A dashboard XBE on the host (xboxdash.xbe, or its data file beside it):
// given a disc as well (the frontend's Open XISO), the dashboard runs from
// its folder and the disc is in the drive.
inline bool is_host_dashboard(const std::string& xbe_path) {
    if (xbe_path.empty() || xbe::HleFs::in_image(xbe_path) || vfs::is_archive_path(xbe_path)) return false;
    if (xbe_path.find("xboxdash.xbe") != std::string::npos) return true;
    const size_t sep = xbe_path.find_last_of("/\\");
    std::error_code ec;
    return std::filesystem::exists((sep == std::string::npos ? std::string(".") : xbe_path.substr(0, sep)) +
                                   "/xboxdashdata.185ead00", ec);
}

inline bool setup_hle_fs(XboxSystem& sys, const BootConfig& cfg, const std::string& xbe_dir) {
    std::string media_dir = !cfg.media_dir.empty() ? cfg.media_dir : xbe_dir;
    if (!cfg.xiso_path.empty()) media_dir = vfs::host_directory(cfg.xiso_path);   // (also for a disc in an archive)
    std::string hdd = cfg.hdd_dir.empty() ? xbe::HleFs::default_hdd_dir() : cfg.hdd_dir;
    auto& fs = sys.hle_heap.fs;
    fs.configure(media_dir, hdd);
    fs.set_title_update_policy(cfg.title_updates);
    xbe::io_create_symbolic_link(sys.hle_heap, "\\??\\D:", "\\Device\\CdRom0");
    xbe::io_create_symbolic_link(sys.hle_heap, "\\??\\CdRom0:", "\\Device\\CdRom0");
    xbe::io_create_symbolic_link(sys.hle_heap, "CDROM0:", "\\Device\\CdRom0");
    // A retail kernel links only D: and CdRom0:; a title links the hard disk
    // partitions it uses itself (Xbox Live Arcade relaunches when its own
    // \??\C: link fails).  The dashboard runs from C:, finds xodash/ on
    // Y: and uses E:.
    std::error_code ec;
    bool dashboard = std::filesystem::exists(xbe_dir + "/xboxdashdata.185ead00", ec) ||
                     cfg.xbe_path.find("xboxdash.xbe") != std::string::npos ||
                     vfs::filename(cfg.xiso_path) == "xboxdash.xbe";
    if (dashboard) {
        // On a console the dashboard is C:\xboxdash.xbe on the system
        // partition (Partition2), its data beside it, which it also writes
        // (C:\TDATA); the drive holds no disc.  From a host folder that
        // folder is the system partition; from an archive it is installed
        // there; from a disc image the image stands in for it, read-only.
        // A host dashboard given a disc runs from its folder, the disc in
        // the drive (boot_hle inserts it).
        const std::string archive_dir = archive_xbe_folder(cfg.xiso_path);
        const bool hosts_disc = !cfg.xiso_path.empty() && is_host_dashboard(cfg.xbe_path);
        bool host_folder = (cfg.xiso_path.empty() || hosts_disc) && std::filesystem::is_directory(xbe_dir, ec);
        if (host_folder) fs.set_partition_dir(2, xbe_dir);
        else if (std::string err; !archive_dir.empty() && media::install_dashboard(cfg.xiso_path, hdd + "/Partition2", err)) {
            host_folder = true;   // XeLoadSection reads the installed XBE
            sys.hle_heap.set_xbe_path(hdd + "/Partition2/" + vfs::filename(cfg.xiso_path));
        }
        if (host_folder && !hosts_disc && cfg.media_dir.empty()) fs.set_dvd_none();
        const char* sys_part = host_folder ? "\\Device\\Harddisk0\\Partition2" : "\\Device\\CdRom0";
        xbe::io_create_symbolic_link(sys.hle_heap, "\\??\\E:", "\\Device\\Harddisk0\\Partition1");
        xbe::io_create_symbolic_link(sys.hle_heap, "\\??\\C:", sys_part);
        xbe::io_create_symbolic_link(sys.hle_heap, "\\??\\Y:", sys_part);
    }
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
inline void load_eeprom_file(XboxSystem& sys, const BootConfig& cfg, Say&& say) {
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
    // Into the SMBus EEPROM, with the video standard asked for (Auto: its own).
    xbox_apply_video_standard(sys.hw, sys.eeprom.raw);
    if (sys.eeprom.security_valid)
        memcpy(xbe::pptr(*sys.exec, xbe::KDATA_XboxHDKey()), sys.eeprom.hdd_key, 16);
    sys.hle_heap.eeprom = &sys.eeprom;
}

// The EEPROM AudioFlags of an audio mode (BootConfig::audio_mode): XDK
// values surround 0x2, AC-3 enabled 0x10000.
inline uint32_t audio_mode_flags(int mode) { return mode == 2 ? 0x00010002u : mode == 1 ? 0x2u : 0u; }

// A user-section dword (offset in XBOX_USER_SETTINGS) and the section's
// checksum, in an EEPROM image.
inline void patch_user_setting(uint8_t* raw, uint32_t off, uint32_t v) {
    memcpy(raw + XboxEeprom::USER + off, &v, 4);
    const uint32_t sum = XboxEeprom::checksum(raw + XboxEeprom::USER + 4, 0x5C);
    memcpy(raw + XboxEeprom::USER, &sum, 4);
}

// BootConfig::video_flags (VideoFlags >> 16: widescreen 0x01, 720p 0x02,
// 1080i 0x04, 480p 0x08) as the EEPROM's VideoFlags bits 16-19
// (AV_FLAGS_WIDESCREEN 0x00010000, AV_FLAGS_HDTV_720p 0x00020000,
// AV_FLAGS_HDTV_1080i 0x00040000, AV_FLAGS_HDTV_480p 0x00080000); the other
// bits (letterbox 0x00100000, 60 Hz 0x00400000, ...) stay.
inline constexpr uint32_t VIDEO_FLAGS_USER_MASK = 0x000F0000u;
inline uint32_t apply_video_flags(uint32_t video_flags, int choice) {
    return (video_flags & ~VIDEO_FLAGS_USER_MASK) | ((uint32_t(choice) & 0x0Fu) << 16);
}

// The console video modes the applied game patches need (sys.
// patch_video_modes: a widescreen patch shows only with the widescreen
// setting, a 720p one only with 720p), or'ed into the VideoFlags of every
// EEPROM copy for this boot, whatever the console or a saved setting had:
// the user enabled the patch, so no dashboard trip is needed.
template <typename Say>
inline void apply_patch_video_modes(XboxSystem& sys, Say&& say) {
    if (!sys.patch_video_modes || !sys.hw) return;
    const uint32_t bits = (uint32_t(sys.patch_video_modes) & 0x0Fu) << 16;
    uint32_t cur = sys.hle_heap.video_flags;
    if (sys.eeprom.imported) memcpy(&cur, sys.eeprom.raw + XboxEeprom::USER + 0x34, 4);
    auto saved = sys.hle_heap.saved_settings.find(0x34);
    if (saved != sys.hle_heap.saved_settings.end()) cur = saved->second;
    uint32_t smb;
    memcpy(&smb, sys.hw->smbus.eeprom.data + XboxEeprom::USER + 0x34, 4);
    if ((cur & bits) == bits && (smb & bits) == bits) return;
    const uint32_t v = cur | bits;
    if (sys.eeprom.imported) patch_user_setting(sys.eeprom.raw, 0x34, v);
    patch_user_setting(sys.hw->smbus.eeprom.data, 0x34, v);
    sys.hle_heap.video_flags = v;
    if (saved != sys.hle_heap.saved_settings.end()) saved->second = v;
    const int m = sys.patch_video_modes;
    char msg[200];
    snprintf(msg, sizeof msg, "[patch] console video modes for the applied patches:%s%s%s%s (VideoFlags %08X)",
             m & 0x01 ? " widescreen" : "", m & 0x02 ? " 720p" : "", m & 0x04 ? " 1080i" : "", m & 0x08 ? " 480p" : "", v);
    say(msg);
}

// The console's MAC address (XERMU_MAC, else BootConfig::mac) into the
// built-in EEPROM on the SMBus (a guest kernel reads it), with its factory
// checksum, and into the HLE's; none given: XboxEeprom::DEFAULT_MAC.  Not
// with the user's EEPROM imported (`imported`): a console keeps its own.
template <typename Say>
inline void apply_console_mac(XboxSystem& sys, const BootConfig& cfg, bool imported, Say&& say) {
    memcpy(sys.hle_heap.mac, XboxEeprom::DEFAULT_MAC, 6);
    if (imported || !sys.hw) return;
    const char* e = getenv("XERMU_MAC");
    const std::pair<std::string, const char*> sources[] = {{e ? std::string(e) : std::string(), "XERMU_MAC"},
                                                           {cfg.mac, "settings"}};
    char msg[160];
    for (const auto& [text, from] : sources) {
        if (text.empty()) continue;
        uint8_t mac[6];
        if (!XboxEeprom::parse_mac(text, mac)) {
            snprintf(msg, sizeof msg, "[boot] MAC address \"%.40s\" (%s) ignored (not a unicast address like 02:12:34:56:78:9A)",
                     text.c_str(), from);
            say(msg);
            continue;
        }
        XboxEeprom::set_mac(sys.hw->smbus.eeprom.data, mac);
        memcpy(sys.hle_heap.mac, mac, 6);
        snprintf(msg, sizeof msg, "[boot] console MAC address: %s (%s)", XboxEeprom::format_mac(mac).c_str(), from);
        say(msg);
        return;
    }
}

template <typename Say>
inline void load_eeprom(XboxSystem& sys, const BootConfig& cfg, Say&& say) {
    load_eeprom_file(sys, cfg, say);
    apply_console_mac(sys, cfg, sys.eeprom.imported, say);
    // The video standard in effect (xbox_apply_video_standard, never Auto):
    // the factory AV region the HLE reports, and without an imported EEPROM
    // the PAL-60 bit of its default VideoFlags, only while PAL-60 is in
    // effect on PAL-I (an NTSC or plain PAL-I machine leaves it clear: a
    // PAL-I title then runs at 50 Hz).
    sys.hle_heap.av_region = video_standard_eeprom_value(sys.hw->video_standard);
    if (!sys.eeprom.imported && sys.hw->pal60 && sys.hw->video_standard == VideoStandard::PalI)
        sys.hle_heap.video_flags |= EEPROM_VIDEO_FLAG_PAL60;
    // Each setting goes to every copy: the imported EEPROM (HLE reads it),
    // the SMBus EEPROM (a guest kernel reads it) and the HLE defaults
    // without an EEPROM.
    auto patch = [&](uint32_t off, uint32_t v) {
        if (sys.eeprom.imported) patch_user_setting(sys.eeprom.raw, off, v);
        patch_user_setting(sys.hw->smbus.eeprom.data, off, v);
    };
    {
        const char* r = getenv("XERMU_REGION");
        sys.hle_heap.region_follow_title = cfg.region_follow_title || (r && !strcmp(r, "title"));
    }
    if (cfg.language >= 1 && cfg.language <= 9) {            // else the EEPROM's own
        patch(0x30, uint32_t(cfg.language));                  // the user section's Language
        sys.hle_heap.language = uint32_t(cfg.language);
        char msg[80];
        snprintf(msg, sizeof msg, "[boot] console language: %d", cfg.language);
        say(msg);
    }
    int mode = cfg.audio_mode;
    if (mode == 0)
        if (const char* e = getenv("XERMU_AUDIO_MODE"))
            mode = !strcmp(e, "dolby_digital") ? 2 : !strcmp(e, "surround") ? 1 : 0;
    if (mode != 0) {                                        // else the EEPROM's own setting
        // The user section's AudioFlags (offset 0x38).
        const uint32_t flags = audio_mode_flags(mode);
        patch(0x38, flags);
        sys.hle_heap.audio_flags = flags;
        char msg[160];
        snprintf(msg, sizeof msg, "[boot] console audio mode: %s (AudioFlags %08X)",
                 mode == 2 ? "Dolby Digital" : "surround", flags);
        say(msg);
    }
    // The user settings the last image saved (ExSaveNonVolatileSetting,
    // carried by a relaunch): the EEPROM kept them across the reboot.
    bool video_saved = false;
    for (const auto& [off, v] : cfg.saved_settings) {
        if (off < 4 || off >= 0x60 || (off & 3)) continue;
        patch(off, v);
        sys.hle_heap.saved_settings[off] = v;
        video_saved |= off == 0x34;
    }
    // The video modes chosen for the console (BootConfig::video_flags): with
    // video_flags_override always, else only while the EEPROM has none of
    // its own (no mode or widescreen bit set, none saved since).
    if (cfg.video_flags >= 0) {
        uint32_t cur = sys.hle_heap.video_flags;
        if (sys.eeprom.imported) memcpy(&cur, sys.eeprom.raw + XboxEeprom::USER + 0x34, 4);
        if (video_saved) cur = sys.hle_heap.saved_settings[0x34];
        if (cfg.video_flags_override || (!video_saved && !(cur & VIDEO_FLAGS_USER_MASK))) {
            const uint32_t v = apply_video_flags(cur, cfg.video_flags);
            patch(0x34, v);
            sys.hle_heap.video_flags = v;
            if (video_saved) sys.hle_heap.saved_settings[0x34] = v;
            char msg[160];
            snprintf(msg, sizeof msg, "[boot] console video modes: VideoFlags %08X", v);
            say(msg);
        }
    }
    apply_patch_video_modes(sys, say);
}

// The persisted ranges of `cfg` a machine with `ram_size` bytes of RAM can
// take back, given the system's pages from `system_lo` up (the HLE kernel
// image): whole pages inside RAM, below the system's.
inline std::vector<const PersistedRange*> persisted_ranges_to_keep(const BootConfig& cfg, uint32_t ram_size,
                                                                   uint32_t system_lo) {
    std::vector<const PersistedRange*> keep;
    for (const PersistedRange& r : cfg.persisted_memory) {
        const uint64_t end = uint64_t(r.pa) + r.data.size();
        if (r.data.empty() || (r.pa & 0xFFFu) || (r.data.size() & 0xFFFu) || end > ram_size || end > system_lo) {
            xlog::print(xlog::Level::warning, "[boot] persisted memory %08X+%zX dropped (not this machine's RAM)\n",
                        r.pa, r.data.size());
            continue;
        }
        keep.push_back(&r);
    }
    return keep;
}

// Where the XBE image's pages go: just below `top`, 64 KB aligned, clear of
// the persisted ranges (the kernel allocates the image around them).  0 if
// there is no room above `floor`.
inline uint32_t place_image_pages(uint32_t top, uint32_t size, uint32_t floor,
                                  const std::vector<const PersistedRange*>& keep) {
    uint32_t at = (top - size) & ~0xFFFFu;
    for (bool moved = true; moved;) {
        moved = false;
        for (const PersistedRange* r : keep) {
            const uint32_t end = r->pa + uint32_t(r->data.size());
            if (at < end && r->pa < at + size) {
                if (r->pa < size + floor) return 0;
                at = (r->pa - size) & ~0xFFFFu;
                moved = true;
            }
        }
    }
    return at >= floor ? at : 0;
}

// Take [pa, pa + size) out of the allocator's free memory and record it as
// one allocation (MmFreeContiguousMemory / MmQueryAllocationSize know it).
inline void claim_physical(xbe::XbeHeap& heap, uint32_t pa, uint32_t size) {
    for (uint32_t p = pa >> 12; p < (uint64_t(pa) + size + 0xFFFu) >> 12 && p < heap.pages.size(); ++p)
        if (heap.pages.is_free(p)) heap.pages.take_free(p, xbe::PhysPages::CONTIG);
    heap.alloc_sizes[pa] = size;
    heap.block_sizes[pa] = size;
}

// The XBE image's pages at boot (XbeHeap::ImagePages), as the kernel's
// loader leaves them: paged, the headers and the preloaded sections get RAM
// now and their bytes from `bytes` (the image as the loader wrote it, from
// its base).  False without RAM.
inline bool load_image_pages(XboxSystem& sys, uint32_t lo, uint32_t size, const std::vector<uint8_t>& xbe,
                             const std::vector<uint8_t>& bytes) {
    xbe::XbeHeap& heap = sys.hle_heap;
    xbe::image_pages_init(heap, *sys.exec, lo, size);
    uint32_t base, headers, count, sections;
    memcpy(&base, xbe.data() + 0x104, 4);
    memcpy(&headers, xbe.data() + 0x108, 4);
    memcpy(&count, xbe.data() + 0x11C, 4);
    memcpy(&sections, xbe.data() + 0x120, 4);
    std::vector<xbe::ImageRange> ranges{{base, headers}};
    const uint64_t sh = uint64_t(sections) - base;   // section headers, 0x38 bytes each
    for (uint32_t i = 0; i < count && sh + 0x38ull * (i + 1) <= xbe.size(); ++i) {
        uint32_t flags, va, vsize;
        memcpy(&flags, xbe.data() + sh + 0x38ull * i, 4);
        memcpy(&va, xbe.data() + sh + 0x38ull * i + 4, 4);
        memcpy(&vsize, xbe.data() + sh + 0x38ull * i + 8, 4);
        if (flags & xbe::SECTION_PRELOAD) ranges.push_back({va, vsize});
    }
    if (!xbe::image_load(*sys.exec, heap, ranges)) return false;
    const uint32_t g = heap.image.granule;
    for (uint32_t c = 0; c < heap.image.chunk_pa.size(); ++c)
        if (heap.image.chunk_pa[c]) memcpy(sys.exec->phys + heap.image.chunk_pa[c], bytes.data() + size_t(c) * g, g);
    return true;
}

inline bool hle_irq_check(void* user);   // run_step's interrupt timing (below)

// The interrupt controllers' masks, the ACPI block, the LPC bridge's
// register 0x80 and the SMC's scratch registers as the boot leaves them
// when a title starts (measured on a console, kernel 1.0.5838.1: Emusyne
// hardware research, raddad772, sy_pm, sy_pci, sy_smbus and mk_e9).  The HLE calls the ISRs itself (hle_irq_check), so the
// masks only change what a title reads; GPE0_STS bit 6 is not the SMC's
// EXTSMI and raises no SCI.  The trigger modes: level for IRQ 1, 3, 11 and
// 12 (USB0, GPU, SMBus, SCI).  The GPIO registers 0x80C0-0x80D9 (pin set-up,
// meanings unknown; 0x80C0 bit 5 is the encoder's field and follows the
// vblanks).
inline void hle_launch_pic_acpi(XboxHardware& hw) {
    hw.pic.master.imr = 0xF0;
    hw.pic.slave.imr  = 0xA6;
    hw.pic.master.write_elcr(0x0A);
    hw.pic.slave.write_elcr(0x18);
    static constexpr uint32_t LPC_0x80_LAUNCH = 0x04000802;   // bit 1: the MCPX ROM hidden (pci.hpp)
    memcpy(hw.pci.config[0][1][0] + 0x80, &LPC_0x80_LAUNCH, 4);
    AcpiState& a = hw.acpi;
    a.pm1a_sts = 0x0100;
    a.pm1a_en  = 0x0001;
    a.pm1a_cnt = 0x0001;
    a.gpe0_sts = 0x0040;
    a.gpe0_en  = AcpiState::GPE0_EXTSMI;
    a.other[0x26] = 0x01;
    a.other[0x28] = 0x01;
    a.other[0x40] = 0x04;
    a.other[0x41] = 0x04;
    a.other[0x46] = 0x01;
    a.other[0x49] = 0x08;
    static constexpr uint8_t GPIO_LAUNCH[26] = {0x41, 0x68, 0x68, 0x68, 0x48, 0x60, 0x28, 0x28, 0x28,
                                                0x48, 0x48, 0x65, 0x60, 0x68, 0x48, 0x48, 0x48, 0x60,
                                                0x68, 0x44, 0x68, 0x68, 0x44, 0x00, 0x44, 0x60};
    memcpy(a.gpio, GPIO_LAUNCH, sizeof GPIO_LAUNCH);
    // The SMC's scratch registers: 0x0F (the 0x0E scratch) reads 01h and
    // the kernel's flags (0x1B) 04h, which Cxbx-Reloaded names the short
    // boot animation (Emusyne hardware research, sy_smbus).
    hw.smbus.smc.scratch        = 0x01;
    hw.smbus.smc.kernel_scratch = 0x04;
    a.update_sci();
}

inline bool load_user_public_key(const BootConfig& cfg, bios_pubkey::Blob& out, std::string& how);

// The XBE public key for a kernel to export: the user's BIOS key
// (load_user_public_key); else, only with XERMU_STUB_PUBKEY=1 (tests), the
// test stub key (stub_pubkey.hpp, Xermu's own, not a console key), with
// `stub` set.  False: neither (`how` says why the BIOS gave none).
inline bool load_kernel_public_key(const BootConfig& cfg, bios_pubkey::Blob& out, std::string& how, bool& stub) {
    stub = false;
    if (load_user_public_key(cfg, out, how)) return true;
    if (!stub_pubkey::wanted()) return false;
    out = stub_pubkey::blob();
    stub = true;
    return true;
}

// XePublicKeyData: the XBE signing public key from the user's own BIOS when
// one is given (load_kernel_public_key; the test stub key on request), else
// the key blob header with a zero modulus (Xermu ships no Microsoft key;
// XcVerifyPKCS1Signature accepts signatures for a zero modulus, as the HLE
// always did).
template <typename Say>
inline void load_public_key(XboxSystem& sys, const BootConfig& cfg, Say&& say) {
    uint8_t* kd = xbe::pptr(*sys.exec, xbe::KDATA_XePublicKeyData());
    memset(kd, 0, bios_pubkey::BLOB_SIZE);
    memcpy(kd, bios_pubkey::expected_header(), bios_pubkey::HEADER_SIZE);
    bios_pubkey::Blob key;
    std::string how;
    bool stub;
    if (load_kernel_public_key(cfg, key, how, stub)) {
        memcpy(kd, key.data(), key.size());
        say(stub ? "[boot] XePublicKeyData: the test stub key (XERMU_STUB_PUBKEY), not a console key"
                 : ("[boot] XePublicKeyData from the user's BIOS: " + how).c_str());
    } else if (how != "no BIOS image given") {
        say(("[boot] XBE public key not found: " + how).c_str());
    }
}

// The console's certificate key, for the title keys: the user's key file
// (cert_keys::load_user_cert_key: cert_key_path, else the second half of a
// 32-byte `eeprom_key_path`) first, else, only when the user opted in
// (cert_key_from_bios, XERMU_CERT_KEY_BIOS=1), the one in the user's own BIOS
// (bios_cert_key.hpp; cert_bios_path, else the BIOS the public key is taken
// from: key_bios_path, else XERMU_KEY_BIOS, else bios_path; its 2BL
// decrypted with their MCPX ROM's or RC4 key file's key, the EEPROM key
// beside it checked against their EEPROM when one is given), else zero.
// Not opted in, no BIOS is read for it.  Says only where it came from,
// "[boot] certificate key: from file|from BIOS|zero", and why a given file
// or BIOS was not used; never the key.
template <typename Say>
inline void load_cert_key(const BootConfig& cfg, const std::string& eeprom_key_path, uint8_t key[cert_keys::KEY_SIZE],
                          const char* tag, Say&& say) {
    memset(key, 0, cert_keys::KEY_SIZE);
    std::string how;
    const char* from = "zero";
    if (cert_keys::load_user_cert_key(cfg.cert_key_path, eeprom_key_path, key, how)) {
        from = "from file";
    } else {
        if (how != "no certificate key given") say((std::string(tag) + " certificate key file not used: " + how).c_str());
        memset(key, 0, cert_keys::KEY_SIZE);
        const char* optenv = getenv("XERMU_CERT_KEY_BIOS");
        const bool opted_in = cfg.cert_key_from_bios || (optenv && !strcmp(optenv, "1"));
        const char* env = getenv("XERMU_KEY_BIOS");
        const std::string bios = !opted_in                    ? std::string()
                                 : !cfg.cert_bios_path.empty() ? cfg.cert_bios_path
                                 : !cfg.key_bios_path.empty()  ? cfg.key_bios_path
                                 : env && *env                 ? std::string(env)
                                                               : cfg.bios_path;
        if (opted_in && bios.empty()) say((std::string(tag) + " certificate key not taken from a BIOS: none given").c_str());
        if (!bios.empty()) {
            // The user's EEPROM, when given: the EEPROM key beside the
            // certificate key must verify it.
            const char* eenv = getenv("XERMU_EEPROM");
            const std::string ee_path = !cfg.eeprom_path.empty() ? cfg.eeprom_path : eenv ? std::string(eenv) : "";
            XboxEeprom ee;
            std::string err;
            const bool have_ee = !ee_path.empty() && ee.load(ee_path, err);
            std::string why;
            const std::string& mcpx = !cfg.cert_mcpx_path.empty() ? cfg.cert_mcpx_path : cfg.mcpx_path;
            const std::string& rc4 = !cfg.cert_rc4_key_path.empty() ? cfg.cert_rc4_key_path : cfg.rc4_key_path;
            if (bios_cert_key::load(bios, mcpx, rc4, have_ee ? &ee : nullptr, key, why) == bios_cert_key::Result::Found) {
                from = "from BIOS";
            } else {
                bios_cert_key::secure_wipe(key, cert_keys::KEY_SIZE);
                say((std::string(tag) + " certificate key not taken from the BIOS: " + why).c_str());
            }
        }
    }
    say((std::string(tag) + " certificate key: " + from).c_str());
}

// XboxLANKey, XboxSignatureKey and XboxAlternateSignatureKeys: the title
// certificate's keys under the console's certificate key (load_cert_key),
// else under a zero key (cert_keys.hpp), as the kernel derives them when it
// loads the XBE.
template <typename Say>
inline void load_title_keys(XboxSystem& sys, const BootConfig& cfg, const std::vector<uint8_t>& xbe_file, Say&& say) {
    uint8_t key[cert_keys::KEY_SIZE] = {};
    load_cert_key(cfg, cfg.eeprom_key_path, key, "[boot]", say);
    uint32_t base = 0, cert_va = 0;
    if (xbe_file.size() >= 0x11C) {
        memcpy(&base, xbe_file.data() + 0x104, 4);
        memcpy(&cert_va, xbe_file.data() + 0x118, 4);
    }
    cert_keys::TitleKeys k;
    const uint32_t off = cert_va - base;
    if (cert_va >= base && off < xbe_file.size() &&
        cert_keys::derive(key, xbe_file.data() + off, xbe_file.size() - off, k)) {
        memcpy(xbe::pptr(*sys.exec, xbe::KDATA_XboxLANKey()), k.lan, sizeof k.lan);
        memcpy(xbe::pptr(*sys.exec, xbe::KDATA_XboxSignatureKey()), k.signature, sizeof k.signature);
        memcpy(xbe::pptr(*sys.exec, xbe::KDATA_XboxAltSigKeys()), k.alternate, sizeof k.alternate);
    }
    bios_cert_key::secure_wipe(&k, sizeof k);
    bios_cert_key::secure_wipe(key, sizeof key);
    // XboxEEPROMKey: zero for a title whose certificate game region (+0xA0)
    // lacks the manufacturing bit (measured on the retail kernel under LLE),
    // else the user's EEPROM key if one is given.
    constexpr uint32_t GAME_REGION_MANUFACTURING = 0x80000000u;
    uint32_t region = 0;
    if (cert_va >= base && off + 0xA4 <= xbe_file.size()) memcpy(&region, xbe_file.data() + off + 0xA0, 4);
    uint8_t* eeprom_key = xbe::pptr(*sys.exec, xbe::KDATA_XboxEEPROMKey());
    memset(eeprom_key, 0, XboxEeprom::KEY_SIZE);
    const char* env = getenv("XERMU_EEPROM_KEY");
    const std::string key_path = !cfg.eeprom_key_path.empty() ? cfg.eeprom_key_path : env ? env : "";
    std::string err;
    if ((region & GAME_REGION_MANUFACTURING) && !key_path.empty() && XboxEeprom::load_key(key_path, key, err))
        memcpy(eeprom_key, key, XboxEeprom::KEY_SIZE);
    bios_cert_key::secure_wipe(key, sizeof key);
}

// The board this boot shows (resolve_board), logged with where it came
// from: `bios_kernel` the real BIOS's kernel build, `xdk` the title's, `own`
// the kernel's own build (0: unknown).  A relaunch keeps the first image's.
template <typename Say>
BoardChoice choose_board(const BootConfig& cfg, uint16_t bios_kernel, uint16_t xdk, uint16_t own, Say&& say,
                         uint8_t boot_rom = 0) {
    if (cfg.board_carried) return cfg.options.board;
    const BoardChoice c = resolve_board(cfg.board, bios_kernel, xdk, own, boot_rom);
    char from[64] = "no hint";
    switch (c.source) {
    case BoardSource::Manual: snprintf(from, sizeof from, "set"); break;
    case BoardSource::Bios: snprintf(from, sizeof from, "BIOS kernel %u", bios_kernel); break;
    case BoardSource::BootRom: snprintf(from, sizeof from, "MCPX %s boot ROM", boot_rom == 10 ? "1.0" : "1.1"); break;
    case BoardSource::Title: snprintf(from, sizeof from, "title XDK %u -> kernel %u", xdk, c.kernel_build); break;
    case BoardSource::Kernel: snprintf(from, sizeof from, "kernel %u", own); break;
    case BoardSource::Default: break;
    }
    const BoardProfile& b = board_profile(c.board);
    char msg[320];
    snprintf(msg, sizeof msg, "[board] %s -> %s board%s%s", from, b.key, b.missing ? "; partly supported: " : "",
             b.missing ? b.missing : "");
    say(msg);
    if (bios_kernel && xdk > bios_kernel) {
        snprintf(msg, sizeof msg, "[board] note: the title's XDK %u is newer than the BIOS kernel %u", xdk, bios_kernel);
        say(msg);
    }
    return c;
}

// The XDK build of the XBE a guest-kernel boot runs (xbe_kernel_build):
// cfg.xbe_path's, else the disc's default.xbe; 0 when unknown.
// `xiso` stays open after: a disc in an archive then keeps what was decoded
// of it for the drive that attaches it next (attach_dvd_image).
inline uint16_t boot_xdk_build(const BootConfig& cfg, xbe::XisoImage& xiso) {
    if (!cfg.xbe_path.empty()) {
        const std::vector<uint8_t> d = read_file_to_vec(cfg.xbe_path);
        return xbe_kernel_build(d.data(), d.size());
    }
    std::string disc = cfg.dvd_path.empty() ? cfg.xiso_path : cfg.dvd_path;
    std::string name = "/default.xbe";
    if (const std::string dir = archive_xbe_folder(disc); !dir.empty()) {
        name = "/" + vfs::filename(disc);
        disc = dir;
    }
    xbe::XisoImage::Entry e;
    std::string err;
    if (disc.empty() || !xiso.open(disc, err) || !xiso.lookup(name, e) || e.dir) return 0;
    std::vector<uint8_t> head(size_t(e.size < 0x10000 ? e.size : 0x10000));
    head.resize(xiso.read(e, 0, head.data(), head.size()));
    return xbe_kernel_build(head.data(), head.size());
}

// Where the title's main thread starts: its entry point, or the blob of
// the trainer picked for it (game_trainer) in memory of its own, kept for
// good (the allocator's, as the trainer's own loader would take it).
template <class Say>
inline uint32_t hle_title_start(XboxSystem& sys, const xbe::patches::Planner& planner, const std::vector<uint8_t>& xbe_data,
                                Say&& say) {
    std::vector<uint8_t> blob = game_trainer(planner, xbe_data, sys.xbe_info.entry_point, say);
    if (blob.empty()) return sys.xbe_info.entry_point;
    sys.state_id.patches += (sys.state_id.patches.empty() ? "" : ", ") + std::string("trainer ") +
                            sha1_detail::sha1_hex(blob.data(), blob.size());
    blob.resize((blob.size() + 0xFFFu) & ~0xFFFu, 0);
    const uint32_t pa = sys.hle_heap.alloc(uint32_t(blob.size()));
    if (!pa) {
        say("[trainer] no memory for the trainer: not loaded");
        return sys.xbe_info.entry_point;
    }
    sys.exec->load_guest(pa, blob.data(), blob.size());
    return sys.hle_heap.contiguous_va(pa, uint32_t(blob.size()));
}

bool boot_hle(XboxSystem& sys, const BootConfig& cfg,
                     std::function<void(const char*)> log = nullptr);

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

// The MCPX 1.0's 2BL (xboxdevwiki, Boot Process; checked on images): after
// the X-codes it RC4-decrypts the 24 KB below the flash's top 512 bytes
// (0xFFFF9E00) to 0x90000.  A good decryption has BL2_MAGIC at +0x5FE4; the
// ROM then jumps to the address in the 2BL's first dword.  Otherwise it hides
// its ROM and execution runs on from the top of the flash (the open-BIOS path).
static constexpr uint32_t BL2_LOAD_ADDR  = 0x00090000u;
static constexpr uint32_t BL2_SIZE       = 0x6000u;
static constexpr uint32_t BL2_FLASH_END  = 0x200u;       // the 2BL ends 512 bytes below the flash's top
static constexpr uint32_t BL2_MAGIC_OFF  = 0x5FE4u;
static constexpr uint32_t BL2_MAGIC      = 0x7854794Au;
static constexpr uint32_t MCPX_KEY_OFF   = 0x1A5u;        // RC4 key offset in MCPX 1.0 ROM
static constexpr uint32_t MCPX_KEY_LEN   = 16u;           // RC4 key length

// Decrypt the flash's 2BL with `key` into `out` (BL2_SIZE bytes); true when
// the result carries the 2BL magic, as the MCPX checks it.
inline bool decrypt_2bl(const uint8_t* flash, uint32_t flash_size, const uint8_t* key, uint8_t* out) {
    memcpy(out, flash + flash_size - BL2_FLASH_END - BL2_SIZE, BL2_SIZE);
    rc4_crypt(key, MCPX_KEY_LEN, out, BL2_SIZE);
    uint32_t magic;
    memcpy(&magic, out + BL2_MAGIC_OFF, 4);
    return magic == BL2_MAGIC;
}

// The XBE signing public key from the user's own BIOS (cfg.key_bios_path,
// else XERMU_KEY_BIOS, else cfg.bios_path), for a kernel to export as
// XePublicKeyData.  Tries the RC4 keys the user supplied (rc4_key_path,
// inner_key_path, the key in their MCPX ROM) and the image's own inner
// key.  False with no BIOS or no key found; `how` says which.
inline bool load_user_public_key(const BootConfig& cfg, bios_pubkey::Blob& out, std::string& how) {
    const char* env = getenv("XERMU_KEY_BIOS");
    const std::string bios = !cfg.key_bios_path.empty() ? cfg.key_bios_path
                             : env && *env           ? std::string(env)
                                                     : cfg.bios_path;
    if (bios.empty()) {
        how = "no BIOS image given";
        return false;
    }
    std::vector<bios_pubkey::Rc4Key> keys;
    if (!cfg.mcpx_path.empty()) {
        const std::vector<uint8_t> mcpx = read_file_to_vec(cfg.mcpx_path);
        if (mcpx.size() >= MCPX_KEY_OFF + MCPX_KEY_LEN) {
            bios_pubkey::Rc4Key k;
            memcpy(k.data(), mcpx.data() + MCPX_KEY_OFF, MCPX_KEY_LEN);
            keys.push_back(k);
        }
    }
    return bios_pubkey::load_from_bios(bios, {cfg.rc4_key_path, cfg.inner_key_path}, out, how, keys);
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
// The built-in EEPROM's security section, encrypted with the running
// kernel's own EEPROM key (export XboxEEPROMKey, ordinal 321, of the image
// the 2BL put at PA 0x10000) when the kernel first reads the EEPROM: a
// kernel rejects a section its key does not decrypt.  The key is read from
// guest RAM at run time, never stored or logged.
inline void lle_eeprom_before_read(void* user) {
    XboxSystem& sys = *static_cast<XboxSystem*>(user);
    constexpr uint32_t KERNEL_PA = 0x10000, ORD_EEPROM_KEY = 321;
    Executor& exec = *sys.exec;
    const uint32_t ram = exec.ctx.ram_size;
    // The export's address, based at the image's PA.
    const uint32_t pa = ram > KERNEL_PA + 0x1000 ? pe::resolve_export_by_ordinal(exec.phys, KERNEL_PA, ORD_EEPROM_KEY) : 0;
    if (pa < KERNEL_PA || pa > ram - XboxEeprom::KEY_SIZE) {
        // Not loaded yet: a 2BL reads the EEPROM itself (the 1.1-era ones
        // do). Stays armed for the kernel's first read.
        xlog::print(xlog::Level::debug, "[boot] EEPROM read before the kernel's EEPROM key export is in RAM\n");
        sys.hw->smbus.eeprom_before_read = lle_eeprom_before_read;
        return;
    }
    XboxEeprom::encrypt_security(sys.hw->smbus.eeprom.data, exec.phys + pa);
    xlog::print(xlog::Level::info, "[boot] EEPROM security section encrypted with the kernel's EEPROM key\n");
}

// boot_lle — load BIOS (+ optional MCPX) and enter via reset vector.
// Returns false on error; fills sys.entry_eip on success.
// ---------------------------------------------------------------------------
// Put cfg.dvd_path, else the title's disc (cfg.xiso_path: an archived title
// too), in the DVD drive (primary IDE slave): a disc image, a disc in an
// archive, or a game folder (systems::xbox::media::open_disc), its files
// read in place.  False if there is none.
template <typename Say>
inline bool attach_dvd_image(XboxSystem& sys, const BootConfig& cfg, Say&& say, vfs::FilePtr* served = nullptr) {
    const std::string& path = cfg.dvd_path.empty() ? cfg.xiso_path : cfg.dvd_path;
    if (path.empty()) return true;
    AtaDevice& dvd = sys.hw->ide.dvd;
    char msg[1024];
    systems::xbox::media::Disc disc;
    std::string err;
    if (!systems::xbox::media::open_disc(path, disc, err)) {
        snprintf(msg, sizeof msg, "[boot] cannot open the DVD image %s: %s", path.c_str(), err.c_str());
        say(msg);
        return false;
    }
    // Enabled game patches for the disc's XBEs, served over the image
    // (game_patch_boot.hpp): a guest kernel reads them through ATAPI.
    vfs::FilePtr image = patch_disc_image(disc.image, say, &sys.patch_video_modes);
    if (served) *served = image;
    const vfs::FilePtr inserted = image;
    dvd.insert_disc(std::move(image));
    {   // The disc, for the save-state key: its size and volume descriptor.
        uint8_t vd[2048] = {};
        inserted->read(dvd.image_offset + 32ull * sizeof vd, vd, sizeof vd);
        sys.state_id.disc = std::to_string(dvd.disc_sectors()) + " sectors, volume descriptor " +
                            sha1_detail::sha1_hex(vd, sizeof vd);
    }
    snprintf(msg, sizeof msg, "[boot] DVD drive: %s%s%s (%s, %u sectors)", path.c_str(),
             disc.source != path ? " -> " : "", disc.source != path ? disc.source.c_str() : "",
             disc.built ? "Xbox disc built from the folder"
             : dvd.xbox_disc ? (dvd.image_offset ? "Xbox disc, full dump" : "Xbox disc") : "not an Xbox disc",
             dvd.disc_sectors());
    say(msg);
    return true;
}

bool boot_lle(XboxSystem& sys, const BootConfig& cfg,
                     std::function<void(const char*)> log = nullptr);

// ---------------------------------------------------------------------------
// run_step — run the executor for a batch of steps with cooperative
// round-robin thread scheduling.
//
// Each call runs the current thread until it yields (spin/wait), hits
// max_steps, or terminates.  On yield, the context is saved and the next
// alive thread is resumed.  Pending threads from PsCreateSystemThread are
// promoted to live thread slots.
// ---------------------------------------------------------------------------
// A queued thread (ps_create_thread) becomes a live thread slot, with the
// environment the kernel builds for it (ps_start_thread).
inline void materialize_thread(XboxSystem& sys, const xbe::PendingThread& t) {
    const xbe::ThreadStart start = xbe::ps_start_thread(sys.hle_heap, *sys.exec, t, sys.xbe_info.tls_addr);
    ThreadSlot slot;
    memset(slot.gp, 0, sizeof(slot.gp));
    slot.gp[GP_ESP] = start.esp;
    slot.eip     = start.eip;
    slot.handle  = t.handle;
    slot.eflags  = 0x0000'0202u;
    slot.fs_base = start.fs_base;
    slot.stack   = t.stack;
    slot.alive   = true;
    sys.threads.push_back(slot);

    xlog::print(xlog::Level::info, "[sched] Thread %d created: routine=%08X ctx=%08X esp=%08X fs=%08X\n",
            (int)sys.threads.size() - 1, t.start_routine, t.start_context, start.esp, start.fs_base);
}

// Whether the device interrupt of bus level `level` is pending: the NV2A
// (3), the APU (5), the USB host controllers (1, 9), the AC'97 controller (6)
// and the NIC (4).
inline bool hle_line_pending(const XboxSystem& sys, uint32_t level) {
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
}
// The pending lines among those with a connected ISR.
inline uint32_t hle_pending_lines(const XboxSystem& sys) {
    uint32_t lines = 0;
    for (const auto& [level, isr] : sys.hle_heap.isrs)
        if (level < 32 && hle_line_pending(sys, level)) lines |= 1u << level;
    return lines;
}

// Executor::irq_check under HLE (there is no IDT: run_step calls the ISRs).
// Once per device tick, a line with a connected ISR that has newly become
// pending ends the current run, so the next scheduler step calls the ISR
// within a device tick (1024 instructions) of the interrupt, as hardware
// takes it, instead of up to a whole step (a million instructions) later.
// The lines are looked at in device time, so the runs end at the same points
// with and without device threads.  Never delivers anything itself.
inline bool hle_irq_check(void* user) {
    auto& sys = *static_cast<XboxSystem*>(user);
    const uint64_t now = sys.hw->device_time;
    if (sys.in_isr_phase || now == sys.irq_checked_at) return false;
    sys.irq_checked_at = now;
    // A kernel timer that came due: the clock interrupt (each millisecond on
    // hardware) expires it and runs its DPC now, not at the end of the
    // thread's run.  run_step fires it at the start of the next step; the
    // thread keeps the processor unless that readies one of higher priority
    // (the clock interrupt preempts no thread of its own priority).
    // At DISPATCH_LEVEL or above the timer's DPC waits until the thread
    // lowers its IRQL (the DISPATCH interrupt pending: KfLowerIrql then
    // ends the run), and a device interrupt at or below the thread's IRQL
    // until it lowers it below the interrupt's.
    Executor& exec = *sys.exec;
    const uint8_t irql = xbe::hle_irql(exec, exec.ctx.fs_base);
    if (sys.hle_heap.timer_due(sys.hle_heap.interrupt_time())) {
        if (irql >= 2) {
            xbe::hle_set_irql_pending(exec, xbe::hle_irql_pending(exec) | 4u);
        } else {
            sys.timer_exit = true;
            exec.request_exit();
            return false;
        }
    }
    // The running thread's quantum ended: the clock interrupt passes the
    // processor on (run_step, hle_charge_quantum).
    if (now >= sys.run_end_at && irql < 2) {
        sys.run_end_at = ~0ull;
        exec.request_exit();
        return false;
    }
    if (sys.hle_heap.isrs.empty()) return false;
    const uint32_t lines = hle_pending_lines(sys);
    if (const uint32_t rose = lines & ~sys.irq_lines_seen) {
        uint32_t held = 0;
        bool take = false;
        for (const auto& [level, isr] : sys.hle_heap.isrs) {
            if (level >= 32 || !(rose & (1u << level))) continue;
            const uint8_t isr_irql = xbe::hle_isr_irql(exec, isr.object, level);
            if (isr_irql > irql) take = true;
            else held |= 1u << isr_irql;
        }
        if (held) xbe::hle_set_irql_pending(exec, xbe::hle_irql_pending(exec) | held);
        if (take) exec.request_exit();
    }
    sys.irq_lines_seen = lines;
    return false;
}

// The key of thread `i`'s priority entries (hle_priority_of): its current
// priority (KeSetPriorityThread's, a wait's boost) or else the process's
// normal priority (8) plus KeSetBasePriorityThread's increment, saturated
// to 15 / 1 at +-16 and kept within 1-15 as NT keeps a thread of the
// variable class.
inline uint32_t hle_priority_key(const XboxSystem& sys, int i) {
    const auto& heap = sys.hle_heap;
    const uint32_t fs = sys.threads[i].fs_base;
    uint32_t kthread = 0;
    const uint32_t fs_pa = xbe::hle_ram_pa(sys.exec->ctx, fs + xboxkrnl::kpcr::CURRENT_THREAD);
    if (fs && fs_pa + 4 <= sys.exec->ram_size) memcpy(&kthread, sys.exec->phys + fs_pa, 4);
    // The priority calls name the thread by its object or by the KPCR's
    // current thread (hle_thread_key).  The object stays the thread's after
    // the title closes its handle (Panzer Dragoon Orta closes its main
    // thread's, then raises that thread to time critical).
    uint32_t keys[2] = {kthread ? xbe::hle_ram_pa(sys.exec->ctx, kthread) : 0u, 0u};
    if (const uint32_t h = sys.threads[i].handle)
        if (auto it = heap.thread_objects.find(h); it != heap.thread_objects.end()) keys[1] = xbe::hle_ram_pa(sys.exec->ctx, it->second);
    for (const uint32_t pa : {keys[1], keys[0]})
        if (pa && (heap.thread_abs_priority.count(pa) || heap.thread_priority.count(pa))) return pa;
    return keys[1] ? keys[1] : keys[0];
}
// The priority a wait satisfied with `increment` boosts a thread of
// priorities `p` to (KiUnwaitThread): base + increment, up to 15, unless it
// is higher already, real-time, or its boosts are disabled.
inline int hle_boosted_priority(const XboxSystem& sys, uint32_t key, const xbe::HlePriority& p, int32_t increment) {
    if (increment <= 0 || p.priority >= 16) return p.priority;
    if (auto d = sys.hle_heap.thread_disable_boost.find(key); d != sys.hle_heap.thread_disable_boost.end() && d->second)
        return p.priority;
    return std::max(p.priority, std::min(p.base + increment, 15));
}
// A thread whose wait a signal satisfied competes with its boost from then
// on (it is readied), before its wait completes in its next step.
inline int hle_thread_priority(const XboxSystem& sys, int i) {
    const uint32_t key = hle_priority_key(sys, i);
    const xbe::HlePriority p = xbe::hle_priority_of(sys.hle_heap, key);
    const auto& inc = sys.hle_heap.unwait_increment;
    if (!inc.empty())
        if (auto it = inc.find(sys.threads[i].fs_base); it != inc.end()) return hle_boosted_priority(sys, key, p, it->second);
    return p.priority;
}

// Thread `i`'s current priority (`key`: hle_priority_key's) set to `prio`,
// as KeSetPriorityThread sets it (at the base: no entry, the priority then
// moves with the base), and its KTHREADs' priority fields.
inline void hle_set_thread_priority(XboxSystem& sys, int i, uint32_t key, int prio) {
    auto& heap = sys.hle_heap;
    if (prio == xbe::hle_priority_of(heap, key).base) heap.thread_abs_priority.erase(key);
    else heap.thread_abs_priority[key] = (uint32_t)prio;
    const uint32_t fs = sys.threads[i].fs_base, fs_pa = xbe::hle_ram_pa(sys.exec->ctx, fs + xboxkrnl::kpcr::CURRENT_THREAD);
    uint32_t kthread = 0;
    if (fs && fs_pa + 4 <= sys.exec->ram_size) memcpy(&kthread, sys.exec->phys + fs_pa, 4);
    if (kthread) xbe::hle_store_thread_priority(*sys.exec, heap, kthread, key);
}

// A blocked thread that resumes with its wait satisfied by a signal
// (thread `i`, about to run): boosted to base + the signal's increment
// (hle_boosted_priority) before it runs, so it reads its new priority.
inline bool hle_thread_ready(const XboxSystem& sys, int i);   // below
inline void hle_apply_unwait_boost(XboxSystem& sys, int i) {
    auto& inc = sys.hle_heap.unwait_increment;
    if (inc.empty() || !hle_thread_ready(sys, i)) return;
    const auto it = inc.find(sys.threads[i].fs_base);
    if (it == inc.end()) return;
    const int32_t increment = it->second;
    inc.erase(it);
    const uint32_t key = hle_priority_key(sys, i);
    const xbe::HlePriority p = xbe::hle_priority_of(sys.hle_heap, key);
    if (const int prio = hle_boosted_priority(sys, key, p, increment); key && prio != p.priority)
        hle_set_thread_priority(sys, i, key, prio);
}

// Thread `i`'s quantum and priority after a step that ran `ran` device
// ticks and completed `waits` waits (the first of them one it was blocked
// in when `unwaited`), as NT's.  The quantum: 20 ms of running
// (ThreadQuantum 60, three per 1 ms clock tick), less 3 ms per wait
// (KiUnwaitThread, KiAdjustQuantumThread), and a fresh one on a wait at a
// real-time priority or a time-critical base.  When the wait it was
// blocked in spends the quantum a fresh one starts and a boost
// (hle_apply_unwait_boost) goes down a level.  At the end of a quantum a
// priority above the base, below the real-time ones, decays one level
// (KiQuantumEnd).  Returns whether a quantum ended in the running thread
// (its turn then passes).  Measured on the Complex 4627 kernel under
// Xermu: 20 ms slices in turn among equal priorities; a KeSetPriorityThread
// raise from 8 to 12 went 12, 11, 10, 9, 8, a level per quantum;
// KeSetEvent's increment boosted the waiter (+1 back to 8 after a quantum).
inline bool hle_charge_quantum(XboxSystem& sys, int i, uint64_t ran, uint32_t waits, bool unwaited) {
    ThreadSlot& t = sys.threads[i];
    auto& heap = sys.hle_heap;
    const uint32_t key = hle_priority_key(sys, i);
    if (key && key == heap.boosted_key) {   // the step's boost gave it a fresh quantum (KeBoostPriorityThread)
        heap.boosted_key = 0;
        t.quantum = HLE_QUANTUM_TICKS;
        return false;
    }
    const xbe::HlePriority p = xbe::hle_priority_of(heap, key);
    int prio = p.priority;
    bool ended = false;
    if (waits && (prio >= 16 || p.base >= 14)) {
        t.quantum = HLE_QUANTUM_TICKS;
    } else if (waits) {
        if (unwaited) {
            t.quantum -= HLE_WAIT_QUANTUM_TICKS;
            if (t.quantum <= 0) {
                t.quantum = HLE_QUANTUM_TICKS;
                if (prio > p.base) --prio;
            }
            --waits;
        }
        t.quantum -= (int64_t)waits * HLE_WAIT_QUANTUM_TICKS;
    }
    t.quantum -= (int64_t)ran;
    if (t.quantum <= 0) {
        t.quantum = HLE_QUANTUM_TICKS;
        if (prio < 16 && prio > p.base) --prio;
        ended = true;
    }
    if (key && prio != p.priority) hle_set_thread_priority(sys, i, key, prio);
    return ended;
}

// NtYieldExecution by thread `i`: with another thread ready, a fresh
// quantum and one step of a priority above the base back, as at a
// quantum's end (true); nothing ready leaves both alone (kernel test suite
// 238 on the retail kernel: a set 10 on base 8 reads 9 after a yield with a
// thread ready, 10 after one with none).
inline bool hle_yield_quantum(XboxSystem& sys, int i) {
    bool other = false;
    for (int k = 0; k < (int)sys.threads.size() && !other; ++k) other = k != i && hle_thread_ready(sys, k);
    for (const xbe::PendingThread& t : sys.hle_heap.pending_threads)   // created, not yet started
        if (auto s = sys.hle_heap.thread_suspend.find(t.handle); s == sys.hle_heap.thread_suspend.end() || !s->second) other = true;
    if (!other) return false;
    sys.threads[i].quantum = HLE_QUANTUM_TICKS;
    const uint32_t key = hle_priority_key(sys, i);
    const xbe::HlePriority p = xbe::hle_priority_of(sys.hle_heap, key);
    if (key && p.priority < 16 && p.priority > p.base) hle_set_thread_priority(sys, i, key, p.priority - 1);
    return true;
}

// The waits that end thread `i`'s quantum while another thread of its
// priority or above is ready (XbeHeap::wait_budget), else no limit (nor
// for a thread whose waits charge nothing, see hle_charge_quantum).
inline uint32_t hle_wait_budget(const XboxSystem& sys, int i) {
    const int prio = hle_thread_priority(sys, i);
    if (prio >= 16 || xbe::hle_priority_of(sys.hle_heap, hle_priority_key(sys, i)).base >= 14) return ~0u;
    for (int k = 0; k < (int)sys.threads.size(); ++k)
        if (k != i && hle_thread_ready(sys, k) && hle_thread_priority(sys, k) >= prio)
            return (uint32_t)std::max<int64_t>((sys.threads[i].quantum + HLE_WAIT_QUANTUM_TICKS - 1) / HLE_WAIT_QUANTUM_TICKS, 1);
    return ~0u;
}

// Whether thread `i` can make progress: it is not retrying a wait, or
// something it may wait for happened since its wait last failed (an object
// was signaled, an event pulsed, its timeout came, an APC or an alert was
// queued, or the deadlock breaker releases it).
inline bool hle_thread_ready(const XboxSystem& sys, int i) {
    if (!sys.runnable(i)) return false;
    const ThreadSlot& t = sys.threads[i];
    if (!sys.waiting.count(t.fs_base) || t.blocked_gen == ~0ull) return true;
    const auto& heap = sys.hle_heap;
    // A read of the title media: when the drive has its data.
    if (const auto r = heap.io_ready_at.find(t.fs_base); r != heap.io_ready_at.end())
        return sys.hw->device_time >= r->second;
    if (heap.wake_fs == t.fs_base || heap.pulsed.count(t.fs_base)) return true;
    // A user APC or an alert ends only an alertable wait.
    if (t.alertable && heap.alerted.count(t.fs_base)) return true;
    if (auto it = heap.apcs.find(t.fs_base); t.alertable && it != heap.apcs.end() && !it->second.empty()) return true;
    if (heap.kernel_apcs.count(t.fs_base)) return true;   // a kernel APC interrupts its wait
    const auto dl = heap.wait_deadline.find(t.fs_base);
    if (dl != heap.wait_deadline.end()) {
        uint32_t now = 0;
        const uint32_t pa = xbe::KDATA_KeTickCount();
        if (pa + 4 <= sys.exec->ram_size) memcpy(&now, sys.exec->phys + pa, 4);
        if ((int32_t)(now - dl->second) >= 0) return true;
    }
    // The objects it waits on are signaled (XbeHeap::wait_objects_signaled).
    if (const auto on = heap.waiting_on.find(t.fs_base); on != heap.waiting_on.end() && !on->second.empty())
        return heap.wait_objects_signaled(sys.exec->phys, sys.exec->ram_size, t.fs_base);
    // A wait whose objects are not known here (I/O): ready when anything
    // was signaled since it failed, unless it only sleeps.
    return dl == heap.wait_deadline.end() && t.blocked_gen != sys.signal_gen;
}

// Diagnostics (xermu_capture's end of run): each live thread's EIP, the
// kernel call it waits in (an HLE stub: its ordinal, return address and
// first arguments), the objects it waits on (type, signal state) and the
// return addresses on its stack that point into the title's code (the
// slots as run_step saved them after the last step).
inline std::string hle_dump_threads(const XboxSystem& sys) {
    std::string s;
    char b[128];
    auto add = [&](int n) { s.append(b, (size_t)std::clamp(n, 0, (int)sizeof b - 1)); };
    auto rd = [&](uint32_t va) {
        uint32_t v = 0;
        const uint32_t pa = xbe::hle_ram_pa(sys.exec->ctx, va);
        if (pa + 4 <= sys.exec->ram_size) memcpy(&v, sys.exec->phys + pa, 4);
        return v;
    };
    const uint32_t lo = sys.xbe_info.base_address, hi = lo + sys.xbe_info.image_size;
    const uint32_t stubs = xbe::hle_stub_addr(0), stubs_end = xbe::hle_stub_addr(xbe::MAX_KERNEL_ORDINALS);
    for (int i = 0; i < (int)sys.threads.size(); ++i) {
        const ThreadSlot& t = sys.threads[i];
        if (!t.alive) continue;
        const uint32_t esp = t.gp[GP_ESP];
        add(snprintf(b, sizeof b, "[threads] %d handle=%X prio=%d eip=%08X esp=%08X%s", i, t.handle,
                     hle_thread_priority(sys, i), t.eip, esp, sys.waiting.count(t.fs_base) ? " waiting" : ""));
        if (t.eip >= stubs && t.eip < stubs_end)
            add(snprintf(b, sizeof b, " in ordinal %u ret=%08X args=%08X %08X %08X %08X", (t.eip - stubs) / xbe::HLE_STUB_SIZE,
                         rd(esp), rd(esp + 4), rd(esp + 8), rd(esp + 12), rd(esp + 16)));
        if (auto on = sys.hle_heap.waiting_on.find(t.fs_base); on != sys.hle_heap.waiting_on.end())
            for (const uint32_t pa : on->second) {
                uint32_t h[2] = {};
                if (pa + 8 <= sys.exec->ram_size) memcpy(h, sys.exec->phys + pa, 8);
                add(snprintf(b, sizeof b, " obj@%08X type=%u state=%d", pa, h[0] & 0xFF, (int32_t)h[1]));
            }
        add(snprintf(b, sizeof b, "\n[threads] %d stack:", i));
        for (uint32_t a = esp, n = 0; a < esp + 0x800 && n < 12; a += 4)
            if (const uint32_t v = rd(a); v >= lo && v < hi) { add(snprintf(b, sizeof b, " %08X", v)); ++n; }
        s += '\n';
    }
    return s;
}

// The thread the next step runs, as NT schedules: the ready thread of the
// highest priority, in turn with the others of that priority (the first
// after the thread of the last step), so a thread an interrupt's DPC
// released preempts at the step boundary when its priority is higher.  The
// thread of the last step runs on when it may (a GPU wait) and is still of
// the highest priority.  A ready thread of lower priority waits as long as
// threads of higher priority are ready: the Xbox kernel has no balance set
// manager to boost a starved thread (nboxkrnl's and oxkrnl's schedulers
// neither; Panzer Dragoon Orta's movie server, preempted by such a boost in
// the middle of its ring buffer update, stopped on its own consistency
// check).  A blocked thread is let retry its wait every ~50 ms, in case it
// waits for something that is not seen here.  When no thread is ready, the turn
// order of the last step stands (every thread retries; time advances).
inline int hle_choose_thread(XboxSystem& sys) {
    const int n = (int)sys.threads.size();
    if (n <= 1) return sys.current_thread;
    // A thread at DISPATCH_LEVEL or above is not preempted.
    if (sys.last_ran_raised && sys.last_ran >= 0 && sys.last_ran < n && sys.runnable(sys.last_ran))
        return sys.last_ran;
    constexpr uint64_t RETRY_TICKS = 50 * 716;
    const uint64_t now = sys.hw->device_time;
    int retry = -1;
    for (int i = 0; i < n; ++i) {
        if (!sys.runnable(i) || hle_thread_ready(sys, i)) continue;
        if (now - std::min(now, sys.threads[i].last_run) >= RETRY_TICKS &&
            (retry < 0 || sys.threads[i].last_run < sys.threads[retry].last_run))
            retry = i;
    }
    if (retry >= 0) return retry;
    int top = -1;
    for (int i = 0; i < n; ++i)
        if (hle_thread_ready(sys, i)) top = std::max(top, hle_thread_priority(sys, i));
    if (top < 0) return sys.current_thread;
    const int last = sys.last_ran;
    if (sys.last_ran_keeps && last >= 0 && last < n && hle_thread_ready(sys, last) &&
        hle_thread_priority(sys, last) == top)
        return last;
    // A thread a higher one preempted goes on first at its priority, with
    // the rest of its quantum (NT readies it at the head of its queue).
    if (const int p = sys.preempted; p >= 0 && p < n && hle_thread_ready(sys, p) && hle_thread_priority(sys, p) == top)
        return p;
    if (const uint32_t h = sys.hle_heap.resume_handle) {   // NtResumeThread's thread (see there)
        for (int i = 0; i < n; ++i)
            if (sys.threads[i].alive && sys.threads[i].handle == h && hle_thread_ready(sys, i) &&
                hle_thread_priority(sys, i) == top) {
                sys.hle_heap.resume_handle = 0;
                return i;
            }
    }
    const int from = last >= 0 ? last : 0;
    for (int k = 1; k <= n; ++k) {
        const int i = (from + k) % n;
        if (hle_thread_ready(sys, i) && hle_thread_priority(sys, i) == top) return i;
    }
    return sys.current_thread;
}

// The SMC's events under the HLE: its EXTSMI# latched in GPE0_STS (the
// SCI); the kernel's SCI handler acknowledges the status bit, reads the
// SMC's INTERRUPT_REASON (which clears it) and handles the events
// (hle_smc_event).  An answer that raises another event (the eject
// button's TRAY_EJECT) is taken in the same pass.
inline void hle_service_smc(XboxSystem& sys) {
    AcpiState& acpi = sys.hw->acpi;
    for (int n = 0; n < 8 && (acpi.gpe0_sts & AcpiState::GPE0_EXTSMI); ++n) {
        acpi.gpe0_sts &= uint16_t(~AcpiState::GPE0_EXTSMI);
        acpi.update_sci();
        uint32_t reason = 0;
        if (xbe::hle_smbus_transact(&sys.hw->smbus, 0x21, chip::pic16lc_smc::INTERRUPT_REASON, false, false, &reason) != 0) break;
        xbe::hle_smc_event(sys.hle_heap, reason);
    }
}

bool run_step(XboxSystem& sys, uint32_t max_steps = 500'000);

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

bool boot_nboxkrnl_system(XboxSystem& sys, const BootConfig& cfg,
                                 NboxkrnlState& nbox,
                                 std::function<void(const char*)> log = nullptr);

// ---------------------------------------------------------------------------
// auto_boot — try boot methods in priority order:
//   1. nboxkrnl (if nboxkrnl_path + xbe_path present)
//   2. BIOS LLE (if bios_path present)
//   3. HLE      (if xbe_path present)
// Returns the mode that succeeded, or None.
// The caller owns `nbox` and must keep it alive for nboxkrnl mode.
// ---------------------------------------------------------------------------
BootMode auto_boot(XboxSystem& sys, BootConfig& cfg,
                          NboxkrnlState& nbox,
                          std::function<void(const char*)> log = nullptr);

} // namespace systems::xbox
