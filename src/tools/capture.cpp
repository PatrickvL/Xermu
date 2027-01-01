// ---------------------------------------------------------------------------
// capture.cpp — xermu_capture: headless frame capture.
//
// Boots an XBE in HLE mode (or a kernel image, --xkernel), runs it on the
// calling thread with the Vulkan NV2A renderer off-screen (the GPU pusher
// consumes the push buffer), and writes the displayed image — the scanout
// at the native display size — to PNG at chosen scheduler steps.
// Optionally also the framebuffer at PCRTC_START converted on the CPU
// straight from guest RAM, as a cross-check.
//
//   xermu_capture [options] <default.xbe>
//   xermu_capture [options] --xkernel <xboxkrnl.exe> [--dvd <disc.iso>] [<default.xbe>]
//   xermu --headless [options] <default.xbe>   (same code; the capture
//                                              options imply --headless)
//     --out DIR            output directory (default: .)
//     --capture-at A,B,..  scheduler steps to capture at
//     --capture-every K    capture every K steps
//     --capture-every-ms T also at every T guest milliseconds of device
//                          time, as guest_<ms>.png (the same guest times
//                          whatever a step takes, to compare runs)
//     --steps N            steps to run (default: last capture step, or 2000)
//     --step-size N        instructions per scheduler step (default 1000000)
//     --time-limit SEC     stop after SEC seconds of wall time
//     --guest-seconds SEC  stop after SEC seconds of emulated device time
//     --progress N         every N steps print the step, device and wall seconds and the
//                          frames shown so far (changes of the displayed buffer)
//     --ramfb              also write step_N_ramfb.png from guest RAM
//     --gdb PORT           a GDB remote stub on 127.0.0.1:PORT (tools/gdb_stub.hpp):
//                          waits for a debugger (HLE: after the first step); off while
//                          the network is on (online play).  Give --time-limit 0
//                          (the default): wall time passes while the guest stops.
//     --device TEXT        Vulkan device whose name contains TEXT
//     --scale S            internal render scale (default 1 = native)
//     --xkernel FILE       boot this kernel image (the open kernel, oxkrnl/)
//                          instead of HLE; the XBE is then optional (the
//                          kernel starts the disc's default.xbe)
//     --dvd FILE           disc image in the DVD drive
//     --ram MB             guest RAM, 64 or 128 (default: 64 under --xkernel)
//     --av-pack NAME       AV pack: hdtv (default), composite, svideo, rfu, scart, vga, none
//     --ide-timing T       accurate (default; XERMU_IDE_TIMING sets it) or
//                          instant: IDE DMA and PIO take no bus time (not
//                          hardware timing; accurate while the network is
//                          on).  The RESULT line names the timing in effect.
//     --video-standard V   auto (default: the EEPROM's own; XERMU_VIDEO_STANDARD
//                          sets it), ntsc-m, ntsc-j, pal-i or pal-m
//     --pal60              the EEPROM's PAL-60 bit (with pal-i)
//     --video-modes LIST   the EEPROM's video modes, as the dashboard sets them:
//                          480p, 720p, 1080i, widescreen (comma separated);
//                          written only while the EEPROM holds none of its
//                          own, unless --video-override.  The kernel offers
//                          the HD modes with the HDTV AV pack (the default)
//     --video-override     write --video-modes over the EEPROM's own choice
//     --cert-key-from-bios take the certificate key (title keys: system link,
//                          save signatures) from the BIOS (--bios, else
//                          XERMU_KEY_BIOS) when no key file gives one; off:
//                          the zero key, as before (XERMU_CERT_KEY_BIOS=1)
//   Under --xkernel a step is --step-size guest instructions run straight
//   through (the kernel's idle loop and ISRs included); under HLE it is a
//   scheduler step of the host-side kernel.  The same step number is about,
//   not exactly, the same point in a title (CreateDevice: 84 frames under
//   the kernel at step 1000, 93 under HLE).
//     --input-script FILE  --press-ms values, one per line ('#' comments), and
//                          T:B=V lines (from guest ms T on, control B reads V:
//                          exact analog values, as the frontend records them;
//                          frontend/input_script.hpp); the XERMU_INPUT_SCRIPT
//                          environment variable names one too
//     --press S:B[:N]      hold controller 1's button B from step S for N
//                          steps (default 10); repeatable.  B: a b x y black
//                          white lt rt (analog, fully pressed), up down left
//                          right start back lthumb rthumb, or a thumbstick
//                          fully deflected: lx+ lx- ly+ ly- rx+ rx- ry+ ry-
//     --record-input FILE  controller 1 as the frontend records it: T:B=V
//                          lines at the device time of each change (the
//                          steps' presses, a replayed script's sets at their
//                          own ticks), which --input-script replays at the
//                          same device tick
//     --frame-advance T:N  from guest millisecond T, pause at each of the
//                          next N vblanks (frame_advance.hpp) and log it;
//                          the run is otherwise the same
//     --press-ms T:B[:D]   the same from guest millisecond T (device time)
//                          for D ms (default 150); repeatable.  Steps cover
//                          very different guest times (a guest kernel's idle
//                          loop, HLE waits): this spaces presses evenly.
//     --sbc T:C=V          from guest millisecond T on, control C of the
//                          Steel Battalion controller (XERMU_PORT_DEVICES=
//                          N:sbc) reads V; repeatable.  C: a name from
//                          frontend/sbc_map.hpp (mainweapon ... vtlocation:
//                          0 / 1; aimx, pedall, gear ...: their range)
//     --panel S:ACTION     the console's front panel at step S; repeatable.
//                          ACTION: eject, power (the buttons: SMC events
//                          the kernel answers), insert=FILE (the drive's
//                          disc becomes FILE, as the frontend's Insert disc
//                          does with the tray open; under HLE the title
//                          media), state (prints only).  Each prints the
//                          SMC tray state then (before the kernel answers).
//   An .iso / .xiso in place of the XBE boots it under HLE (its default.xbe).
//   A disc slow to read (an archive, a title in one, a CHD) is converted
//   first, as the frontend does, into the conversion cache
//   (media/cci_convert.hpp), and the run boots the converted image; a later
//   run finds it there:
//     --convert F          cci (default), cso, xiso, or off (the title is
//                          read from its source: an archive unpacks to the
//                          disc cache); XERMU_CONVERT sets the default
//     --cci-cache DIR      the conversion cache folder (XERMU_CCI_CACHE)
//     --cci-cache-gb N     its size limit (XERMU_CCI_CACHE_LIMIT_GB; 64)
//     --save-state-at T FILE  save the machine (save_state.hpp) to FILE at the
//                          end of the first step at or past guest millisecond
//                          T; repeatable.  A save the core refuses (a device it
//                          does not serialise yet was used, ...) prints its
//                          reason and the run goes on.  A save that goes
//                          through first drains the GPU's pending work, as a
//                          capture does.  Files hold no wall time (reproducible).
//     --save-state-barrier  (a test) the next --save-state-at waits for a step
//                          where the GPU's lag model has runs pending, commits
//                          them at once (a barrier) and saves with their commit
//                          events queued; the run then differs from one
//                          without it.
//     --save-state-when C  (a test) the next --save-state-at waits for a step
//                          where C holds: reads (title media or hard disk reads
//                          in the drive), usb (retired USB transfers not yet
//                          written back) or voice (a voice switched on that no
//                          APU frame has played yet).  Each save prints what
//                          was in flight.
//     --end-after-saves    end the run once every --save-state-at is done (a
//                          test: the hard disk as it was at the last save).
//     --load-state FILE    boot as usual, then load FILE before the first step
//                          (the boot uses the state's boot time: XERMU_BOOT_TIME
//                          is set from it).  A refusal ends the run
//                          (end=load-refused).  Steps count from the load.
//                          HLE boots only.  The hard disk must be as it was at
//                          the save: give both runs the same XERMU_HDD_DIR (the
//                          temporary one is new in each run).
//     --snapshot-every S   rolling snapshots (frontend/snapshots.hpp): a state
//                          at the end of the first step at or past each
//                          multiple of S guest seconds, written off the run's
//                          thread as guest_<ms>.xsav (timestamp 0, as above);
//                          the newest --snapshot-keep N (default 8) are kept,
//                          older ones deleted.  A save the GPU's lag model is
//                          not settled for is tried again after the next step;
//                          another refusal is printed once and ends them.  They
//                          stop, with a notice, rather than leave the disk with
//                          less than --snapshot-min-free MB (default 1024).
//     --snapshot-dir DIR   their folder (default: <--out>/snapshots); also
//                          where the GDB monitor commands' files resolve
//                          (doc/design/gdb-stub.md, "Monitor commands")
//     --raster-from N      diagnostic fast-forward: before step N the GPU
//                          pusher only parses the push buffer (no surface
//                          clears, loads, draws or stores), from step N on
//                          it renders as usual.  Before N, guest surfaces
//                          are not rendered and occlusion reports count
//                          no pixels, so a title that reads them may take
//                          another path there; captures before N show
//                          stale surfaces.
//
// The last step is always captured.  The last line printed is a summary:
//   [capture] RESULT end=<halted|powered-off|relaunch|steps|time-limit|guest-seconds|boot-failed|vulkan-failed> ...
// ending in relaunches=N [into=<image>,...].  Under HLE a relaunch
// (XLaunchNewImage) boots the image it names and the run goes on (an
// image step_N_relaunch.png before it); guest times count the whole run.
// end=relaunch: one that could not be followed (a guest kernel, a missing
// image, more than 16).
// Uses the GPU: run it under the machine's GPU lock.
// ---------------------------------------------------------------------------

#include "systems/microsoft/xbox/hle/bootstrap.hpp"
#include "systems/microsoft/xbox/hle/relaunch.hpp"
#include "systems/microsoft/xbox/xkernel_boot.hpp"
#include "systems/microsoft/xbox/frame_advance.hpp"
#include "systems/microsoft/xbox/save_state.hpp"
#include "gpu/nv2a_vk_frame.hpp"
#include "gpu/nv2a_vk_renderer.hpp"
#include "gpu/vk_loader.hpp"
#include "gpu/gpu_fault.hpp"
#include "tools/png_write.hpp"
#include "frontend/input_replay.hpp"
#include "frontend/sbc_map.hpp"
#include "frontend/paths.hpp"
#include "frontend/settings.hpp"
#include "frontend/snapshots.hpp"
#include "cpu/log.hpp"
#include "systems/microsoft/xbox/media/cci_convert.hpp"
#include "vfs/cci_cache.hpp"
#include "vfs/vfs.hpp"

#include <volk.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>
#include "core/stop_request.hpp"
#include "gdb_stub.hpp"
#include "guest_debug.hpp"
#include "kernel_call_meter.hpp"

namespace {

// What a save falls on (save_state_test.py's title round trips): the title
// media or hard disk reads in the drive (HLE), retired USB transfers not yet
// written back, the APU's voices in play, and voices switched on that no
// APU frame has played yet.
struct InFlight {
    unsigned reads = 0, usb = 0, voices = 0, starting = 0;
    bool holds(const std::string& c) const {
        return c.empty() || (c == "reads" && reads) || (c == "usb" && usb) || (c == "voice" && starting);
    }
    std::string str() const {
        char out[160];
        std::snprintf(out, sizeof out, "reads=%u usb-done=%u voices=%u starting=%u", reads, usb, voices, starting);
        return out;
    }
};
InFlight save_in_flight(systems::xbox::XboxSystem& sys) {
    InFlight f;
    const uint64_t now = sys.hw->device_time;
    for (const auto& [fs, at] : sys.hle_heap.io_ready_at) f.reads += at > now;
    for (const auto& r : sys.hle_heap.pending_reads) f.reads += r.ready_at > now;
    f.usb = sys.hw->usb0.done_head != 0;
    const chip::McpxApu& apu = sys.hw->apu;
    if (const uint32_t vpv = apu.reg(chip::papu::VPVADDR))
        for (const auto& list : chip::apu_detail::voice_list_regs)
            for (uint32_t v = apu.reg(list[0]) & 0xFFFF, n = 0; v < chip::McpxApu::MAX_VOICES && n < chip::McpxApu::MAX_VOICES; ++n) {
                ++f.voices;
                const uint32_t next = chip::apu_voice_get_at(apu, vpv, v, chip::pavs::TAR_PITCH_LINK) & 0xFFFF;
                if (next == v) break;
                v = next;
            }
    f.starting = apu.voice_ons - apu.voice_ons_at_frame;
    return f;
}

struct Options {
    std::string xbe, out = ".", device, kernel, dvd, bios, mcpx, rc4_key, hdd;
    bool hdd_raw = false;   // --hdd-format raw
    systems::xbox::Board board = systems::xbox::Board::Auto;   // --board
    std::vector<std::string> dashboards;
    std::set<uint32_t> capture_at;
    uint32_t capture_every_ms = 0;   // --capture-every-ms
    uint32_t capture_every = 0, steps = 0, step_size = 1'000'000, scale = 1, ram_mb = 0;
    uint8_t av_pack = chip::pic16lc_smc::AVPACK_HDTV;   // --av-pack
    systems::xbox::IdeTiming ide_timing = systems::xbox::ide_timing_from_env();   // --ide-timing
    systems::xbox::VideoStandard video_standard = systems::xbox::video_standard_from_env();   // --video-standard
    bool pal60 = systems::xbox::pal60_from_env();                                    // --pal60
    int video_modes = 0;          // --video-modes (frontend::kVideoFlag* bits)
    bool video_override = false;  // --video-override
    bool cert_key_from_bios = false;   // --cert-key-from-bios
    uint32_t raster_from = 0;     // --raster-from: parse-only GPU pusher before this step
    double time_limit = 0;
    double guest_seconds = 0;     // --guest-seconds: device-time budget
    uint32_t progress = 0;        // --progress N
    bool ramfb = false;
    int gdb_port = -1;            // --gdb PORT (-1: off)
    frontend::SbcScript sbc;      // --sbc
    frontend::InputScript input;  // scripted controller 1 input (--press, --press-ms, --input-script)
    std::string record_input;     // --record-input FILE
    uint32_t frame_advance_ms = 0, frame_advance_n = 0;   // --frame-advance T:N
    struct Panel { uint32_t step; std::string action; };
    std::vector<Panel> panel;     // scripted front panel (--panel)
    vfs::CacheFormat convert = vfs::CacheFormat::Cci;   // --convert (XERMU_CONVERT)
    struct SaveAt { uint64_t ms; std::string file; bool barrier = false; std::string when; bool done = false; };
    std::vector<SaveAt> save_at;  // --save-state-at
    bool save_barrier = false;    // --save-state-barrier (for the next --save-state-at)
    bool end_after_saves = false; // --end-after-saves
    std::string save_when;        // --save-state-when (for the next --save-state-at)
    std::string load_state;       // --load-state
    double snapshot_every = 0;    // --snapshot-every (guest seconds; 0 off)
    int snapshot_keep = frontend::kSnapshotKeepDefault;   // --snapshot-keep
    std::string snapshot_dir;     // --snapshot-dir ("" <out>/snapshots)
    uint64_t snapshot_min_free = frontend::kSnapshotMinFree;   // --snapshot-min-free (MB)
};

// gdb's monitor commands (--gdb; doc/design/gdb-stub.md): save-state and
// load-state FILE run at the end of the current step (between slices, where
// a state can be taken), then the guest stops; snapshots lists the rolling
// ones.  Files resolve inside the snapshot folder only.
struct MonitorState {
    std::string dir;                              // the snapshot folder
    frontend::SnapshotWriter* writer = nullptr;   // (flushed before a listing)
    enum Op { NONE, SAVE, LOAD } op = NONE;
    std::string path;                             // the op's file, resolved
};

const char* const kMonitorHelp =
    "Xermu monitor commands (files are in the snapshot folder; relative names, or absolute paths inside it):\n"
    "  save-state FILE.xsav   save at the end of the current step; the guest stops after it\n"
    "  load-state FILE.xsav   load at the end of the current step (this run's key: its boot time, HDD, ...);\n"
    "                         the guest stops after it\n"
    "  snapshots              the rolling snapshots (--snapshot-every) and the folder\n";

std::string monitor_command(void* user, const std::string& text) {
    auto& m = *static_cast<MonitorState*>(user);
    const size_t b = text.find_first_not_of(" \t\r\n");
    const std::string t = b == std::string::npos ? std::string() : text.substr(b, text.find_last_not_of(" \t\r\n") - b + 1);
    const size_t sp = t.find(' ');
    const std::string cmd = t.substr(0, sp);
    std::string arg = sp == std::string::npos ? std::string() : t.substr(t.find_first_not_of(' ', sp));
    if (arg.size() >= 2 && arg.front() == '"' && arg.back() == '"') arg = arg.substr(1, arg.size() - 2);
    if (cmd.empty() || cmd == "help") return kMonitorHelp;
    if (cmd == "snapshots") {
        if (m.writer) m.writer->flush();
        const std::vector<frontend::SnapshotFile> v = frontend::list_snapshots(m.dir);
        std::string out = "snapshot folder " + m.dir + ": " + std::to_string(v.size()) + " rolling snapshot" +
                          (v.size() == 1 ? "" : "s") + "\n";
        for (const frontend::SnapshotFile& f : v)
            out += "  " + f.name + "  guest " + frontend::snapshot_label(f) + "  " + frontend::snapshot_mb(f.bytes) + "\n";
        return out;
    }
    if (cmd == "save-state" || cmd == "load-state") {
        if (arg.empty()) return "usage: monitor " + cmd + " FILE.xsav (in " + m.dir + ")\n";
        std::string path, err;
        if (!frontend::resolve_state_path({m.dir}, arg, path, err)) return cmd + ": " + err + "\n";
        if (cmd == "load-state") {   // the file checked now; the key when it loads
            std::ifstream f(frontend::path_from_utf8(path), std::ios::binary);
            const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            systems::xbox::SaveStateHeader h;
            if (bytes.empty()) return cmd + ": cannot read " + path + "\n";
            if (!systems::xbox::save_state_read_header(bytes.data(), bytes.size(), h, err)) return cmd + ": " + err + "\n";
        }
        m.op = cmd == "save-state" ? MonitorState::SAVE : MonitorState::LOAD;
        m.path = path;
        return cmd + " " + path + ": queued; it runs at the end of the current step (continue: the guest stops again after it)\n";
    }
    return "unknown monitor command: " + cmd + "\n" + kMonitorHelp;
}

bool load_input_script(const char* path, Options& o) {
    std::string err;
    if (o.input.load(path, err)) return true;
    fprintf(stderr, "%s\n", err.c_str());
    return false;
}

bool parse_args(int argc, char** argv, Options& o) {
    const char* script = std::getenv("XERMU_INPUT_SCRIPT");
    if (script && *script && !load_input_script(script, o)) return false;
    if (const char* c = std::getenv("XERMU_CONVERT"); c && *c && !vfs::cache_format_from_name(c, o.convert)) {
        fprintf(stderr, "bad XERMU_CONVERT %s\n", c);
        return false;
    }
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
        const char* v = nullptr;
        if (a == "--out" && (v = next())) o.out = v;
        else if (a == "--capture-at" && (v = next())) {
            std::string s = v;
            size_t p = 0;
            while (p < s.size()) {
                size_t q = s.find(',', p);
                if (q == std::string::npos) q = s.size();
                if (q > p) o.capture_at.insert(uint32_t(strtoul(s.substr(p, q - p).c_str(), nullptr, 10)));
                p = q + 1;
            }
        }
        else if (a == "--capture-every" && (v = next())) o.capture_every = uint32_t(atoi(v));
        else if (a == "--capture-every-ms" && (v = next())) o.capture_every_ms = uint32_t(atoi(v));
        else if (a == "--record-input" && (v = next())) o.record_input = v;
        else if (a == "--frame-advance" && (v = next())) {
            if (sscanf(v, "%u:%u", &o.frame_advance_ms, &o.frame_advance_n) != 2 || !o.frame_advance_n) {
                fprintf(stderr, "bad --frame-advance %s\n", v);
                return false;
            }
        }
        else if (a == "--steps" && (v = next())) o.steps = uint32_t(atoi(v));
        else if (a == "--step-size" && (v = next())) o.step_size = uint32_t(atoi(v));
        else if (a == "--time-limit" && (v = next())) o.time_limit = atof(v);
        else if (a == "--guest-seconds" && (v = next())) o.guest_seconds = atof(v);
        else if (a == "--progress" && (v = next())) o.progress = uint32_t(strtoul(v, nullptr, 10));
        else if (a == "--device" && (v = next())) o.device = v;
        else if (a == "--scale" && (v = next())) o.scale = uint32_t(std::max(1, atoi(v)));
        else if (a == "--ramfb") o.ramfb = true;
        else if (a == "--gdb" && (v = next())) o.gdb_port = std::clamp(atoi(v), 0, 65535);
        else if (a == "--raster-from" && (v = next())) o.raster_from = uint32_t(strtoul(v, nullptr, 10));
        else if (a == "--xkernel" && (v = next())) o.kernel = v;
        else if (a == "--dvd" && (v = next())) o.dvd = v;
        else if (a == "--hdd" && (v = next())) o.hdd = v;   // hard-disk image, raw or qcow2 (BIOS, guest kernel)
        else if (a == "--hdd-format" && (v = next())) o.hdd_raw = !strcmp(v, "raw");   // the persistent disk: qcow2 or raw
        else if (a == "--dashboard" && (v = next())) o.dashboards.push_back(v);   // dashboard sources (repeatable)
        else if (a == "--bios" && (v = next())) o.bios = v;   // LLE boot of a flash image
        else if (a == "--mcpx" && (v = next())) o.mcpx = v;   // its MCPX boot ROM
        else if (a == "--rc4-key" && (v = next())) o.rc4_key = v;   // or its 2BL key
        else if (a == "--ram" && (v = next())) o.ram_mb = uint32_t(atoi(v));
        else if (a == "--board" && (v = next())) { if (!systems::xbox::parse_board(v, o.board)) return false; }   // auto, 1.0 ... 1.6b
        else if (a == "--av-pack" && (v = next())) {
            if (!chip::pic16lc_smc::av_pack_from_name(v, o.av_pack)) { fprintf(stderr, "bad --av-pack %s\n", v); return false; }
        }
        else if (a == "--video-standard" && (v = next())) {
            if (!systems::xbox::video_standard_from_name(v, o.video_standard)) { fprintf(stderr, "bad --video-standard %s\n", v); return false; }
        }
        else if (a == "--pal60") o.pal60 = true;
        else if (a == "--video-modes" && (v = next())) {
            if (!frontend::video_modes_from_list(v, o.video_modes)) { fprintf(stderr, "bad --video-modes %s\n", v); return false; }
        }
        else if (a == "--video-override") o.video_override = true;
        else if (a == "--cert-key-from-bios") o.cert_key_from_bios = true;
        else if (a == "--ide-timing" && (v = next())) {
            if (!systems::xbox::ide_timing_from_name(v, o.ide_timing)) { fprintf(stderr, "bad --ide-timing %s\n", v); return false; }
        }
        else if (a == "--press-ms" && (v = next())) {
            if (!o.input.add(v)) { fprintf(stderr, "bad --press-ms %s\n", v); return false; }
        }
        else if (a == "--sbc" && (v = next())) {
            if (!o.sbc.add(v)) { fprintf(stderr, "bad --sbc %s\n", v); return false; }
        }
        else if (a == "--input-script" && (v = next())) {
            if (!load_input_script(v, o)) return false;
        }
        else if (a == "--press" && (v = next())) {
            if (!o.input.add(v, true)) { fprintf(stderr, "bad --press %s\n", v); return false; }
        }
        else if (a == "--panel" && (v = next())) {
            const std::string pv = v;
            const size_t c = pv.find(':');
            if (c == std::string::npos) { fprintf(stderr, "bad --panel %s\n", v); return false; }
            o.panel.push_back({uint32_t(strtoul(pv.substr(0, c).c_str(), nullptr, 10)), pv.substr(c + 1)});
        }
        else if (a == "--convert" && (v = next())) {
            if (!vfs::cache_format_from_name(v, o.convert)) { fprintf(stderr, "bad --convert %s\n", v); return false; }
        }
        else if (a == "--cci-cache" && (v = next())) vfs::set_cci_cache_dir(v);
        else if (a == "--cci-cache-gb" && (v = next())) {
            const long long gb = atoll(v);
            if (gb < 1) { fprintf(stderr, "bad --cci-cache-gb %s\n", v); return false; }
            vfs::set_cci_cache_limit(uint64_t(gb) << 30);
        }
        else if (a == "--save-state-at" && (v = next())) {
            const char* file = next();
            if (!file) { fprintf(stderr, "--save-state-at needs <guest ms> <file>\n"); return false; }
            o.save_at.push_back({strtoull(v, nullptr, 10), file, o.save_barrier, o.save_when});
            o.save_barrier = false;
            o.save_when.clear();
        }
        else if (a == "--save-state-barrier") o.save_barrier = true;
        else if (a == "--end-after-saves") o.end_after_saves = true;
        else if (a == "--save-state-when" && (v = next())) {
            o.save_when = v;
            if (o.save_when != "reads" && o.save_when != "usb" && o.save_when != "voice") {
                fprintf(stderr, "--save-state-when takes reads, usb or voice\n");
                return false;
            }
        }
        else if (a == "--load-state" && (v = next())) o.load_state = v;
        else if (a == "--snapshot-every" && (v = next())) {
            o.snapshot_every = atof(v);
            if (!(o.snapshot_every >= 0)) { fprintf(stderr, "bad --snapshot-every %s\n", v); return false; }
        }
        else if (a == "--snapshot-keep" && (v = next())) {
            o.snapshot_keep = atoi(v);
            if (o.snapshot_keep < 1 || o.snapshot_keep > frontend::kSnapshotKeepMax) {
                fprintf(stderr, "bad --snapshot-keep %s (1 to %d)\n", v, frontend::kSnapshotKeepMax);
                return false;
            }
        }
        else if (a == "--snapshot-dir" && (v = next())) o.snapshot_dir = v;
        else if (a == "--snapshot-min-free" && (v = next())) o.snapshot_min_free = strtoull(v, nullptr, 10) << 20;
        else if (a == "--headless") {}
        else if (!a.empty() && a[0] != '-') o.xbe = a;
        else { fprintf(stderr, "unknown or incomplete option: %s\n", a.c_str()); return false; }
    }
    if (o.xbe.empty() && o.kernel.empty() && o.bios.empty()) return false;
    if (o.steps == 0)
        o.steps = o.capture_at.empty() ? 2000 : *o.capture_at.rbegin();
    return true;
}

// ----------------------------------------------------------------- Vulkan --

struct Vk {
    VkInstance       instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice         device   = VK_NULL_HANDLE;
    VkQueue          queue    = VK_NULL_HANDLE;
    uint32_t         family   = 0;
    systems::xbox::Nv2aVkRenderer::Capabilities caps;   // NV2A renderer paths (prepare_device)
    // Off-screen scanout target (display size, RGBA8) + readback.
    VkRenderPass     pass     = VK_NULL_HANDLE;
    VkImage          image    = VK_NULL_HANDLE;
    VkDeviceMemory   image_mem = VK_NULL_HANDLE;
    VkImageView      view     = VK_NULL_HANDLE;
    VkFramebuffer    fb       = VK_NULL_HANDLE;
    VkBuffer         readback = VK_NULL_HANDLE;
    VkDeviceMemory   readback_mem = VK_NULL_HANDLE;
    void*            readback_ptr = nullptr;
    uint32_t         width = 0, height = 0;
    VkCommandPool    pool = VK_NULL_HANDLE;
    VkCommandBuffer  cmd = VK_NULL_HANDLE;
    VkFence          fence = VK_NULL_HANDLE;
};

uint32_t memory_type(VkPhysicalDevice phys, uint32_t bits, VkMemoryPropertyFlags props) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props) return i;
    return UINT32_MAX;
}

bool init_vulkan(Vk& vk, const std::string& want) {
    if (!xvk::load_library()) { fprintf(stderr, "[capture] no Vulkan loader\n"); return false; }
    VkApplicationInfo app = {};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "xermu_capture";
    app.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo ici = {};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    const std::vector<const char*> exts = xvk::instance_extensions(nullptr, 0, ici.flags);
    ici.enabledExtensionCount = uint32_t(exts.size());
    ici.ppEnabledExtensionNames = exts.data();
    if (vkCreateInstance(&ici, nullptr, &vk.instance) != VK_SUCCESS) return false;
    volkLoadInstance(vk.instance);

    uint32_t n = 0;
    vkEnumeratePhysicalDevices(vk.instance, &n, nullptr);
    std::vector<VkPhysicalDevice> devs(n);
    vkEnumeratePhysicalDevices(vk.instance, &n, devs.data());
    // Prefer: name match, then discrete, integrated, anything but CPU.
    int best = -1, best_score = -1;
    for (uint32_t i = 0; i < n; ++i) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(devs[i], &p);
        if (p.apiVersion < VK_API_VERSION_1_2) continue;
        int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3
                  : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2
                  : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ? 0 : 1;
        if (!want.empty()) score = strstr(p.deviceName, want.c_str()) ? 10 : -1;
        if (score > best_score) { best = int(i); best_score = score; }
    }
    if (best < 0) { fprintf(stderr, "[capture] no suitable Vulkan device\n"); return false; }
    vk.physical = devs[size_t(best)];
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(vk.physical, &props);

    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(vk.physical, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qf(qn);
    vkGetPhysicalDeviceQueueFamilyProperties(vk.physical, &qn, qf.data());
    vk.family = UINT32_MAX;
    for (uint32_t i = 0; i < qn; ++i)
        if ((qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT)) {
            vk.family = i;
            break;
        }
    if (vk.family == UINT32_MAX) return false;

    systems::xbox::Nv2aVkRenderer::DeviceSetup setup;
    if (!systems::xbox::Nv2aVkRenderer::prepare_device(vk.physical, setup)) return false;
    vk.caps = setup.caps;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = vk.family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci = {};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = &setup.features;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = setup.extension_count;
    dci.ppEnabledExtensionNames = setup.extensions;
    if (vkCreateDevice(vk.physical, &dci, nullptr, &vk.device) != VK_SUCCESS) {
        fprintf(stderr, "[capture] vkCreateDevice failed\n");
        return false;
    }
    volkLoadDevice(vk.device);
    vkGetDeviceQueue(vk.device, vk.family, 0, &vk.queue);
    fprintf(stderr, "[capture] Vulkan device: %s\n", props.deviceName);

    // Scanout render pass (RGBA8 → transfer source).
    VkAttachmentDescription att = {};
    att.format = VK_FORMAT_R8G8B8A8_UNORM;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sub = {};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkSubpassDependency dep = {};
    dep.srcSubpass = 0;
    dep.dstSubpass = VK_SUBPASS_EXTERNAL;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    dep.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    VkRenderPassCreateInfo rpi = {};
    rpi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpi.attachmentCount = 1;
    rpi.pAttachments = &att;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &sub;
    rpi.dependencyCount = 1;
    rpi.pDependencies = &dep;
    if (vkCreateRenderPass(vk.device, &rpi, nullptr, &vk.pass) != VK_SUCCESS) return false;

    VkCommandPoolCreateInfo cpi = {};
    cpi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpi.queueFamilyIndex = vk.family;
    vkCreateCommandPool(vk.device, &cpi, nullptr, &vk.pool);
    VkCommandBufferAllocateInfo cai = {};
    cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cai.commandPool = vk.pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    vkAllocateCommandBuffers(vk.device, &cai, &vk.cmd);
    VkFenceCreateInfo fci = {};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    vkCreateFence(vk.device, &fci, nullptr, &vk.fence);
    return vk.cmd && vk.fence;
}

void destroy_target(Vk& vk) {
    if (vk.fb) vkDestroyFramebuffer(vk.device, vk.fb, nullptr);
    if (vk.view) vkDestroyImageView(vk.device, vk.view, nullptr);
    if (vk.image) vkDestroyImage(vk.device, vk.image, nullptr);
    if (vk.image_mem) vkFreeMemory(vk.device, vk.image_mem, nullptr);
    if (vk.readback_ptr) vkUnmapMemory(vk.device, vk.readback_mem);
    if (vk.readback) vkDestroyBuffer(vk.device, vk.readback, nullptr);
    if (vk.readback_mem) vkFreeMemory(vk.device, vk.readback_mem, nullptr);
    vk.fb = VK_NULL_HANDLE; vk.view = VK_NULL_HANDLE; vk.image = VK_NULL_HANDLE;
    vk.image_mem = VK_NULL_HANDLE; vk.readback = VK_NULL_HANDLE;
    vk.readback_mem = VK_NULL_HANDLE; vk.readback_ptr = nullptr;
    vk.width = vk.height = 0;
}

bool ensure_target(Vk& vk, uint32_t w, uint32_t h) {
    if (vk.width == w && vk.height == h && vk.fb) return true;
    vkDeviceWaitIdle(vk.device);
    destroy_target(vk);
    VkImageCreateInfo ici = {};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R8G8B8A8_UNORM;
    ici.extent = { w, h, 1 };
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (vkCreateImage(vk.device, &ici, nullptr, &vk.image) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(vk.device, vk.image, &req);
    VkMemoryAllocateInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memory_type(vk.physical, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(vk.device, &ai, nullptr, &vk.image_mem) != VK_SUCCESS) return false;
    vkBindImageMemory(vk.device, vk.image, vk.image_mem, 0);
    VkImageViewCreateInfo vci = {};
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = vk.image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = VK_FORMAT_R8G8B8A8_UNORM;
    vci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCreateImageView(vk.device, &vci, nullptr, &vk.view);
    VkFramebufferCreateInfo fci = {};
    fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fci.renderPass = vk.pass;
    fci.attachmentCount = 1;
    fci.pAttachments = &vk.view;
    fci.width = w;
    fci.height = h;
    fci.layers = 1;
    vkCreateFramebuffer(vk.device, &fci, nullptr, &vk.fb);

    VkBufferCreateInfo bci = {};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = VkDeviceSize(w) * h * 4;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    vkCreateBuffer(vk.device, &bci, nullptr, &vk.readback);
    vkGetBufferMemoryRequirements(vk.device, vk.readback, &req);
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memory_type(vk.physical, req.memoryTypeBits,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (vkAllocateMemory(vk.device, &ai, nullptr, &vk.readback_mem) != VK_SUCCESS) return false;
    vkBindBufferMemory(vk.device, vk.readback, vk.readback_mem, 0);
    vkMapMemory(vk.device, vk.readback_mem, 0, VK_WHOLE_SIZE, 0, &vk.readback_ptr);
    vk.width = w;
    vk.height = h;
    return vk.fb && vk.readback_ptr;
}

// Scanout at the native display size → RGBA8 pixels (GPU → readback).
bool capture_scanout(Vk& vk, systems::xbox::Nv2aVkRenderer& r, uint32_t w, uint32_t h,
                     std::vector<uint8_t>& rgba) {
    if (!ensure_target(vk, w, h)) return false;
    r.sync_ram_to_gpu();
    vkResetCommandBuffer(vk.cmd, 0);
    VkCommandBufferBeginInfo bi = {};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(vk.cmd, &bi);
    VkRenderPassBeginInfo rp = {};
    rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rp.renderPass = vk.pass;
    rp.framebuffer = vk.fb;
    rp.renderArea.extent = { w, h };
    vkCmdBeginRenderPass(vk.cmd, &rp, VK_SUBPASS_CONTENTS_INLINE);
    r.scanout(vk.cmd, { w, h });
    vkCmdEndRenderPass(vk.cmd);
    VkBufferImageCopy region = {};
    region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.imageExtent = { w, h, 1 };
    vkCmdCopyImageToBuffer(vk.cmd, vk.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, vk.readback, 1, &region);
    VkMemoryBarrier mb = {};
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &mb, 0, nullptr, 0, nullptr);
    vkEndCommandBuffer(vk.cmd);
    VkSubmitInfo si = {};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &vk.cmd;
    vkResetFences(vk.device, 1, &vk.fence);
    if (vkQueueSubmit(vk.queue, 1, &si, vk.fence) != VK_SUCCESS) return false;
    // Bounded (gpu_fault.hpp): a wait that gives up ends the capture's
    // readback instead of blocking it.
    for (uint32_t slice = 1;; ++slice) {
        const VkResult wr = vkWaitForFences(vk.device, 1, &vk.fence, VK_TRUE, 2'000'000'000ull);
        if (wr == VK_SUCCESS) break;
        if (wr == VK_TIMEOUT) {
            systems::xbox::gpu_fault::report_fence_timeout("capture readback fence", 2.0 * slice);
            if (!systems::xbox::gpu_fault::fence_wait_gives_up("the capture's readback vkWaitForFences", 2.0 * slice)) continue;
        } else if (wr == VK_ERROR_DEVICE_LOST) {
            systems::xbox::gpu_fault::report_device_lost("the capture's readback vkWaitForFences");
        }
        return false;
    }
    rgba.assign(static_cast<uint8_t*>(vk.readback_ptr),
                static_cast<uint8_t*>(vk.readback_ptr) + size_t(w) * h * 4);
    return true;
}

// The same framebuffer converted on the CPU from guest RAM (cross-check).
void ram_framebuffer(const uint8_t* ram, uint32_t ram_size, const systems::xbox::DisplayMode& m,
                     std::vector<uint8_t>& rgba) {
    rgba.assign(size_t(m.width) * m.height * 4, 0);
    auto e5 = [](uint32_t v) { return uint8_t((v << 3) | (v >> 2)); };
    auto e6 = [](uint32_t v) { return uint8_t((v << 2) | (v >> 4)); };
    for (uint32_t y = 0; y < m.height; ++y)
        for (uint32_t x = 0; x < m.width; ++x) {
            uint32_t a = (m.start + (y >> m.line_shift) * m.pitch + x * m.bpp()) & (ram_size - 1);
            uint8_t* o = &rgba[(size_t(y) * m.width + x) * 4];
            uint32_t v = 0;
            memcpy(&v, ram + (a & ~3u), 4);
            if (m.bpp() == 2) v = (v >> ((a & 2) * 8)) & 0xFFFF;
            using F = systems::xbox::Nv2aVkRenderer::DisplayFormat;
            if (m.format == F::X8R8G8B8) { o[0] = uint8_t(v >> 16); o[1] = uint8_t(v >> 8); o[2] = uint8_t(v); }
            else if (m.format == F::R5G6B5) { o[0] = e5(v >> 11); o[1] = e6((v >> 5) & 0x3F); o[2] = e5(v & 0x1F); }
            else { o[0] = e5((v >> 10) & 0x1F); o[1] = e5((v >> 5) & 0x1F); o[2] = e5(v & 0x1F); }
            o[3] = 255;
        }
}

bool write_rgb_png(const std::string& path, uint32_t w, uint32_t h, const std::vector<uint8_t>& rgba) {
    std::vector<uint8_t> rgb(size_t(w) * h * 3);
    for (size_t i = 0; i < size_t(w) * h; ++i) {
        rgb[i * 3 + 0] = rgba[i * 4 + 0];
        rgb[i * 3 + 1] = rgba[i * 4 + 1];
        rgb[i * 3 + 2] = rgba[i * 4 + 2];
    }
    return png::write(path.c_str(), w, h, 3, rgb.data(), size_t(w) * 3);
}

} // namespace

// Shared by xermu_capture and `xermu --headless`.  `version`: Xermu's
// (XERMU_VERSION), recorded in the states it saves.
int capture_main(int argc, char** argv, const char* version) {
    // SIGTERM, SIGINT, SIGHUP, console close: the run ends through its normal end
    // (end=stop), which closes the hard disk; the guard releases a waiting
    // console handler once everything here is gone.
    xermu::install_stop_handlers();
    struct StopFinished { ~StopFinished() { xermu::stop_finished(); } } stop_finished_guard;
    Options opt;
    if (!parse_args(argc, argv, opt)) {
        fprintf(stderr,
            "Usage: xermu_capture [--out DIR] [--capture-at A,B,..] [--capture-every K] [--capture-every-ms T]\n"
            "                     [--steps N] [--step-size N] [--time-limit SEC] [--ramfb]\n"
            "                     [--device TEXT] [--scale S] [--press S:B[:N]]... [--press-ms T:B[:D]]...\n"
            "                     [--raster-from N] [--gdb PORT] [--save-state-when C] [--save-state-at T FILE]... [--load-state FILE]\n"
            "                     <default.xbe> | --bios <flash.bin> [--mcpx F] [--rc4-key F] [--hdd IMG]\n"
            "  --raster-from N: diagnostic fast-forward; before step N the GPU pusher\n"
            "  parses only (surfaces not rendered, occlusion reports 0)\n"
            "  xermu_capture gives each run a fresh, temporary emulated hard disk\n"
            "  (removed at exit), so runs are reproducible; set XERMU_HDD_DIR to use a\n"
            "  persistent one.  (xermu --headless uses the console's persistent disk.)\n"
            "  A BIOS boot without --hdd uses retail_disk.qcow2 in that directory\n"
            "  (--hdd-format raw: retail_disk.img), made on first boot; --hdd :memory:\n"
            "  holds the disk in RAM.  --hdd IMG: a raw or qcow2 image.\n"
            "  --board auto|1.0|1.1|1.2|1.3|1.4|1.5|1.6|1.6b: the console board (auto: from\n"
            "  the BIOS kernel or the title's XDK; board_profiles.hpp).\n"
            "  --dashboard PATH (repeatable): a folder or archive with dashboards; a hard\n"
            "  disk without one gets the highest version found.\n"
            "  --convert cci|cso|xiso|off (XERMU_CONVERT): a disc slow to read (an archive,\n"
            "  a CHD) is converted first into the conversion cache and booted from there\n"
            "  (default cci; off: read from its source).  --cci-cache DIR, --cci-cache-gb N:\n"
            "  that cache's folder and size limit (XERMU_CCI_CACHE, XERMU_CCI_CACHE_LIMIT_GB).\n"
            "  --save-state-at T FILE (repeatable): save a state at guest ms T (--save-state-barrier before\n"
            "  it, a test: at a step with GPU runs pending, committed early); --load-state FILE:\n"
            "  resume from one (HLE; its boot time; the same XERMU_HDD_DIR as the save).\n"
            "  --snapshot-every S [--snapshot-keep N] [--snapshot-dir DIR] [--snapshot-min-free MB]: rolling\n"
            "  states every S guest seconds, the newest N (8) kept in DIR (<out>/snapshots); with --gdb,\n"
            "  `monitor save-state F`, `monitor load-state F` and `monitor snapshots` (files in DIR).\n"
            "  Guest debugging (hex values; logged to stderr):\n"
            "    XERMU_BREAK=E,..  log registers and stack at these EIPs and run on;\n"
            "      XERMU_BREAK_STACK=N dwords (8), XERMU_BREAK_LIMIT=N hits each (16),\n"
            "      XERMU_BREAK_MEM=A:L,.. memory too (A: VA or REG+O, e.g. esi+10:40; *A: at the dword at A)\n"
            "    XERMU_WATCH=A:L,..  log stores into these ranges (A: VA, or pA for a PA),\n"
            "      with the storing EIP, registers, stack, old and new bytes; XERMU_WATCH_LIMIT=N (64)\n");
        return 2;
    }
    // XERMU_LOG=error|warning|info|debug|trace sets the core's log verbosity
    // (default: warning).  info surfaces the title's DbgPrint output; trace
    // what the XERMU_*_TRACE switches log (XERMU_GPU_PUSHER_TRACE, ...).
    if (const char* lv = getenv("XERMU_LOG")) {
        xlog::Level level;
        if (xlog::parse_level(lv, level)) xlog::set_level(level);
    }
    std::error_code ec;
    std::filesystem::create_directories(opt.out, ec);
    // A disc slow to read starts from its converted image, as in the
    // frontend; the conversion is not counted in the run's time.
    const bool hle = opt.kernel.empty() && opt.bios.empty();
    if (hle && opt.convert != vfs::CacheFormat::Off && systems::xbox::media::converts_to_cci(opt.xbe)) {
        const auto c0 = std::chrono::steady_clock::now();
        systems::xbox::media::CciTarget target;
        vfs::CciProgress progress;
        std::string err;
        bool ok = systems::xbox::media::cci_target(opt.xbe, opt.convert, target, err);
        const bool convert = ok && !target.cached && target.as_is.empty();
        if (convert) {
            printf("[capture] converting %s to %s\n", target.disc.c_str(), target.cci.c_str());
            fflush(stdout);
            ok = systems::xbox::media::convert_to_cci(target, progress, err);
        }
        if (!ok) {
            printf("[capture] cannot convert %s: %s\n[capture] RESULT end=boot-failed steps=0 images=0\n", opt.xbe.c_str(), err.c_str());
            return 2;
        }
        if (!target.as_is.empty()) {
            printf("[capture] not converted (%s): started as it is\n", target.as_is.c_str());
        } else {
            const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - c0).count();
            if (convert)
                printf("[capture] converted in %.1f s (%.0f MB): %s\n", secs, double(progress.total.load()) / 1e6, target.cci.c_str());
            else
                printf("[capture] converted before: %s\n", target.cci.c_str());
            vfs::cci_cache_keep(target.cci);   // (not removed from under the run)
            opt.xbe = target.cci;
        }
    }
    const auto t0 = std::chrono::steady_clock::now();
    // A read waiting for an archive member's decoding ends at the time limit.
    if (opt.time_limit > 0)
        vfs::set_wait_abort([t0, limit = opt.time_limit] {
            return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() >= limit;
        });
    // A title in an archive decodes into the disc cache in one pass first,
    // as in the frontend (vfs::unpack): else each large member behind the
    // decoder's position decodes a solid archive again from its start.  The
    // rest decodes on in the background while the title runs (its reads wait
    // in place for their bytes: the run is the same either way).
    vfs::UnpackStatus unpack;
    if (vfs::needs_unpack(opt.xbe)) {
        std::string err;
        if (vfs::unpack(opt.xbe, unpack, err))
            printf("[capture] unpacked up to the boot file in %.1f s; the rest decodes on\n",
                   std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
        else
            printf("[capture] not unpacked (%s): members decode when read\n", err.c_str());
    }

    // --load-state: the file is checked and the boot takes its boot time,
    // so that the key matches (save_state_boot_time_env).
    std::vector<uint8_t> load_bytes;
    if (!opt.load_state.empty()) {
        std::ifstream f(frontend::path_from_utf8(opt.load_state), std::ios::binary);
        load_bytes.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        systems::xbox::SaveStateHeader h;
        std::string err = load_bytes.empty() ? "cannot read " + opt.load_state : std::string();
        if (err.empty() && !systems::xbox::save_state_read_header(load_bytes.data(), load_bytes.size(), h, err))
            err = "load refused: " + err;
        if (!err.empty()) {
            printf("[capture] %s\n[capture] RESULT end=load-refused steps=0 images=0\n", err.c_str());
            return 2;
        }
        if (const std::string t = systems::xbox::save_state_boot_time_env(h); !t.empty()) {
#ifdef _WIN32
            _putenv_s("XERMU_BOOT_TIME", t.c_str());
#else
            setenv("XERMU_BOOT_TIME", t.c_str(), 1);
#endif
            printf("[capture] load state %s: boot time %s (XERMU_BOOT_TIME)\n", opt.load_state.c_str(), t.c_str());
        }
    }

    Vk vk;
    systems::xbox::Nv2aVkRenderer renderer;
    renderer.render_scale = opt.scale;
    renderer.cpu_puller = systems::xbox::Nv2aState::gpu_model_lag();
    renderer.gpu_cost = systems::xbox::Nv2aState::gpu_model_cost();
    renderer.set_present_params(systems::xbox::present_params_for(systems::xbox::PresentPreset::Raw));   // the frame buffer 1:1
    if (!init_vulkan(vk, opt.device) ||
        !renderer.init(vk.device, vk.physical, vk.queue, vk.family, vk.pass, vk.caps)) {
        printf("[capture] RESULT end=vulkan-failed steps=0 images=0\n");
        return 3;
    }

    systems::xbox::XboxSystem sys;
    systems::xbox::BootConfig cfg;
    cfg.xbe_path = opt.xbe;
    // A disc: an image, an archive, a path inside one (media/disc.hpp).
    if (vfs::is_disc_path(opt.xbe)) { cfg.xiso_path = opt.xbe; cfg.xbe_path.clear(); }
    cfg.dvd_path = opt.dvd;
    cfg.dashboards = opt.dashboards;
    cfg.hdd_path = opt.hdd;
    cfg.board = opt.board;
    cfg.hdd_raw = opt.hdd_raw;
    cfg.kernel_path = opt.kernel;
    cfg.options.ram_size = opt.ram_mb << 20;   // 0: the boot mode's default
    cfg.options.av_pack = opt.av_pack;
    cfg.options.ide_timing = opt.ide_timing;
    cfg.options.video_standard = opt.video_standard;
    cfg.options.pal60 = opt.pal60;
    cfg.video_flags = frontend::video_flags_to_apply(opt.video_modes, opt.video_override);
    cfg.video_flags_override = opt.video_override;
    cfg.cert_key_from_bios = opt.cert_key_from_bios;
    cfg.bios_path = opt.bios;
    cfg.mcpx_path = opt.mcpx;
    cfg.rc4_key_path = opt.rc4_key;
    const bool lle = !opt.bios.empty();
    const bool xkernel = !opt.kernel.empty() || lle;   // plain execution from here on
    if (!(lle ? systems::xbox::boot_lle(sys, cfg) : !opt.kernel.empty() ? systems::xbox::boot_xkernel(sys, cfg) : systems::xbox::boot_hle(sys, cfg))) {
        // (A boot that waited for an archive member's decoding past the
        // time limit: its read gave up.)
        const bool late = opt.time_limit > 0 &&
                          std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() >= opt.time_limit;
        printf("[capture] RESULT end=%s steps=0 images=0\n", late ? "time-limit" : "boot-failed");
        return late ? 0 : 2;
    }
    if (lle) sys.exec->ctx.eip = sys.entry_eip;
    // XERMU_SERIAL_OUT=FILE: COM1's output (a guest kernel's debug output,
    // Linux's serial console) to FILE, unbuffered so that a killed run keeps it.
    if (const char* so = getenv("XERMU_SERIAL_OUT"); so && *so) {
        if (FILE* f = fopen(so, "wb")) {
            setvbuf(f, nullptr, _IONBF, 0);
            sys.hw->uart.sink_user = f;
            sys.hw->uart.sink = [](char c, void* user) { fputc(c, static_cast<FILE*>(user)); };
        }
    }
    printf("[capture] ide timing: %s%s\n", systems::xbox::ide_timing_name(sys.hw->ide_timing),
           sys.hw->ide_timing != opt.ide_timing ? " (instant ignored: the network is on)" : "");
    // The --hdd image, else a formatted hard disk: for a retail kernel the
    // persistent retail disk in the hard disk directory (temporary per run
    // unless XERMU_HDD_DIR is set), for the guest kernel its disk in RAM.
    systems::xbox::MachineHdd title_disk;
    if (std::string err; xkernel && !systems::xbox::attach_hdd(sys, title_disk, cfg, lle, err)) {
        printf("[capture] hard disk image: %s\n[capture] RESULT end=boot-failed steps=0 images=0\n", err.c_str());
        return 2;
    }
    if (xkernel)
        if (const std::string m = systems::xbox::provide_hdd_dashboard(sys, cfg); !m.empty()) printf("[capture] %s\n", m.c_str());
    // The machine's RAM to the renderer, whose pusher becomes the push
    // buffer's only consumer; again for the machine a relaunch boots.
    systems::xbox::PusherSync pusher_sync;   // DMA_GET reads may run the pusher
    GuestDebug guest_debug;   // XERMU_BREAK*, XERMU_WATCH* (see guest_debug.hpp)
    guest_debug.configure_from_env();
    KernelCallMeter kcall_meter;   // XERMU_KCALL_METER (see kernel_call_meter.hpp)
    if (xkernel && !guest_debug.active()) kcall_meter.configure_from_env();
    std::unique_ptr<GdbStub> gdb;   // --gdb
    auto attach_machine = [&]() {
        sys.hw->nv2a.gpu_pusher = true;
        guest_debug.attach(*sys.exec);
        kcall_meter.attach(*sys.exec, &sys.hw->device_time);
        if (gdb) gdb->attach(*sys.exec);
#ifdef _WIN32
        const int ram_fd = -1;
        void* const ram_section = sys.exec->fastmem_window.section;   // zero-copy import
#else
        const int ram_fd = sys.exec->fastmem_window.memfd;   // zero-copy import
        void* const ram_section = nullptr;
#endif
        if (!renderer.attach_guest_ram(sys.exec->phys, sys.hw->ram_size, ram_fd, ram_section)) return false;
        renderer.set_ram_watch(systems::xbox::Nv2aTexCache::ram_watch_of(*sys.exec));
        pusher_sync = systems::xbox::PusherSync();
        pusher_sync.install(renderer, sys.hw->nv2a);
        pusher_sync.end_slice_user = sys.exec.get();
        pusher_sync.end_slice = [](void* u) { static_cast<Executor*>(u)->request_exit(); };
        pusher_sync.install_write_flush(*sys.exec);
        pusher_sync.install_lag(sys.hw->events, &sys.hw->device_time);   // (XERMU_GPU_MODEL=sync: off)
        sys.hw->nv2a_save = pusher_sync.save_link();   // (save states: the PGRS section)
        return true;
    };
    if (!attach_machine()) {
        printf("[capture] RESULT end=vulkan-failed steps=0 images=0\n");
        return 3;
    }
    // Rolling snapshots (--snapshot-every) and the GDB monitor's states:
    // written on the writer's thread; their folder.
    frontend::SnapshotWriter snap_writer;
    MonitorState monitor;
    monitor.dir = opt.snapshot_dir.empty() ? frontend::path_to_utf8(frontend::path_from_utf8(opt.out) / "snapshots")
                                           : opt.snapshot_dir;
    monitor.writer = &snap_writer;
    if (opt.gdb_port >= 0) {
        auto allow = [](std::string* why) { return systems::xbox::online_safe_allows("The debugger", why); };
        std::string err;
        if (guest_debug.active()) err = "XERMU_BREAK / XERMU_WATCH are set: one debugger at a time";
        else if (!allow(&err)) {}
        else {
            gdb = std::make_unique<GdbStub>();
            gdb->allow = allow;
            gdb->monitor = &monitor_command;
            gdb->monitor_user = &monitor;
            if (!gdb->listen(uint16_t(opt.gdb_port), &err)) gdb.reset();
        }
        if (!gdb) {
            printf("[capture] gdb: %s\n[capture] RESULT end=gdb-failed steps=0 images=0\n", err.c_str());
            return 2;
        }
        if (!xkernel) {   // HLE threads: a thread's own run is its FS base (its KPCR)
            gdb->thread_user = &sys;
            gdb->thread_id = [](void* u) {
                const auto& s = *static_cast<systems::xbox::XboxSystem*>(u);
                return s.in_callback ? 0u : s.exec->ctx.fs_base;
            };
            // A stop between slices: the current thread's saved context (a
            // run restores it from its slot).
            gdb->slice_user = &sys;
            gdb->on_slice_stop = [](void* u, bool leave) {
                auto& s = *static_cast<systems::xbox::XboxSystem*>(u);
                if (s.current_thread < 0) return;   // none yet: the Executor's context becomes thread 0
                if (leave) s.save_thread(s.current_thread);
                else s.restore_thread(s.current_thread);
            };
        }
        gdb->attach(*sys.exec);
        printf("[capture] gdb: listening on 127.0.0.1:%u, waiting for a debugger\n", unsigned(gdb->port()));
        fflush(stdout);
        gdb->wait_for_client();   // the guest stops at the first instruction it runs
    }
    if (pusher_sync.lag)
        printf("[capture] gpu model: lag, %llu device ticks%s\n", (unsigned long long)pusher_sync.lag->lag,
               pusher_sync.lag->threaded ? ", render thread" : "");
    // A guest kernel's HLT runs the pusher over what the CPU queued
    // (Nv2aState::sync_for_halt).  Not under HLE: its scheduler accounts for
    // idle time and syncs the GPU itself.
    if (xkernel) {
        sys.exec->halt_hook = &systems::xbox::Nv2aState::sync_for_halt;
        sys.exec->halt_hook_user = &sys.hw->nv2a;
    }

    // Save states (save_state.hpp), when asked for: the boot is marked once
    // the machine is set up (again after a relaunch), and --load-state
    // loads before the first step.  The key's host part: the GPU model and
    // the input script.
    const bool states = !opt.save_at.empty() || !opt.load_state.empty() || opt.snapshot_every > 0 || gdb != nullptr;
    systems::xbox::XboxOptions state_opts = cfg.options;   // the running machine's (a relaunch: its plan's)
    auto state_id = [&] {
        systems::xbox::SaveStateIdentity id = sys.state_id;
        id.gpu_model = pusher_sync.state_key();
        id.input_script = opt.input.digest();
        return id;
    };
    if (states && !xkernel) systems::xbox::save_state_mark_boot(*sys.exec, *sys.hw);
    if (!load_bytes.empty()) {
        std::string err;
        if (!systems::xbox::save_state_load(*sys.exec, *sys.hw, state_opts, state_id(), load_bytes.data(), load_bytes.size(),
                                            err)) {
            printf("[capture] %s\n[capture] RESULT end=load-refused steps=0 images=0\n", err.c_str());
            return 2;
        }
        sys.hw->device_threads = state_opts.device_threads;   // on again as set: the caller's job (save_state.hpp)
        printf("[capture] loaded %s: guest %.3f s\n", opt.load_state.c_str(),
               double(sys.hw->device_time) / systems::xbox::DEVICE_TICKS_PER_SECOND);
    }

    uint32_t images = 0, step = 0;
    std::vector<uint8_t> rgba;
    auto capture = [&](const char* tag, const char* fixed_name = nullptr) {
        pusher_sync.lag_barrier();   // (the lag model: what is pending commits first)
        systems::xbox::DisplayMode m = systems::xbox::display_mode(sys.hw->nv2a);
        pusher_sync.prepare_display();
        systems::xbox::update_display(renderer, sys.hw->nv2a);   // display mode and video overlay
        char name[64];
        if (fixed_name) snprintf(name, sizeof name, "%s", fixed_name);
        else snprintf(name, sizeof name, "step_%06u%s", step, tag);
        std::string base = opt.out + "/" + name;
        if (capture_scanout(vk, renderer, m.width, m.height, rgba) &&
            write_rgb_png(base + ".png", m.width, m.height, rgba))
            ++images;
        if (opt.ramfb) {
            ram_framebuffer(sys.exec->phys, sys.hw->ram_size, m, rgba);
            if (write_rgb_png(base + "_ramfb.png", m.width, m.height, rgba)) ++images;
        }
        auto* c = renderer.ctl();
        fprintf(stderr, "[capture] step %u: %ux%u fb=0x%08X pitch=%u  methods=%u draws=%u clears=%u batches=%u errors=%u\n",
                step, m.width, m.height, m.start, m.pitch, c->stat_methods, c->stat_draws,
                c->stat_clears, c->stat_batches, c->error);
        const auto o = systems::xbox::overlay_state(sys.hw->nv2a);
        fprintf(stderr, "[capture]   surface color=0x%08X pitch=%u fmt=0x%X clip=%u,%u %ux%u dispatch=%u,%u,%u\n",
                c->batch_surface[0], c->batch_surface[1], c->batch_surface[2], c->batch_surface[3],
                c->batch_surface[4], c->batch_surface[5], c->batch_surface[6],
                c->dispatch[0], c->dispatch[1], c->dispatch[2]);
        fprintf(stderr, "[capture]   ramht=0x%08X pramin_base=0x%08X zpass count %u\n",
                c->ramht, c->pramin_base, c->zpass_count);
        fprintf(stderr, "[capture]   overlay buffer=%X %s at 0x%08X pitch=%u in %ux%u out %u,%u %ux%u key %s\n",
                sys.hw->nv2a.pvideo_regs[systems::xbox::pvideo::BUFFER / 4], o.enabled ? "on" : "off", o.address, o.pitch,
                o.in_width, o.in_height, o.out_x, o.out_y, o.out_width, o.out_height, o.color_key ? "on" : "off");
    };

    const char* end = "steps";
    // Controller 1: the script's sets at their device ticks, its presses
    // between steps (frontend/input_replay.hpp); --record-input writes
    // each change at the tick it takes effect.
    constexpr uint64_t TPS = systems::xbox::DEVICE_TICKS_PER_SECOND;
    frontend::InputReplay replay;
    frontend::InputRecorder recorder;
    if (!opt.record_input.empty() &&
        !recorder.open(opt.record_input, "# Xermu input recording (xermu_capture --record-input): controller 1, T:B=V from "
                                         "guest ms T on (frontend/input_script.hpp)\n# replay: xermu_capture --input-script "
                                         "<this file>, with the recording's other options\n")) {
        printf("[capture] cannot record input to %s\n", opt.record_input.c_str());
        return 2;
    }
    // --frame-advance: a pause at each of N vblanks, logged.
    struct FrameStops {
        systems::xbox::FrameAdvance fa;
        uint32_t left = 0, done = 0;
        uint64_t* base = nullptr;
        systems::xbox::XboxHardware* hw = nullptr;
    } stops;
    auto frame_stop = [](void* u, uint64_t vblank) {
        auto& f = *static_cast<FrameStops*>(u);
        printf("[capture] frame advance %u: vblank %llu, guest tick %llu\n", ++f.done, (unsigned long long)vblank,
               (unsigned long long)(*f.base + f.hw->device_time));
        if (--f.left) f.fa.step(1);
    };
    bool captured_last = false;
    // Guest time across relaunches: each machine's clock starts at zero, so
    // the time of those before is added (--press-ms, --capture-every-ms,
    // --guest-seconds and the RESULT count the whole run).
    uint64_t guest_base = 0;
    auto guest_ticks = [&]() { return guest_base + sys.hw->device_time; };
    stops.base = &guest_base;
    auto start_machine_input = [&]() {   // (again on a relaunched machine)
        if (!opt.input.empty())
            replay.start(opt.input, sys.hw->events, sys.hw->pads[0], TPS, guest_base, recorder.on() ? &recorder : nullptr);
        stops.hw = sys.hw;
        if (opt.frame_advance_n) {
            stops.fa.watch(sys.hw->nv2a.vblank_count, frame_stop, &stops);
            sys.hw->frame_advance = &stops.fa;
        }
    };
    start_machine_input();
    uint32_t shown_start = 0;     // --progress: the CRTC start address last seen
    uint64_t shown_frames = 0;    // and how often it changed
    std::string relaunches;   // for the RESULT: the images relaunched into
    unsigned relaunch_count = 0;
    uint64_t next_ms_capture = opt.capture_every_ms;   // --capture-every-ms: the next guest ms
    // Debug: XERMU_TRACE_AT_STEP=N enables the instruction trace once step N
    // is reached, then runs XERMU_TRACE_INSNS (default 4000) instructions at a
    // small step size and stops.  Used to inspect a hang in situ.
    const char* trace_at_env = getenv("XERMU_TRACE_AT_STEP");
    const uint32_t trace_at_step = trace_at_env ? uint32_t(atoi(trace_at_env)) : 0;
    const char* trace_n_env = getenv("XERMU_TRACE_INSNS");
    const uint32_t trace_insns = trace_n_env ? uint32_t(atoi(trace_n_env)) : 4000;
    bool tracing = false;
    systems::xbox::RealtimePacer pacer(systems::xbox::DEVICE_TICKS_PER_SECOND);   // online: real time
    // Rolling snapshots: when the next is due; off after a refusal (printed
    // once) or when the disk would run low (the writer says so).
    frontend::SnapshotClock snap_clock;
    snap_clock.start(uint64_t(opt.snapshot_every * 1000 + 0.5), guest_ticks() * 1000 / TPS);
    bool snap_stopped = false;
    std::atomic<bool> snap_no_room{false};
    auto save_options = [&]() {
        systems::xbox::SaveStateOptions so;
        so.timestamp = 0;   // no wall time: the same run gives the same file
        so.version = version;
        so.drain.push_back({&systems::xbox::PusherSync::drain_for_save, &systems::xbox::PusherSync::save_busy, &pusher_sync});
        return so;
    };
    while (step < opt.steps) {
        renderer.raster = step >= opt.raster_from;
        if (trace_at_step && step >= trace_at_step && !tracing) {
            // One-shot memory dump for hang diagnosis.  XERMU_DUMP_VA / _PA =
            // comma-separated hex addresses (*A+O: through the pointer at A);
            // dumps 16 dwords from each.
            auto dump = [&](const char* what, uint32_t a, bool phys) {
                uint32_t pa = phys ? a : unpaged_alias(sys.exec->ctx, a);
                fprintf(stderr, "[dump] %s %s=0x%08X pa=0x%08X:", what, phys ? "pa" : "va", a, pa);
                for (int i = 0; i < 16; ++i) {
                    uint32_t v = 0;
                    if (pa + 4 <= sys.hw->ram_size) memcpy(&v, sys.exec->phys + pa + i * 4, 4);
                    fprintf(stderr, " %08X", v);
                }
                fprintf(stderr, "\n");
            };
            for (const char* ev : {"XERMU_DUMP_VA", "XERMU_DUMP_PA"}) {
                const char* s = getenv(ev);
                if (!s) continue;
                std::string list = s;
                size_t p = 0;
                while (p < list.size()) {
                    size_t q = std::min(list.find(',', p), list.size());
                    // "*A+O": the dword at A (a pointer) plus offset O.
                    std::string t = list.substr(p, q - p);
                    const bool deref = !t.empty() && t[0] == '*';
                    char* end = nullptr;
                    uint32_t a = uint32_t(strtoul(t.c_str() + (deref ? 1 : 0), &end, 16));
                    if (deref) {
                        const uint32_t pa = ev[11] == 'P' ? a : unpaged_alias(sys.exec->ctx, a);
                        uint32_t v = 0;
                        if (pa + 4 <= sys.hw->ram_size) memcpy(&v, sys.exec->phys + pa, 4);
                        a = v + (end && *end == '+' ? uint32_t(strtoul(end + 1, nullptr, 16)) : 0u);
                    }
                    dump(ev, a, ev[11] == 'P');
                    p = q + 1;
                }
            }
            sys.exec->set_insn_trace(InsnTrace::execute);
            opt.step_size = trace_insns;
            tracing = true;
        }
        if (sys.hw->online.active()) pacer.pace(sys.hw->device_time);
        for (const auto& pa : opt.panel) {      // the front panel as the script says
            if (pa.step != step) continue;
            systems::xbox::SmbusState& smb = sys.hw->smbus;
            if (pa.action == "eject") smb.smc.press_eject();
            else if (pa.action == "power") smb.smc.press_power();
            else if (pa.action.rfind("insert=", 0) == 0) {
                const std::string file = pa.action.substr(7);
                if (!xkernel) {   // the HLE kernel's title media
                    auto image = std::make_shared<xbe::XisoImage>();
                    std::string err;
                    if (image->open(file, err)) sys.hle_heap.fs.set_dvd_image(image);
                    else printf("[capture] panel: %s: %s\n", file.c_str(), err.c_str());
                } else {
                    std::string err;
                    if (vfs::FilePtr disc = systems::xbox::media::open_disc_image(file, err)) sys.hw->ide.dvd.insert_disc(disc);
                    else printf("[capture] panel: %s: %s\n", file.c_str(), err.c_str());
                }
            }
            printf("[capture] panel step %u: %s; tray state %02X\n", step, pa.action.c_str(), smb.smc.tray_state());
        }
        if (!opt.input.empty())                 // controller 1 as the script says
            replay.presses(frontend::script_us_of_tick(guest_ticks(), TPS), step);
        if (recorder.on()) recorder.record(frontend::script_us_of_tick(guest_ticks(), TPS), sys.hw->pads[0]);
        if (opt.frame_advance_n && !stops.done && !stops.fa.armed() &&
            guest_ticks() * 1000 / TPS >= opt.frame_advance_ms) {
            stops.left = opt.frame_advance_n;
            stops.fa.step(1);
        }
        if (!opt.sbc.sets.empty())              // the Steel Battalion controller as --sbc says
            opt.sbc.apply(guest_ticks() * 1'000'000 / systems::xbox::DEVICE_TICKS_PER_SECOND, sys.hw->sbc);
        if (guest_debug.active()) guest_debug.poll();
        kcall_meter.poll();
        if (gdb) gdb->poll();
        if (gdb && gdb->killed()) { end = "gdb-kill"; break; }
        bool alive;
        if (xkernel) {   // a kernel of its own: plain execution, real interrupts
            sys.exec->ctx.halted = false;
            sys.exec->run(sys.exec->ctx.eip, opt.step_size);
            alive = !(sys.exec->ctx.halted && !sys.exec->ctx.virtual_if) && !sys.exec->shutdown;   // halted with interrupts off
        } else {
            alive = systems::xbox::run_step(sys, opt.step_size);
        }
        ++step;
        if (tracing) { end = "trace-done"; break; }
        if (gdb && gdb->killed()) { end = "gdb-kill"; break; }
        // The kernel's SMC POWER write: shut down, the console is off.
        if (sys.hw->smbus.smc.power_request.load(std::memory_order_acquire) & chip::pic16lc_smc::POWER_SHUTDOWN) {
            capture("");
            captured_last = true;
            end = "powered-off";
            break;
        }
        // (The lag model runs the pusher at the kicks and releases instead.)
        if (!pusher_sync.lag) {
            sys.hw->nv2a.s0.runs_by_cause[systems::xbox::Nv2aS0Stats::STEP].add();
            systems::xbox::run_gpu_pusher(renderer, sys.hw->nv2a);
        }
        captured_last = false;
        if (opt.capture_at.count(step) || (opt.capture_every && step % opt.capture_every == 0)) {
            capture("");
            captured_last = true;
        }
        if (opt.capture_every_ms) {   // the first step at or past each multiple of T guest ms
            const uint64_t now_ms = guest_ticks() * 1000 / systems::xbox::DEVICE_TICKS_PER_SECOND;
            if (now_ms >= next_ms_capture) {
                const uint64_t at = now_ms / opt.capture_every_ms * opt.capture_every_ms;
                char name[32];
                snprintf(name, sizeof name, "guest_%07llu", (unsigned long long)at);
                capture("", name);
                captured_last = true;
                next_ms_capture = at + opt.capture_every_ms;
            }
        }
        for (Options::SaveAt& sa : opt.save_at) {   // --save-state-at: at the end of this step
            if (sa.done || guest_ticks() * 1000 / TPS < sa.ms) continue;
            if (!save_in_flight(sys).holds(sa.when)) continue;   // --save-state-when
            systems::xbox::SaveStateOptions so;
            so.timestamp = 0;   // no wall time: the same run gives the same file
            so.version = version;
            so.drain.push_back({&systems::xbox::PusherSync::drain_for_save, &systems::xbox::PusherSync::save_busy,
                                &pusher_sync});
            std::vector<uint8_t> out;
            std::string err;
            if (sa.barrier) {   // (the pending runs' commit events stay queued: NVLG)
                const char* busy = systems::xbox::PusherSync::save_busy(&pusher_sync);
                if (!busy || !systems::xbox::PusherSync::save_not_settled(busy)) continue;
                pusher_sync.lag_barrier();
            }
            if (!systems::xbox::save_state_save(*sys.exec, *sys.hw, state_opts, state_id(), so, out, err)) {
                // The GPU's lag model not settled: the next step tries again
                // (it settles within a fraction of a millisecond of guest time).
                if (systems::xbox::PusherSync::save_not_settled(err)) continue;
                sa.done = true;
                printf("[capture] step %u: state not saved: %s\n", step, err.c_str());
                continue;
            }
            sa.done = true;
            sys.hw->device_threads = state_opts.device_threads;   // on again as set: the caller's job (save_state.hpp)
            std::ofstream f(frontend::path_from_utf8(sa.file), std::ios::binary);
            f.write(reinterpret_cast<const char*>(out.data()), std::streamsize(out.size()));
            printf("[capture] step %u: state %s %s at guest %.3f s (asked %.3f s; %zu bytes; in flight: %s)\n", step,
                   f.good() ? "saved to" : "NOT WRITTEN to", sa.file.c_str(), double(guest_ticks()) / TPS,
                   double(sa.ms) / 1000, out.size(), save_in_flight(sys).str().c_str());
        }
        if (snap_no_room.load() && !snap_stopped) snap_stopped = true;   // (the writer printed why)
        if (!snap_stopped && snap_clock.due(guest_ticks() * 1000 / TPS)) {   // --snapshot-every
            std::vector<uint8_t> out;
            std::string err;
            if (gdb) gdb->lift_hooks();   // (the debugger's breakpoints are not the guest's)
            const bool saved = systems::xbox::save_state_save(*sys.exec, *sys.hw, state_opts, state_id(), save_options(), out, err);
            if (gdb) gdb->restore_hooks();
            if (saved) {
                sys.hw->device_threads = state_opts.device_threads;   // on again as set: the caller's job (save_state.hpp)
                const uint64_t ms = guest_ticks() * 1000 / TPS;
                snap_clock.taken(ms);
                frontend::SnapshotWriter::Job j;
                j.path = frontend::path_to_utf8(frontend::path_from_utf8(monitor.dir) / frontend::snapshot_name(ms));
                j.bytes = std::move(out);
                j.keep = opt.snapshot_keep;
                j.min_free = opt.snapshot_min_free;
                j.done = [&snap_no_room, s = step](frontend::SnapshotWriter::Result r, const std::string& note,
                                                   const std::vector<std::string>& removed) {
                    std::string gone;
                    for (const std::string& n : removed) gone += (gone.empty() ? "; removed " : ", ") + n;
                    if (r == frontend::SnapshotWriter::Result::NoRoom) {
                        snap_no_room = true;
                        printf("[capture] step %u: rolling snapshots stop: %s\n", s, note.c_str());
                    } else {
                        printf("[capture] step %u: snapshot %s%s\n", s, note.c_str(), gone.c_str());
                    }
                    fflush(stdout);
                };
                snap_writer.post(std::move(j));
            } else if (!systems::xbox::PusherSync::save_not_settled(err)) {   // (not settled: the next step tries again)
                snap_stopped = true;
                printf("[capture] step %u: rolling snapshots stop: %s\n", step, err.c_str());
            }
        }
        if (monitor.op != MonitorState::NONE) {   // gdb's monitor save-state / load-state, then a stop
            const bool save = monitor.op == MonitorState::SAVE;
            std::string msg, err;
            bool again = false, loaded = false;
            if (gdb) gdb->lift_hooks();
            if (save) {
                std::vector<uint8_t> out;
                if (!systems::xbox::save_state_save(*sys.exec, *sys.hw, state_opts, state_id(), save_options(), out, err)) {
                    again = systems::xbox::PusherSync::save_not_settled(err);
                    msg = "save-state: " + err;
                } else {
                    sys.hw->device_threads = state_opts.device_threads;
                    char b[96];
                    snprintf(b, sizeof b, " at guest %.3f s (%zu bytes)", double(guest_ticks()) / TPS, out.size());
                    msg = frontend::write_state_file(monitor.path, out, err) ? "save-state: saved " + monitor.path + b
                                                                              : "save-state: " + err;
                }
            } else if (!opt.input.empty() || recorder.on()) {
                msg = "load-state: refused: not while an input script replays or input is recorded (they follow the run's time)";
            } else {
                std::ifstream f(frontend::path_from_utf8(monitor.path), std::ios::binary);
                const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                if (!systems::xbox::save_state_load(*sys.exec, *sys.hw, state_opts, state_id(), bytes.data(), bytes.size(), err)) {
                    msg = "load-state: " + err;
                } else {
                    sys.hw->device_threads = state_opts.device_threads;
                    loaded = true;
                    char b[64];
                    snprintf(b, sizeof b, ": guest %.3f s", double(guest_ticks()) / TPS);
                    msg = "load-state: loaded " + monitor.path + b;
                }
            }
            if (gdb) gdb->restore_hooks();
            if (!again) {
                monitor.op = MonitorState::NONE;
                if (loaded) {   // the run goes on from the state's time
                    const uint64_t now_ms = guest_ticks() * 1000 / TPS;
                    if (opt.capture_every_ms) next_ms_capture = (now_ms / opt.capture_every_ms + 1) * opt.capture_every_ms;
                    snap_clock.taken(now_ms);
                    if (gdb) gdb->attach(*sys.exec);   // (its breakpoints again; steps and continues in flight dropped)
                }
                printf("[capture] step %u: %s\n", step, msg.c_str());
                fflush(stdout);
                if (gdb) {
                    gdb->console(msg + "\n");
                    gdb->stop_now();
                    if (gdb->killed()) { end = "gdb-kill"; break; }
                }
            }
        }
        if (!alive) {
            end = "halted";
            // A relaunch (XLaunchNewImage): under HLE the image it names
            // boots, as in the frontend (relaunch.hpp), and the run goes on.
            if (sys.hle_heap.relaunch.pending) {
                end = "relaunch";
                const systems::xbox::RelaunchPlan plan = systems::xbox::plan_relaunch_carrying(sys.hle_heap, *sys.exec, cfg, sys.hw->board);
                const bool follow = plan.ok && !xkernel && relaunch_count < 16;
                fprintf(stderr, "%s%s\n", plan.message.c_str(),
                        plan.ok && !follow ? " (not followed by the capture)" : "");
                if (follow) {
                    capture("_relaunch");   // the last image before it
                    guest_base += sys.hw->device_time;
                    pusher_sync.lag_stop();   // (the render thread, before the RAM goes)
                    vkDeviceWaitIdle(vk.device);
                    renderer.attach_guest_ram(nullptr, 0);   // detach before the RAM goes
                    sys.shutdown();
                    pusher_sync = systems::xbox::PusherSync();
                    sys = systems::xbox::XboxSystem();
                    ++relaunch_count;
                    relaunches += (relaunches.empty() ? "" : ",") +
                                  (plan.cfg.image_nt_path.empty() ? plan.cfg.xbe_path : plan.cfg.image_nt_path);
                    printf("[capture] step %u: relaunch %u into %s\n", step, relaunch_count,
                           plan.cfg.image_nt_path.empty() ? plan.cfg.xbe_path.c_str() : plan.cfg.image_nt_path.c_str());
                    if (!systems::xbox::boot_hle(sys, plan.cfg)) { end = "boot-failed"; break; }
                    if (!attach_machine()) { end = "vulkan-failed"; break; }
                    start_machine_input();
                    state_opts = plan.cfg.options;
                    if (states) systems::xbox::save_state_mark_boot(*sys.exec, *sys.hw);
                    end = "steps";
                    continue;
                }
            }
            break;
        }
        double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        const double guest = double(guest_ticks()) / systems::xbox::DEVICE_TICKS_PER_SECOND;
        // Displayed frames (with --progress): changes of the CRTC's start
        // address seen at step ends, i.e. the guest's flips to a new buffer
        // (a step is shorter than a frame).
        if (opt.progress && sys.hw) {
            const uint32_t start = sys.hw->nv2a.pcrtc_regs[systems::xbox::pcrtc::START / 4];
            if (start != shown_start) { shown_start = start; ++shown_frames; }
        }
        if (opt.progress && step % opt.progress == 0)
            printf("[capture] progress step=%u guest=%.3f seconds=%.2f frames=%llu\n", step, guest, secs,
                   (unsigned long long)shown_frames);
        if (opt.time_limit > 0 && secs >= opt.time_limit) { end = "time-limit"; break; }
        if (xermu::stop_requested()) { end = "stop"; break; }   // SIGTERM etc.: the clean end below
        if (opt.guest_seconds > 0 && guest >= opt.guest_seconds) { end = "guest-seconds"; break; }
        if (opt.end_after_saves && !opt.save_at.empty() &&
            std::all_of(opt.save_at.begin(), opt.save_at.end(), [](const Options::SaveAt& sa) { return sa.done; })) {
            end = "saved";
            break;
        }
    }
    snap_writer.flush();   // (the rolling snapshots on disk before the RESULT)
    if (gdb) gdb->exited(0);
    if (!sys.hw) {   // a relaunch that did not boot: no machine left to report on
        printf("[capture] RESULT end=%s steps=%u images=%u relaunches=%u into=%s\n", end, step, images,
               relaunch_count, relaunches.c_str());
        fflush(stdout);
        return 1;
    }
    xermu::log_stop_request();
    if (!captured_last && !xermu::stop_requested()) capture("_last");
    pusher_sync.lag_stop();   // (the render thread: its jobs are done, the counters below final)

    auto* c = renderer.ctl();
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    printf("[capture] texture cache RAM watch: %llu write faults\n",
           (unsigned long long)sys.exec->ram_watch_faults.load());
    printf("[capture] GPU write flushes: %llu (CPU stores that ran the pending push buffer first)\n",
           (unsigned long long)sys.hw->nv2a.write_flushes);
    if (const auto& sp = renderer.surf_pool; sp.skipped + sp.loaded)
        printf("[capture] surface residency: %llu loads skipped (%llu from pool entries), %llu loaded (CPU-known batches); "
               "%u entries, %llu MB, %llu evictions\n", (unsigned long long)sp.skipped, (unsigned long long)sp.pool_hits,
               (unsigned long long)sp.loaded, sp.count, (unsigned long long)(sp.bytes >> 20), (unsigned long long)sp.evicted);
    if (const auto& ts = renderer.texcache.stats; ts.lookups)
        printf("[capture] texture cache: %llu lookups, %llu decodes (%llu Mtexels), %llu after a parsed RAM write "
               "(%llu Mtexels), %llu linear (%llu Mtexels), %llu host image fills, %llu read from RAM after a write, "
               "%llu sampled from a resident target, %llu decodes it saved\n",
               (unsigned long long)ts.lookups, (unsigned long long)ts.decodes, (unsigned long long)(ts.decoded_texels >> 20),
               (unsigned long long)ts.decodes_written, (unsigned long long)(ts.texels_written >> 20),
               (unsigned long long)ts.decodes_linear, (unsigned long long)(ts.texels_linear >> 20),
               (unsigned long long)ts.image_copies, (unsigned long long)ts.direct_written,
               (unsigned long long)ts.pool_stages, (unsigned long long)ts.pool_decodes);
    if (const auto& ts = renderer.texcache.stats; ts.snapshots || ts.snapshot_full || ts.snapshot_hazards)
        printf("[capture] texture source snapshots: %llu (%llu MB, %.1f ms copying, at most %u KB per batch); "
               "decodes from guest RAM: %llu no room, %llu GPU writes pending (%llu from a resident target, "
               "%llu sent back to RAM by a reload)\n",
               (unsigned long long)ts.snapshots, (unsigned long long)(ts.snapshot_bytes >> 20), double(ts.snapshot_ns) * 1e-6,
               ts.snapshot_max_batch_bytes >> 10, (unsigned long long)ts.snapshot_full,
               (unsigned long long)ts.snapshot_hazards, (unsigned long long)ts.surface_decodes,
               (unsigned long long)ts.surface_reloaded);
    if (renderer.arena_data[0].dwords) {
        std::string sizes;
        for (uint32_t s = 0; s < renderer.state_slots; ++s)
            sizes += (s ? "/" : "") + std::to_string(renderer.arena_data[s].dwords >> 18);
        printf("[capture] vertex arena: %s MB per state slot (%s), %llu grows, %llu batches did not fit "
               "(their overflow read guest RAM)\n", sizes.c_str(), renderer.arena_device_local ? "device-local" : "system memory",
               (unsigned long long)renderer.arena_grows, (unsigned long long)renderer.arena_full_batches);
    }
    if (sys.exec->gpu_guard_pages_set.load())
        printf("[capture] GPU write guards: %llu pages guarded, %llu accesses met one (%llu a kick's pending one, %.1f ms)\n",
               (unsigned long long)sys.exec->gpu_guard_pages_set.load(), (unsigned long long)sys.exec->gpu_guard_faults.load(),
               (unsigned long long)sys.exec->gpu_pending_faults.load(), double(sys.exec->gpu_pending_ns.load()) * 1e-6);
    {
        std::string k;
        for (int i = 0; i < 8; ++i)
            if (const uint64_t n = sys.exec->gpu_flush_kind_n[i].load()) {
                char b[96];
                snprintf(b, sizeof b, " %s%s%s%s %llu (%.1f ms)", i & 1 ? "S" : "", i & 2 ? "T" : "", i & 4 ? "V" : "",
                         i ? "" : "-", (unsigned long long)n, double(sys.exec->gpu_flush_kind_ns[i].load()) * 1e-6);
                k += b;
            }
        if (!k.empty()) printf("[capture] full GPU flushes by page kind (S surface, T texture, V vertex on RAM):%s\n", k.c_str());
    }
    printf("[capture] RAM protection: %llu mprotect calls (%llu page calls unmerged); watch faults: %llu flush, "
           "%llu gpu-read lift, %llu other\n",
           (unsigned long long)sys.exec->mprotect_calls.load(), (unsigned long long)sys.exec->mprotect_pages.load(),
           (unsigned long long)sys.exec->watch_fault_flush.load(),
           (unsigned long long)sys.exec->watch_fault_gpu_read.load(),
           (unsigned long long)sys.exec->watch_fault_other.load());
    printf("[capture] GPU-read run lifts: %llu (%llu pages lifted by them)\n",
           (unsigned long long)sys.exec->gpu_run_lifts.load(), (unsigned long long)sys.exec->gpu_run_pages.load());
    {
        // The render-thread design's S0 counters (nv2a_s0_stats.hpp).
        systems::xbox::Nv2aS0Snapshot s0 = systems::xbox::s0_snapshot(renderer, sys.hw->nv2a);
        systems::xbox::s0_exec_counters(*sys.exec, s0);
        printf("%s", s0.format("[capture] S0 ").c_str());
    }
    {
        // Where the pusher stands at the end: a hang shows here whether it
        // waits on GET == PUT, a trap (PGRAPH ERROR not acknowledged / FIFO
        // access off), a flip stall (SURFACE READ_3D == WRITE_3D) or an error.
        namespace xb = systems::xbox;
        const auto& n = sys.hw->nv2a;
        const uint32_t surf = n.pgraph_regs[xb::pgraph_ctl::SURFACE / 4];
        printf("[capture] pusher at end: GET=%08X PUT=%08X DMA_PUSH=%X PUSH0=%X DMA_STATE=%08X status=%u partial=%08X/%u "
               "cache1=%u trap=%d PGRAPH INTR=%08X EN=%08X NSOURCE=%X FIFO=%X TRAPPED=%08X/%08X SURFACE read %u write %u "
               "modulo %u (flip stall %s) PFIFO INTR=%08X PCRTC INTR=%X EN=%X PMC INTR_EN=%X PTIMER INTR=%X EN=%X ALARM=%08X\n",
               n.pfifo_regs[xb::pfifo::CACHE1_DMA_GET / 4], n.pfifo_regs[xb::pfifo::CACHE1_DMA_PUT / 4],
               n.pfifo_regs[xb::pfifo::CACHE1_DMA_PUSH / 4], n.pfifo_regs[xb::pfifo::CACHE1_PUSH0 / 4],
               n.pfifo_regs[xb::pfifo::CACHE1_DMA_STATE / 4], c->status, c->partial_method, c->partial_count,
               c->cache1_count, n.pgraph_trap_pending ? 1 : 0, n.pgraph_regs[xb::pgraph_ctl::INTR / 4],
               n.pgraph_regs[xb::pgraph_ctl::INTR_EN / 4], n.pgraph_regs[xb::pgraph_ctl::NSOURCE / 4],
               n.pgraph_regs[xb::pgraph_ctl::FIFO / 4], n.pgraph_regs[xb::pgraph_ctl::TRAPPED_ADDR / 4],
               n.pgraph_regs[xb::pgraph_ctl::TRAPPED_DATA_LOW / 4], NV_GET(surf, NV_PGRAPH_SURFACE_READ_3D), NV_GET(surf, NV_PGRAPH_SURFACE_WRITE_3D), NV_GET(surf, NV_PGRAPH_SURFACE_MODULO_3D),
               NV_GET(surf, NV_PGRAPH_SURFACE_READ_3D) == NV_GET(surf, NV_PGRAPH_SURFACE_WRITE_3D) ? "holds" : "open", n.pfifo_regs[xb::pfifo::INTR / 4],
               n.pcrtc_regs[xb::pcrtc::INTR / 4], n.pcrtc_regs[xb::pcrtc::INTR_EN / 4], n.pmc_regs[xb::pmc::INTR_EN / 4],
               n.ptimer_regs[xb::ptimer::INTR / 4], n.ptimer_regs[xb::ptimer::INTR_EN / 4],
               n.ptimer_regs[xb::ptimer::ALARM_0 / 4]);
    }
    if (!sys.threads.empty()) fputs(systems::xbox::hle_dump_threads(sys).c_str(), stdout);
    for (const std::string& o : sys.hle_heap.fs.recent_failed_opens()) printf("[capture] failed open: %s\n", o.c_str());
    printf("[capture] RESULT end=%s steps=%u images=%u eip=0x%08X seconds=%.1f guest=%.3f methods=%u draws=%u "
           "clears=%u batches=%u errors=%u ram=%s polls=%llu ide=%s video=%s%s relaunches=%u%s%s\n",
           end, step, images, sys.exec->ctx.eip, secs, double(guest_ticks()) / systems::xbox::DEVICE_TICKS_PER_SECOND,
           c->stat_methods, c->stat_draws, c->stat_clears,
           c->stat_batches, c->error, renderer.ram_imported ? "imported" : "mirrored",
           (unsigned long long)sys.exec->poll_skipped, systems::xbox::ide_timing_name(sys.hw->ide_timing),
           systems::xbox::video_standard_name(sys.hw->video_standard), sys.hw->pal60 ? "+pal60" : "",
           relaunch_count, relaunches.empty() ? "" : " into=", relaunches.c_str());
    fflush(stdout);

    vkDeviceWaitIdle(vk.device);
    renderer.destroy();
    sys.shutdown();
    destroy_target(vk);
    vkDestroyFence(vk.device, vk.fence, nullptr);
    vkDestroyCommandPool(vk.device, vk.pool, nullptr);
    vkDestroyRenderPass(vk.device, vk.pass, nullptr);
    vkDestroyDevice(vk.device, nullptr);
    vkDestroyInstance(vk.instance, nullptr);
    return 0;
}
