#pragma once
// Xbox hardware setup — XboxHardware struct, tick callback, xbox_setup().
#include "xbox_constants.hpp"
#include "cpu/log.hpp"
#include "nv2a.hpp"
#include "nv2a_thread.hpp"
#include "nv2a_pgrs.hpp"
#include "chip/sound/mcpx_apu/mcpx_apu.hpp"
#include "io_activity.hpp"
#include "devices/usb/xid_gamepad.hpp"
#include "devices/usb/steel_battalion.hpp"
#include "nvnet.hpp"
#include "ram_mirror.hpp"
#include "pci.hpp"
#include "pci_bars.hpp"
#include "board_profiles.hpp"
#include "smbus.hpp"
#include "eeprom.hpp"
#include "chips.hpp"
#include "misc_io.hpp"
#include "io_timing.hpp"
#include "frame_advance.hpp"
#include "core/device_events.hpp"
#include "online_session.hpp"
#include "cpu/executor.hpp"
#include "cpu/cached_stores.hpp"
#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <memory>

namespace systems::inline microsoft::xbox {

// IDE bus timing.  Accurate (default): a DMA transfer completes after its
// bus time at the drive's transfer mode, PIO accesses take the bus cycles
// of the controller's timing registers (io_timing.hpp), and hard disk
// reads take the drive's seek, rotation and media time (ata_controller.hpp, an
// approximation).  Instant: DMA completes at once, PIO accesses cost only
// their PCI transaction and the disk has no mechanics;
// not hardware timing (titles load faster), for quick test runs and as a
// user setting.  Never in effect while the network is on (online_session.hpp).
enum class IdeTiming : uint8_t { Accurate, Instant };

inline const char* ide_timing_name(IdeTiming t) { return t == IdeTiming::Instant ? "instant" : "accurate"; }
inline bool ide_timing_from_name(const char* s, IdeTiming& out) {
    if (!s) return false;
    if (!std::strcmp(s, "accurate")) { out = IdeTiming::Accurate; return true; }
    if (!std::strcmp(s, "instant"))  { out = IdeTiming::Instant;  return true; }
    return false;
}
// XERMU_IDE_TIMING=accurate|instant (default accurate).
inline IdeTiming ide_timing_from_env() {
    IdeTiming t = IdeTiming::Accurate;
    ide_timing_from_name(std::getenv("XERMU_IDE_TIMING"), t);
    return t;
}

// The console's TV standard: the EEPROM factory section's video standard
// (0x58, checksummed at 0x30), which kernels and titles read.  Auto keeps
// the EEPROM's own value (an imported user EEPROM's, else the built-in
// NTSC-M); any other value overwrites 0x58.  PAL-60 is the user section's
// VideoFlags bit 0x00400000 (0x94), meaningful with PAL-I.
enum class VideoStandard : uint8_t { Auto, NtscM, NtscJ, PalI, PalM };

inline const char* video_standard_name(VideoStandard v) {
    switch (v) {
    case VideoStandard::NtscM: return "ntsc-m";
    case VideoStandard::NtscJ: return "ntsc-j";
    case VideoStandard::PalI:  return "pal-i";
    case VideoStandard::PalM:  return "pal-m";
    default:                   return "auto";
    }
}
inline bool video_standard_from_name(const char* s, VideoStandard& out) {
    if (!s) return false;
    for (VideoStandard v : { VideoStandard::Auto, VideoStandard::NtscM, VideoStandard::NtscJ,
                             VideoStandard::PalI, VideoStandard::PalM })
        if (!std::strcmp(s, video_standard_name(v))) { out = v; return true; }
    return false;
}
// XERMU_VIDEO_STANDARD=auto|ntsc-m|ntsc-j|pal-i|pal-m (default auto).
inline VideoStandard video_standard_from_env() {
    VideoStandard v = VideoStandard::Auto;
    video_standard_from_name(std::getenv("XERMU_VIDEO_STANDARD"), v);
    return v;
}
// XERMU_PAL60=1 (default off).
inline bool pal60_from_env() {
    const char* e = std::getenv("XERMU_PAL60");
    return e && (!std::strcmp(e, "1") || !std::strcmp(e, "on") || !std::strcmp(e, "true"));
}
// The EEPROM value of a standard (Auto: NTSC-M's).
inline uint32_t video_standard_eeprom_value(VideoStandard v) {
    switch (v) {
    case VideoStandard::NtscJ: return 0x00400200;
    case VideoStandard::PalI:  return 0x00800300;
    case VideoStandard::PalM:  return 0x00400400;
    default:                   return 0x00400100;
    }
}
// The standard of an EEPROM value, by its standard byte (bits 8-15); an
// unknown one counts as NTSC-M.
inline VideoStandard video_standard_of_eeprom_value(uint32_t v) {
    switch ((v >> 8) & 0xFF) {
    case 2:  return VideoStandard::NtscJ;
    case 3:  return VideoStandard::PalI;
    case 4:  return VideoStandard::PalM;
    default: return VideoStandard::NtscM;
    }
}
static constexpr uint32_t EEPROM_VIDEO_FLAGS = 0x94;            // user section VideoFlags
static constexpr uint32_t EEPROM_VIDEO_FLAG_PAL60 = 0x00400000u;

// Apply a requested standard and PAL-60 choice to a 256-byte EEPROM image.
// Auto leaves 0x58 alone; another value writes it and the factory
// checksum.  PAL-60 exists only with PAL-I: there pal60 sets the bit (and
// the user checksum); with another standard the request is ignored.
// Without pal60, Auto keeps the EEPROM's bit and an explicit standard
// clears it.  `standard` and `pal60_out` get what is in effect (never Auto;
// PAL-60 only with PAL-I).
inline void eeprom_apply_video_standard(uint8_t* e, VideoStandard req, bool pal60, VideoStandard& standard,
                                        bool& pal60_out) {
    auto get = [&](size_t off) { uint32_t v; std::memcpy(&v, e + off, 4); return v; };
    auto put = [&](size_t off, uint32_t v) { std::memcpy(e + off, &v, 4); };
    if (req != VideoStandard::Auto && get(XboxEeprom::VIDEO_STANDARD) != video_standard_eeprom_value(req)) {
        put(XboxEeprom::VIDEO_STANDARD, video_standard_eeprom_value(req));
        put(XboxEeprom::FACTORY_CHECKSUM, XboxEeprom::checksum(e + XboxEeprom::SERIAL, 0x2C));
    }
    standard = video_standard_of_eeprom_value(get(XboxEeprom::VIDEO_STANDARD));
    const uint32_t flags = get(EEPROM_VIDEO_FLAGS);
    uint32_t want = flags;
    if (pal60 && standard == VideoStandard::PalI) want |= EEPROM_VIDEO_FLAG_PAL60;
    else if (!pal60 && req != VideoStandard::Auto) want &= ~EEPROM_VIDEO_FLAG_PAL60;
    if (want != flags) {
        put(EEPROM_VIDEO_FLAGS, want);
        put(XboxEeprom::USER, XboxEeprom::checksum(e + XboxEeprom::USER + 4, 0x5C));
    }
    pal60_out = standard == VideoStandard::PalI && (want & EEPROM_VIDEO_FLAG_PAL60) != 0;
}

inline std::string env_or_empty(const char* name) {
    const char* e = std::getenv(name);
    return e ? std::string(e) : std::string();
}

struct XboxHardware;
struct SaveStateBaseline;   // save_state.cpp
// Plug the devices of XboxOptions::port_devices; false (and `err`) for a
// spec it cannot parse or a device it cannot open (the rest still plug).
bool xbox_plug_port_devices(XboxHardware* hw, const std::string& spec, std::string& err);

struct XboxOptions {
    // Device emulation on device threads (device_events.hpp); false keeps it
    // on the CPU thread, deterministically.  XERMU_DEVICE_THREADS=0 in the
    // environment makes false the default.
    bool device_threads = device_threads_from_env();
    // Guest RAM: 64, 128 or 256 MB (0 = the executor's ram_size as it is,
    // GUEST_RAM_SIZE by default).  Applied by the boot functions before the
    // machine is built (apply_ram_size).
    uint32_t ram_size = 0;
    // Host networking for the NIC: off (no cable), the user-mode NAT, or a
    // bridge to the host tap device tap_name.  XERMU_NET=nat or tap:NAME in
    // the environment makes that the default.
    NetworkMode network = network_mode_from_env();
    std::string tap_name = tap_name_from_env();
    // Devices in controller ports instead of the controller, as
    // "PORT:KIND[,...]" (port 1-4): "sbc" the Steel Battalion controller,
    // "usb:VID:PID" a host USB device passed through (usb_passthrough.hpp).
    // XERMU_PORT_DEVICES in the environment sets the default; none by
    // default.
    std::string port_devices = env_or_empty("XERMU_PORT_DEVICES");
    // The console board (board_profiles.hpp), as resolve_board chose it:
    // its MCPX and NV2A revisions, SMC version and video encoder.
    BoardChoice board;
    // The video encoder on the SMBus (smbus.hpp), when it overrides the
    // board's: Conexant at 0x45, Focus at 0x6A or Xcalibur at 0x70.
    bool video_encoder_custom = false;
    VideoEncoder video_encoder = VideoEncoder::Conexant;
    // The AV pack in the AV connector (SMC AV_PACK, chip::pic16lc_smc::AVPACK_*): HDTV
    // component, as xemu's default.
    uint8_t av_pack = chip::pic16lc_smc::AVPACK_HDTV;
    // IDE bus timing (IdeTiming); XERMU_IDE_TIMING in the environment sets
    // the default.
    IdeTiming ide_timing = ide_timing_from_env();
    // The TV standard (VideoStandard; Auto: the EEPROM's own) and PAL-60
    // (true sets the EEPROM bit; false keeps the EEPROM's bit under Auto
    // and clears it with an explicit standard).  XERMU_VIDEO_STANDARD and
    // XERMU_PAL60 in the environment set the defaults.
    VideoStandard video_standard = video_standard_from_env();
    bool pal60 = pal60_from_env();
    // CPU time from the Pentium III cycles of the guest's instructions
    // (cycle time, src/cpu/cycle_cost.hpp) rather than a step per trace
    // dispatch.  boot_xkernel and boot_hle set it: the guest kernels and
    // the HLE kernel run with cycle time.  XERMU_CYCLE_TIME=1 or =0 in the
    // environment overrides it.
    bool cycle_time = false;
};

// The RAM sizes an Xbox can have: 64 MB (retail), 128 MB (development
// kits) and 256 MB (upgraded units).
inline bool xbox_ram_size_valid(uint32_t bytes) {
    return bytes == (64u << 20) || bytes == (128u << 20) || bytes == (256u << 20);
}

// Size the executor's RAM as `opts` asks; before Executor::init.  False
// for an unsupported size.
inline bool apply_ram_size(Executor& exec, const XboxOptions& opts) {
    if (!opts.ram_size) return true;
    if (!xbox_ram_size_valid(opts.ram_size) || opts.ram_size > MAX_GUEST_RAM_SIZE) return false;
    exec.ram_size = opts.ram_size;
    return true;
}

// The MCPX's hidden boot ROM: 512 bytes over the top of the flash's window
// (physical 0xFFFFFE00), where the x86 reset vector is, until the boot code
// hides it.  Loaded from a dump; otherwise the flash shows there.
struct McpxRom {
    static constexpr uint32_t BASE = 0xFFFFFE00u, SIZE = 512;
    uint8_t data[SIZE];
    bool    loaded = false;

    McpxRom() { memset(data, 0xFF, SIZE); }
    bool load(const char* path) {
        FILE* f = fopen(path, "rb");
        if (!f) return false;
        loaded = fread(data, 1, SIZE, f) == SIZE && fgetc(f) == EOF;
        fclose(f);
        return loaded;
    }
};

struct XboxHardware {
    // Declared first, destroyed last: device threads (in the devices below)
    // end before the queue they publish to.
    DeviceEventQueue events;
    DeviceTime       device_time = 0;   // hw ticks so far (the device clock)
    uint64_t         tsc_last = 0;      // last guest TSC read (xbox_guest_tsc)
    const uint32_t*  sub_tick = nullptr; // steps into the next tick (Executor::tick_counter)
    bool             device_threads = false;

    MmioMap     mmio;
    Nv2aState    nv2a;
    Nv2aThread   nv2a_thread;
    chip::McpxApu apu;
    AtaController    ide;
    OhciState   usb0;
    OhciState   usb1;
    NvNetState  nvnet;      // MCPX Ethernet (no backend attached: no cable)
    std::unique_ptr<NetBackend> net;   // after nvnet: stops before the NIC goes
    std::string net_error;              // why the network asked for has no backend ("" none: the frontend's status)
    // Held while the network is connected: online_session_active() (the
    // online-safe gate) and real-time pacing of the device clock.
    OnlineSession online;
    // The IDE timing in effect (XboxOptions::ide_timing; accurate while
    // the network is on).
    IdeTiming ide_timing = IdeTiming::Accurate;
    // The video standard and PAL-60 as asked (XboxOptions) and as in effect
    // in the SMBus EEPROM (xbox_apply_video_standard; never Auto).
    VideoStandard video_standard_requested = VideoStandard::Auto;
    BoardChoice board;   // the board it shows (XboxOptions::board): kept for a relaunch
    bool          pal60_requested = false;
    VideoStandard video_standard = VideoStandard::NtscM;
    bool          pal60 = false;
    // While set, the device clock is held to the wall clock (hw_pace): the
    // emulation thread sets it, so the guest runs at hardware speed and not
    // ahead of real time on a fast host.  Null (xermu_capture offline): the
    // device clock runs as fast as the host executes.
    RealtimePacer* realtime = nullptr;
    // Frame advance (frame_advance.hpp): its pause at the end of a vblank's
    // tick; null: none.  Set only while the guest does not run.
    FrameAdvance* frame_advance = nullptr;
    // Controller ports 1-4: the frontend's input per port, and the
    // controller (hub + XID gamepad) plugged into USB0 while connected.
    XboxPadInput pads[XBOX_PAD_PORTS];
    std::unique_ptr<XboxController> controllers[XBOX_PAD_PORTS];
    // Another device in a controller port instead of the controller (a
    // host device passed through, the Steel Battalion controller:
    // xbox_port_set_device), and the Steel Battalion controller's input.
    std::unique_ptr<device::usb::UsbDevice> port_devices[XBOX_PAD_PORTS];
    device::usb::SbcInput sbc;
    // The 1.0 board's internal hub on USB0 root port 1, the controllers
    // behind it (xbox_apply_board); null on the other boards.
    std::unique_ptr<device::usb::Tusb2046Hub> internal_hub;
    Ac97State   ac97;
    SurroundTap surround;   // host 5.1 output from the GP's rings (presentation only)
    FlashState  flash;
    McpxRom     mcpx_rom;
    cpu_cache::CachedStores flash_cache;   // the CPU's cached stores into the flash's window
    const GuestContext* cpu = nullptr;     // the CPU, for its cache state
    RamAperture aperture;   // NV2A BAR1 view of RAM (0xF0000000)
    PciState    pci;
    PciBarMap   bars;       // where the BAR devices decode (pci_bars.hpp)
    SmbusState  smbus;
    SmbusState  smbus2;     // the second host controller (0xC200): no devices
    PicPair     pic;
    PitState    pit;
    CmosState   cmos;
    MiscIoState misc;
    DmaState    dma;        // the legacy 8237 DMA controllers (never transfer)
    uint8_t     port92 = 0; // System Control Port A
    Ns16550   uart;     // COM1: the LPC SuperIO serial port (debug output)
    AcpiState   acpi;
    uint8_t*    ram = nullptr;
    uint32_t    ram_size = 0;
    uint32_t    tick_accum = 0;     // accumulator for KeTickCount timing
    uint32_t    ke_tick_addr = 0;   // HLE: KeTickCount in guest RAM (0 = none)
    // HLE: KeInterruptTime and KeSystemTime (KSYSTEM_TIME) in guest RAM
    // (0 = none), and the system time at boot (100 ns units since 1601).
    uint32_t    ke_interrupt_time_addr = 0, ke_system_time_addr = 0;
    uint64_t    ke_boot_system_time = 0;
    // Save states (save_state.hpp): the machine as marked at boot.
    std::shared_ptr<SaveStateBaseline> save_baseline;
    // Save states: the renderer's part of the NV2A's state (the PGRS section).
    Nv2aSaveLink nv2a_save;
    XboxHardware() = default;
    XboxHardware(const XboxHardware&) = delete;
    XboxHardware& operator=(const XboxHardware&) = delete;
    ~XboxHardware() { stop_device_threads(); ac97.flush(); }

    // End the device threads (device emulation continues on the CPU thread).
    // Call before guest RAM goes away: Executor::destroy().
    void stop_device_threads() {
        if (apu.worker.threaded())
            xlog::print(xlog::Level::debug,
                        "[dev] APU thread: %llu frames; at a commit %llu were not done, %llu "
                        "of them not started (run on the CPU thread); %llu waits for the GP\n",
                        (unsigned long long)apu.worker.jobs(), (unsigned long long)events.waits(),
                        (unsigned long long)apu.worker.helped(), (unsigned long long)apu.worker.waits());
        apu_stop_thread(apu);
        device_threads = false;
    }

    // Commit the device events that are due (CPU thread).
    void commit_device_events() {
        if (events.has_due(device_time)) events.commit(device_time);
    }
};

// Executor::device_commit_fn: a device thread published an event.
inline void hw_commit_device_events(void* user) {
    static_cast<XboxHardware*>(user)->commit_device_events();
}

// HLE kernel time: KeInterruptTime (since boot) and KeSystemTime (boot time
// + that), in 100 ns units, from the device clock.  KSYSTEM_TIME is
// {LowPart, High1Time, High2Time}: High2Time first, High1Time last, so a
// reader that finds High1Time == High2Time read a whole value (the kernel
// image's KeQuerySystemTime, xbe_loader.hpp, reads it so).
inline void hw_put_kernel_time(XboxHardware* hw) {
    const uint64_t t = hw->device_time;
    const uint64_t since_boot = (t / DEVICE_TICKS_PER_SECOND) * 10'000'000ull +
                                (t % DEVICE_TICKS_PER_SECOND) * 10'000'000ull / DEVICE_TICKS_PER_SECOND;
    auto put_time = [&](uint32_t addr, uint64_t v) {
        if (!addr || addr + 12 > hw->ram_size) return;
        const uint32_t lo = (uint32_t)v, hi = (uint32_t)(v >> 32);
        memcpy(hw->ram + addr + 8, &hi, 4);
        memcpy(hw->ram + addr + 0, &lo, 4);
        memcpy(hw->ram + addr + 4, &hi, 4);
    };
    put_time(hw->ke_interrupt_time_addr, since_boot);
    put_time(hw->ke_system_time_addr, hw->ke_boot_system_time + since_boot);
}

// KeTickCount about once a millisecond, and the kernel time with it.
inline void hw_tick_kernel_time(XboxHardware* hw) {
    // Each tick callback fires once per tick_period instructions (1024).
    // ~733 MHz / 1024 ≈ 716K ticks/s → 716 ticks per ms.
    // Only HLE has a KeTickCount to maintain (the address of its kernel data
    // export, which the XBE loader places after the image); with a real
    // kernel the guest keeps time itself.
    if (hw->ram && hw->ke_tick_addr && ++hw->tick_accum >= 716) {
        hw->tick_accum = 0;
        uint32_t tick = 0;
        memcpy(&tick, hw->ram + hw->ke_tick_addr, 4);
        ++tick;
        memcpy(hw->ram + hw->ke_tick_addr, &tick, 4);
        hw_put_kernel_time(hw);
    }
}

// Real-time pacing (XboxHardware::realtime), from the tick callbacks: every
// device tick passes through them (instruction ticks, HLT and spin bursts,
// HLE waits), so checking every HW_PACE_TICKS ticks (about 1.4 ms of device
// time) keeps the guest within a couple of milliseconds of the wall clock.
// Finer than once per emulation slice: the device time in a slice varies
// widely (each HLT fast-forward adds up to 1024 ticks), and the guest's
// audio, vblanks and timers would come in bursts of a slice.
static constexpr uint64_t HW_PACE_TICKS = 1024;
inline void hw_pace(XboxHardware* hw) {
    if (hw->realtime && hw->device_time % HW_PACE_TICKS == 0) hw->realtime->pace(hw->device_time);
}

inline void hw_tick_callback(void* user) {
    auto* hw = static_cast<XboxHardware*>(user);
    // Advance the device clock; what is now due becomes visible first.
    ++hw->device_time;
    hw_pace(hw);
    hw->commit_device_events();
    hw->pit.advance_to(device_time_cycles(hw->device_time, PitState::PIT_HZ));
    hw->nv2a.tick_timer();
    hw->usb0.tick();
    hw->usb1.tick();
    hw->nvnet.tick();
    apu_device_tick(hw->apu, hw->device_time);
    hw->ac97.device_tick();
    hw->ide.tick(hw->device_time);

    hw->cmos.tick();   // the RTC's interrupts (IRQ 8)

    // NV2A PFIFO: drain the push buffer (the register range is never
    // committed as memory: every access reaches the device model).
    if (hw->ram) hw->nv2a.tick_fifo(hw->ram, hw->ram_size);

    hw_tick_kernel_time(hw);

    // Results due at once (devices with no commit lag).
    hw->commit_device_events();

    if (hw->frame_advance) hw->frame_advance->end_of_tick();   // after every device
}

// The IDE drives' bytes, for the frontend's activity overlay.
inline void ide_activity(void*, AtaBus::Io what, uint32_t bytes) {
    switch (what) {
    case AtaBus::Io::HddRead:  io_activity::hdd_read.add(bytes); break;
    case AtaBus::Io::HddWrite: io_activity::hdd_write.add(bytes); break;
    case AtaBus::Io::DvdRead:  io_activity::dvd_read.add(bytes); break;
    }
}


// NVNet (MCPX Ethernet) interrupts on PIC IRQ 4.
inline void nvnet_irq_callback(void* user, bool level) {
    auto* pic = static_cast<PicPair*>(user);
    if (level) pic->raise_irq(NVNET_IRQ);
    else       pic->lower_irq(NVNET_IRQ);
}

// Controller port `port`'s USB port (0-3): controller ports 1-4 are
// USB0 root ports 3, 4, 1 and 2 as wired on the motherboard, on a 1.0 board
// those of its internal hub (xboxdevwiki "USB").
inline void xbox_pad_plug(XboxHardware* hw, int port, device::usb::UsbDevice* d) {
    static constexpr uint32_t kUsbPort[XBOX_PAD_PORTS] = {2, 3, 0, 1};
    if (hw->internal_hub) hw->internal_hub->attach(int(kUsbPort[port]), d);
    else hw->usb0.attach(kUsbPort[port], d);
}

// Plug in (or pull) the controller of port `port` (0-3).
inline void xbox_pad_set_connected(XboxHardware* hw, int port, bool connected) {
    if (port < 0 || port >= XBOX_PAD_PORTS) return;
    hw->pads[port].connected = connected;
    if (hw->port_devices[port]) return;   // another device has the port
    if (connected == (hw->controllers[port] != nullptr)) return;
    if (connected) {
        hw->controllers[port] = std::make_unique<XboxController>(&hw->pads[port]);
        xbox_pad_plug(hw, port, &hw->controllers[port]->hub);
    } else {
        xbox_pad_plug(hw, port, nullptr);
        hw->controllers[port].reset();
    }
}

// Plug device `d` into controller port `port` (0-3) instead of the
// controller; null gives the port back to the controller, as connected.
inline void xbox_port_set_device(XboxHardware* hw, int port, std::unique_ptr<device::usb::UsbDevice> d) {
    if (port < 0 || port >= XBOX_PAD_PORTS) return;
    const bool pad = hw->pads[port].connected;
    xbox_pad_set_connected(hw, port, false);
    if (hw->port_devices[port]) xbox_pad_plug(hw, port, nullptr);
    hw->port_devices[port] = std::move(d);
    if (hw->port_devices[port]) xbox_pad_plug(hw, port, hw->port_devices[port].get());
    hw->pads[port].connected = pad;
    if (!hw->port_devices[port]) xbox_pad_set_connected(hw, port, pad);
}

inline void nv2a_irq_callback(void* user, bool level) {
    auto* pic = static_cast<PicPair*>(user);
    static int irq_diag = 0;
    if (level && irq_diag < 5) { irq_diag++; xlog::print(xlog::Level::debug, "[diag] NV2A IRQ assert (PIC IRQ 3) count=%d imr=0x%02X isr=0x%02X irr=0x%02X\n",
        irq_diag, pic->master.imr, pic->master.isr, pic->master.irr); }
    if (level)
        pic->raise_irq(3);
    else
        pic->lower_irq(3);
}


// An IDE task file or control port access: the PCI transaction and the IDE
// bus cycle the controller's timing registers give for the selected drive.
inline uint32_t hw_ide_pio_cost(uint16_t port, unsigned size, void* user) {
    auto* hw = static_cast<XboxHardware*>(user);
    const bool primary = (port >= 0x1F0 && port <= 0x1F7) || port == 0x3F6;
    if (hw->ide_timing == IdeTiming::Instant) return IDE_PCI_STEPS;
    const AtaChannel& ch = primary ? hw->ide.primary : hw->ide.secondary;
    const bool data = port == 0x1F0 || port == 0x170;
    return ide_pio_cost(hw->pci.config[0][9][0], primary ? 0 : 1, ch.bus.sel, data, size);
}

// The refresh rate (vblank) in Hz: num / den, and the lines a frame the
// RASTER register counts (Nv2aState::raster_lines; a kernel-programmed
// CRTC's vertical total takes precedence, raster_total).  `lines` 0: 625
// below 55 Hz, else 525 (assumed from the TV standards).
inline void xbox_set_refresh(XboxHardware* hw, uint64_t num, uint64_t den, uint32_t lines = 0) {
    hw->nv2a.set_refresh(num, den);
    hw->nv2a.raster_lines = lines ? lines : num * 100 < den * 5500 ? 625 : 525;
}

// The guest wrote video encoder registers.  On the Conexant encoder the
// GPU's pixel clock is the encoder's CLKO, (PLL_INT.PLL_FRAC) x 13.5 MHz / 6
// (PLL ratio at 0x9C/0x9E/0xA0[5:0], 16.16 fixed point), and a frame of the
// GPU's raster is H_CLKI x V_LINESI clocks (0x8A + 0x8E[2:0], 0x90 + 0x96[1:0]
// + 0x38[1]), so the refresh rate is CLKO / (H_CLKI x V_LINESI); taken once
// all three are set and the rate is 20-100 Hz (the registers are written
// one at a time).  These relations are the ones oxkrnl's encoder
// programming uses (NTSC: 59.94 Hz, PAL: 50 Hz); not measured on hardware.
// The Focus and Xcalibur encoders are not decoded: the rate stays the
// standard's.  (The Focus's clock is 27 MHz x NCON / NCOD / N x M / P, but
// its PLL fields are known only from Cromwell's focus.c, whose search lands
// within 1 Hz of the pixel clock oxkrnl aims for: the standard's rate is
// the exact one.  The Xcalibur's registers have no public meanings.)
inline void hw_encoder_written(void* user) {
    auto* hw = static_cast<XboxHardware*>(user);
    if (hw->smbus.encoder.part != VideoEncoder::Conexant) return;
    const uint8_t* e = hw->smbus.encoder.regs;
    const uint64_t h_clki = e[0x8A] | uint32_t(e[0x8E] & 0x07) << 8;
    const uint64_t v_linesi = e[0x90] | uint32_t(e[0x96] & 0x03) << 8 | uint32_t(e[0x38] & 0x02) << 9;
    const uint64_t pll = e[0x9C] | uint32_t(e[0x9E]) << 8 | uint32_t(e[0xA0] & 0x3F) << 16;
    if (!h_clki || !v_linesi || !pll) return;
    const uint64_t num = pll * 2'250'000ull, den = 65536ull * h_clki * v_linesi;
    if (num < 20 * den || num > 100 * den) return;
    xbox_set_refresh(hw, num, den, uint32_t(v_linesi));
}

// The video standard asked for (XboxHardware::video_standard_requested,
// pal60_requested) into the SMBus EEPROM, and into `imported` (the user's
// EEPROM image) too when given; XboxHardware::video_standard / pal60 get
// what is in effect.  Until the guest programs the encoder the refresh
// rate is the standard's field rate: 50 Hz for PAL-I, else 59.94 Hz.
// Called by xbox_setup and again after an EEPROM import (load_eeprom).
inline void xbox_apply_video_standard(XboxHardware* hw, uint8_t* imported = nullptr) {
    if (imported) memcpy(hw->smbus.eeprom.data, imported, 256);
    eeprom_apply_video_standard(hw->smbus.eeprom.data, hw->video_standard_requested, hw->pal60_requested,
                                hw->video_standard, hw->pal60);
    if (imported) memcpy(imported, hw->smbus.eeprom.data, 256);
    if (hw->video_standard == VideoStandard::PalI) xbox_set_refresh(hw, 50, 1);
    else xbox_set_refresh(hw, 60000, 1001);
    if (hw->pal60_requested && hw->video_standard != VideoStandard::PalI) {
        static bool said = false;
        if (!said) {
            said = true;
            xlog::print(xlog::Level::info, "[av] PAL-60 ignored: the video standard is %s (PAL-60 exists only with PAL-I)\n",
                        video_standard_name(hw->video_standard));
        }
    }
    if (hw->video_standard_requested != VideoStandard::Auto || hw->pal60_requested)
        xlog::print(xlog::Level::info, "[av] video standard %s%s (EEPROM %08X)\n", video_standard_name(hw->video_standard),
                    hw->pal60 ? ", PAL-60" : "", video_standard_eeprom_value(hw->video_standard));
}

// IDE DMA bus time in device ticks (io_timing.hpp ide_dma_word_ns).
// `user`: the XboxHardware, tagged with the channel in bit 0.
inline uint64_t hw_ide_dma_ticks(void* user, int device, uint8_t xfer_mode, uint32_t bytes) {
    const uintptr_t u = reinterpret_cast<uintptr_t>(user);
    auto* hw = reinterpret_cast<XboxHardware*>(u & ~uintptr_t(1));
    const uint64_t ns = uint64_t((bytes + 1) / 2) * ide_dma_word_ns(hw->pci.config[0][9][0], int(u & 1), device, xfer_mode);
    return (ns * DEVICE_TICKS_PER_SECOND + 999'999'999) / 1'000'000'000;
}

// The Xbox CPU's time-stamp counter: a Pentium III at 733 MHz counting
// device time (deterministic, like PTIMER), to the step: the device ticks
// and the CPU's steps into the next one (about a cycle each).  Under cycle
// time a read inside a trace sees the cycles of the instructions before it
// (read_tsc_in_trace), RDTSC's own included.  Without cycle time the steps
// do not move within a trace, so a read that finds the counter where the
// last one left it moves it TSC_STEP cycles on: back-to-back RDTSCs see
// time pass.  Only then: moving every read at least TSC_STEP past the last
// ran the counter ahead of the device clock in RDTSC-heavy code (reads
// charged less than TSC_STEP), and it then stood still until the clock
// caught up.
static constexpr uint64_t XBOX_CPU_HZ = 733'333'333;
inline uint64_t xbox_guest_tsc(void* user) {
    constexpr uint64_t TSC_STEP = 32;
    auto* hw = static_cast<XboxHardware*>(user);
    // Inside a trace the steps may run past the next tick (read_tsc_in_trace).
    const uint32_t sub = hw->sub_tick ? *hw->sub_tick : 0;
    uint64_t tsc = device_step_cycles(hw->device_time + sub / DEVICE_STEPS_PER_TICK, sub % DEVICE_STEPS_PER_TICK,
                                      XBOX_CPU_HZ);
    if (tsc <= hw->tsc_last) tsc = hw->tsc_last + TSC_STEP;
    hw->tsc_last = tsc;
    return tsc;
}

// The flash's window: the flash, and the MCPX ROM over its top while it
// shows.  Bit 1 of the LPC bridge's register 0x80 hides the ROM until the
// next reset (xboxdevwiki, Boot Process).
inline uint32_t bios_device_read(uint32_t pa, unsigned size, XboxHardware* hw) {
    if (hw->mcpx_rom.loaded && pa >= McpxRom::BASE && pa - McpxRom::BASE + size <= McpxRom::SIZE) {
        if (hw->pci.config[0][1][0][0x80] & 2) {
            hw->mcpx_rom.loaded = false;
            return FlashState::read(pa, size, &hw->flash);
        }
        uint32_t val = 0;
        memcpy(&val, hw->mcpx_rom.data + (pa - McpxRom::BASE), size);
        return val;
    }
    return FlashState::read(pa, size, &hw->flash);
}
// The CPU's cache keeps stores into a write-back range (CachedStores); the
// chip sees only the others (its commands).
inline uint32_t bios_read(uint32_t pa, unsigned size, void* user) {
    auto* hw = static_cast<XboxHardware*>(user);
    return hw->flash_cache.read(*hw->cpu, pa, size, bios_device_read(pa, size, hw));
}
inline void bios_write(uint32_t pa, uint32_t val, unsigned size, void* user) {
    auto* hw = static_cast<XboxHardware*>(user);
    auto fill = [hw](uint32_t base, uint8_t* line) {
        for (uint32_t i = 0; i < cpu_cache::CachedStores::LINE; i += 4) {
            const uint32_t v = bios_device_read(base + i, 4, hw);
            memcpy(line + i, &v, 4);
        }
    };
    if (!hw->flash_cache.write(*hw->cpu, pa, val, size, fill)) FlashState::write(pa, val, size, &hw->flash);
}

// The board's values in the devices that show them: the MCPX revision in
// PCI 0:1.0 and the config dwords measured on the board, the NV2A revision in PMC_BOOT_0 (and its BOOT_42 mirror), the
// SMC's PIC version string, the 1.0's internal USB hub.  Once, at setup.
inline void xbox_apply_board(XboxHardware* hw, Board board) {
    const BoardProfile& b = board_profile(board);
    hw->pci.config[0][1][0][pci_cfg::REVISION] = b.mcpx_revision;
    for (const PciDword& d : b.pci) memcpy(hw->pci.config[0][d.dev][d.fn] + d.off, &d.value, 4);
    const uint32_t boot_0 = (pmc::NV2A_CHIP_ID & ~0xFFu) | b.gpu_revision;
    hw->nv2a.pmc_regs[pmc::BOOT_0 / 4] = boot_0;
    hw->nv2a.pmc_regs[pmc::BOOT_42 / 4] = boot_0;
    hw->smbus.smc.version = b.smc_version;
    if (b.internal_usb_hub != (hw->internal_hub != nullptr)) {   // (controllers plugged in move along)
        const auto in_port = [hw](int p) -> device::usb::UsbDevice* {
            if (hw->port_devices[p]) return hw->port_devices[p].get();
            return hw->controllers[p] ? &hw->controllers[p]->hub : nullptr;
        };
        for (int p = 0; p < XBOX_PAD_PORTS; ++p) if (in_port(p)) xbox_pad_plug(hw, p, nullptr);
        hw->internal_hub.reset(b.internal_usb_hub ? new device::usb::Tusb2046Hub : nullptr);
        hw->usb0.attach(0, hw->internal_hub.get());
        for (int p = 0; p < XBOX_PAD_PORTS; ++p) if (in_port(p)) xbox_pad_plug(hw, p, in_port(p));
    }
}

XboxHardware* xbox_setup(Executor& exec, const XboxOptions& opts = XboxOptions{});

} // namespace systems::xbox
