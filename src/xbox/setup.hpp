#pragma once
// Xbox hardware setup — XboxHardware struct, tick callback, xbox_setup().
#include "address_map.hpp"
#include "cpu/log.hpp"
#include "nv2a.hpp"
#include "nv2a_thread.hpp"
#include "pgraph.hpp"
#include "apu.hpp"
#include "ac97.hpp"
#include "ide.hpp"
#include "usb.hpp"
#include "nvnet.hpp"
#include "ram_mirror.hpp"
#include "flash.hpp"
#include "pci.hpp"
#include "pci_bars.hpp"
#include "smbus.hpp"
#include "eeprom.hpp"
#include "pic.hpp"
#include "pit.hpp"
#include "cmos.hpp"
#include "misc_io.hpp"
#include "uart.hpp"
#include "acpi.hpp"
#include "io_timing.hpp"
#include "device_events.hpp"
#include "online_session.hpp"
#include "cpu/executor.hpp"
#include <algorithm>
#include <cstring>
#include <cstdlib>

namespace xbox {

// IDE bus timing.  Accurate (default): a DMA transfer completes after its
// bus time at the drive's transfer mode, PIO accesses take the bus cycles
// of the controller's timing registers (io_timing.hpp), and hard disk
// reads take the drive's seek, rotation and media time (ide.hpp, an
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

struct XboxOptions {
    // Device emulation on device threads (device_events.hpp); false keeps it
    // on the CPU thread, deterministically.  XERMU_DEVICE_THREADS=0 in the
    // environment makes false the default.
    bool device_threads = device_threads_from_env();
    // Guest RAM: 64, 128 or 256 MB (0 = the executor's ram_size as it is,
    // GUEST_RAM_SIZE by default).  Applied by the boot functions before the
    // machine is built (apply_ram_size).
    uint32_t ram_size = 0;
    // Host networking for the NIC: off (no cable) or the user-mode NAT.
    // XERMU_NET=nat in the environment makes NAT the default.
    NetworkMode network = network_mode_from_env();
    // The video encoder on the SMBus (smbus.hpp): Conexant at 0x45, as most
    // boards, Focus at 0x6A or Xcalibur at 0x70.
    VideoEncoder video_encoder = VideoEncoder::Conexant;
    // The AV pack in the AV connector (SMC AV_PACK, smc::AVPACK_*): HDTV
    // component, as xemu's default.
    uint8_t av_pack = smc::AVPACK_HDTV;
    // IDE bus timing (IdeTiming); XERMU_IDE_TIMING in the environment sets
    // the default.
    IdeTiming ide_timing = ide_timing_from_env();
    // The TV standard (VideoStandard; Auto: the EEPROM's own) and PAL-60
    // (true sets the EEPROM bit; false keeps the EEPROM's bit under Auto
    // and clears it with an explicit standard).  XERMU_VIDEO_STANDARD and
    // XERMU_PAL60 in the environment set the defaults.
    VideoStandard video_standard = video_standard_from_env();
    bool pal60 = pal60_from_env();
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
    PgraphState  pgraph;
    ApuState    apu;
    IdeState    ide;
    OhciState   usb0;
    OhciState   usb1;
    NvNetState  nvnet;      // MCPX Ethernet (no backend attached: no cable)
    std::unique_ptr<NetBackend> net;   // after nvnet: stops before the NIC goes
    // Held while the network is connected: online_session_active() (the
    // online-safe gate) and real-time pacing of the device clock.
    OnlineSession online;
    // The IDE timing in effect (XboxOptions::ide_timing; accurate while
    // the network is on).
    IdeTiming ide_timing = IdeTiming::Accurate;
    // The video standard and PAL-60 as asked (XboxOptions) and as in effect
    // in the SMBus EEPROM (xbox_apply_video_standard; never Auto).
    VideoStandard video_standard_requested = VideoStandard::Auto;
    bool          pal60_requested = false;
    VideoStandard video_standard = VideoStandard::NtscM;
    bool          pal60 = false;
    // While set, the device clock is held to the wall clock (hw_pace): the
    // emulation thread sets it, so the guest runs at hardware speed and not
    // ahead of real time on a fast host.  Null (xermu_capture offline): the
    // device clock runs as fast as the host executes.
    RealtimePacer* realtime = nullptr;
    // Controller ports 1-4: the frontend's input per port, and the
    // controller (hub + XID gamepad) plugged into USB0 while connected.
    XboxPadInput pads[XBOX_PAD_PORTS];
    std::unique_ptr<XboxController> controllers[XBOX_PAD_PORTS];
    Ac97State   ac97;
    SurroundTap surround;   // host 5.1 output from the GP's rings (presentation only)
    FlashState  flash;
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
    UartState   uart;     // COM1: the LPC SuperIO serial port (debug output)
    AcpiState   acpi;
    uint8_t*    ram = nullptr;
    uint32_t    ram_size = 0;
    uint32_t    tick_accum = 0;     // accumulator for KeTickCount timing
    uint32_t    ke_tick_addr = 0;   // HLE: KeTickCount in guest RAM (0 = none)
    // HLE: KeInterruptTime and KeSystemTime (KSYSTEM_TIME) in guest RAM
    // (0 = none), and the system time at boot (100 ns units since 1601).
    uint32_t    ke_interrupt_time_addr = 0, ke_system_time_addr = 0;
    uint64_t    ke_boot_system_time = 0;
    // The fastmem PFIFO poll (hw_tick_callback): the CACHE1_PUSH0 / PUSH1
    // and DMA_INSTANCE values last acted on.  The machine's own: function
    // statics kept the last title's, and the next title's channel set-up
    // (the same values) was then never loaded.
    struct { uint32_t push0 = 0, push1 = 0, inst = 0; } fastmem_pfifo_seen;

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

// HLE kernel time from the device clock: KeTickCount about once a millisecond,
// and KeInterruptTime / KeSystemTime with it.
inline void hw_tick_kernel_time(XboxHardware* hw) {
    // Increment KeTickCount approximately every ~1ms.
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
        // KeInterruptTime (since boot) and KeSystemTime (boot time + that),
        // in 100 ns units, from the device clock.  KSYSTEM_TIME is
        // {LowPart, High1Time, High2Time}: High2Time first, High1Time last,
        // so a reader that finds High1Time == High2Time read a whole value.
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

    // CMOS/RTC periodic interrupt → IRQ 8 via PIC.
    if (hw->cmos.tick()) {
        hw->pic.raise_irq(8);
    }

    // NV2A PFIFO: sync USER channel writes from fastmem-committed NV2A memory.
    // When NV2A range is committed (no VEH faults), the game's writes to
    // USER PUT (0xFD800040) and PFIFO DMA_PUT (0xFD003240) go directly to RAM.
    // We poll them here to trigger PFIFO processing.
    if (hw->ram && hw->nv2a.fastmem_nv2a) {
        uint8_t* nv2a_mem = hw->nv2a.fastmem_nv2a;
        // Check USER channel PUT (offset 0x800040)
        uint32_t user_put;
        memcpy(&user_put, nv2a_mem + 0x800040, 4);
        uint32_t cur_put = hw->nv2a.pfifo_regs[pfifo::CACHE1_DMA_PUT / 4];
        if (user_put != 0 && user_put != cur_put) {
            // Simulate the DMA_PUT write handler
            hw->nv2a.pfifo_regs[pfifo::CACHE1_DMA_PUT / 4] = user_put;
            hw->nv2a.pfifo_regs[pfifo::CACHE1_PUSH0 / 4] |= 1;
            hw->nv2a.pfifo_regs[pfifo::CACHE1_DMA_PUSH / 4] |= pfifo::DMA_PUSH_ENABLE;
            static int put_diag = 0;
            if (put_diag < 3) { put_diag++; xlog::print(xlog::Level::debug, "[diag] USER PUT sync: 0x%X\n", user_put); }
        }
        // Check PFIFO CACHE1_DMA_PUT direct register (offset 0x002000 + 0x1240)
        uint32_t pfifo_put;
        memcpy(&pfifo_put, nv2a_mem + 0x002000 + pfifo::CACHE1_DMA_PUT, 4);
        if (pfifo_put != 0 && pfifo_put != cur_put && pfifo_put != user_put) {
            hw->nv2a.pfifo_regs[pfifo::CACHE1_DMA_PUT / 4] = pfifo_put;
            hw->nv2a.pfifo_regs[pfifo::CACHE1_PUSH0 / 4] |= 1;
            hw->nv2a.pfifo_regs[pfifo::CACHE1_DMA_PUSH / 4] |= pfifo::DMA_PUSH_ENABLE;
        }
        // Check PFIFO CACHE1_PUSH0 and PUSH1 — D3D initialization writes these
        // to select the channel and enable DMA push, triggering RAMFC context load.
        uint32_t push0_mem, push1_mem;
        memcpy(&push0_mem, nv2a_mem + 0x002000 + pfifo::CACHE1_PUSH0, 4);
        memcpy(&push1_mem, nv2a_mem + 0x002000 + pfifo::CACHE1_PUSH1, 4);
        uint32_t& last_push0 = hw->fastmem_pfifo_seen.push0;
        uint32_t& last_push1 = hw->fastmem_pfifo_seen.push1;
        if (push1_mem != last_push1) {
            last_push1 = push1_mem;
            // Trigger RAMFC load (nv2a_write stores reg AND loads context)
            nv2a_write(NV2A_BASE + 0x002000 + pfifo::CACHE1_PUSH1, push1_mem, 4, &hw->nv2a);
        }
        if ((push0_mem & 1) && push0_mem != last_push0) {
            last_push0 = push0_mem;
            nv2a_write(NV2A_BASE + 0x002000 + pfifo::CACHE1_PUSH0, push0_mem, 4, &hw->nv2a);
        }
        // Sync PFIFO registers that D3D writes during channel setup:
        // RAMFC (base addr for channel contexts), DMA_INSTANCE (DMA object handle).
        uint32_t ramfc_mem, inst_mem;
        memcpy(&ramfc_mem, nv2a_mem + 0x002000 + pfifo::RAMFC, 4);
        memcpy(&inst_mem, nv2a_mem + 0x002000 + pfifo::CACHE1_DMA_INSTANCE, 4);
        hw->nv2a.pfifo_regs[pfifo::RAMFC / 4] = ramfc_mem;
        hw->nv2a.pfifo_regs[pfifo::CACHE1_DMA_INSTANCE / 4] = inst_mem;
        // Sync PRAMIN: D3D writes DMA context objects to the NV2A PRAMIN window
        // (0xFD700000+). In fastmem mode these land in committed NV2A memory but
        // resolve_dma_base() reads from pramin_ram (0x03FE0000 in guest RAM).
        // Mirror the NV2A PRAMIN window to the instance memory pages when the
        // DMA_INSTANCE register changes (indicates a new DMA context was set up).
        if (hw->nv2a.pramin_ram) {
            uint32_t& last_inst = hw->fastmem_pfifo_seen.inst;
            if (inst_mem != 0 && inst_mem != last_inst) {
                last_inst = inst_mem;
                uint32_t pramin_size = hw->nv2a.pramin_ram_size;
                uint8_t* pramin_nv2a = nv2a_mem + 0x700000;
                uint8_t* pramin_ram  = hw->nv2a.pramin_ram + hw->nv2a.pramin_ram_base;
                memcpy(pramin_ram, pramin_nv2a, pramin_size);
            }
        }
        // Sync DMA_GET back to committed memory so game reads see progress
        // (fifo_get: tick_fifo, the only consumer of the push buffer)
        uint32_t get_val = hw->nv2a.fifo_get_valid ? hw->nv2a.fifo_get
                         : hw->nv2a.pfifo_regs[pfifo::CACHE1_DMA_PUT / 4];
        memcpy(nv2a_mem + 0x800044, &get_val, 4);
        // Also sync to PFIFO register space (game may read 0xFD003244 directly)
        memcpy(nv2a_mem + 0x002000 + pfifo::CACHE1_DMA_GET, &get_val, 4);
        // Sync CACHE1_REF to USER REF (offset 0x800048) and PFIFO space
        uint32_t ref_val = hw->nv2a.pfifo_regs[pfifo::CACHE1_REF / 4];
        memcpy(nv2a_mem + 0x800048, &ref_val, 4);
        memcpy(nv2a_mem + 0x002000 + pfifo::CACHE1_REF, &ref_val, 4);
        // Sync CACHE1_REF to PGRAPH space at 0x400B10 (D3D polls this as GPU ref counter)
        memcpy(nv2a_mem + 0x400B10, &ref_val, 4);
        // Sync CACHE1_DMA_PUT so game can verify PUT was accepted
        uint32_t put_reg = hw->nv2a.pfifo_regs[pfifo::CACHE1_DMA_PUT / 4];
        memcpy(nv2a_mem + 0x002000 + pfifo::CACHE1_DMA_PUT, &put_reg, 4);
        // Sync CACHE1_STATUS: idle if GET==PUT
        uint32_t status_val = (get_val == put_reg) ? pfifo::STATUS_IDLE : 0u;
        memcpy(nv2a_mem + 0x002000 + pfifo::CACHE1_STATUS, &status_val, 4);
        // Sync PGRAPH_STATUS: 0 = idle (game checks before submitting)
        uint32_t pgraph_status = 0;
        memcpy(nv2a_mem + 0x400000 + 0x0700, &pgraph_status, 4);  // PGRAPH_STATUS

        // Sync PCRTC_START (0x600800) and PCRTC_CONFIG (0x600804) from committed
        // NV2A memory.  AvSetDisplayMode writes these directly; without polling
        // them, the scanout shader never sees the framebuffer address.
        uint32_t pcrtc_start_mem;
        memcpy(&pcrtc_start_mem, nv2a_mem + 0x600000 + pcrtc::START, 4);
        if (pcrtc_start_mem != hw->nv2a.pcrtc_regs[pcrtc::START / 4]) {
            hw->nv2a.pcrtc_regs[pcrtc::START / 4] = pcrtc_start_mem;
        }
        uint32_t pcrtc_config_mem;
        memcpy(&pcrtc_config_mem, nv2a_mem + 0x600000 + pcrtc::CONFIG, 4);
        if (pcrtc_config_mem != hw->nv2a.pcrtc_regs[pcrtc::CONFIG / 4]) {
            hw->nv2a.pcrtc_regs[pcrtc::CONFIG / 4] = pcrtc_config_mem;
        }

        // PVIDEO_STOP bit 0 (written straight to committed memory) clears
        // PVIDEO_BUFFER, which titles poll after stopping the overlay.
        uint32_t pvideo_stop_mem;
        memcpy(&pvideo_stop_mem, nv2a_mem + 0x008000 + pvideo::STOP, 4);
        if (pvideo_stop_mem & 1) {
            memset(nv2a_mem + 0x008000 + pvideo::STOP, 0, 4);
            memset(nv2a_mem + 0x008000 + pvideo::BUFFER, 0, 4);
            hw->nv2a.pvideo_regs[pvideo::BUFFER / 4] = 0;
        }

        // Also sync PCRTC_INTR acknowledgment: if game wrote to 0x600100, handle W1C
        uint32_t pcrtc_intr_mem;
        memcpy(&pcrtc_intr_mem, nv2a_mem + 0x600100, 4);
        if (pcrtc_intr_mem != 0) {
            // Game acknowledged interrupt — clear the bit(s) and update IRQ
            hw->nv2a.pcrtc_regs[pcrtc::INTR / 4] &= ~pcrtc_intr_mem;
            memset(nv2a_mem + 0x600100, 0, 4);  // clear committed copy
            hw->nv2a.update_irq();
        }

        hw->nv2a.tick_fifo(hw->ram, hw->ram_size);
    } else if (hw->ram) {
        // Fallback: no committed NV2A, just drain PFIFO
        hw->nv2a.tick_fifo(hw->ram, hw->ram_size);
    }

    hw_tick_kernel_time(hw);

    // Results due at once (devices with no commit lag).
    hw->commit_device_events();
}

// Burst tick: same as hw_tick_callback but skips VBLANK (tick_timer).
// Used by spin-detection to advance PIT/RTC time without re-asserting
// NV2A interrupts that the guest is actively trying to acknowledge.
inline void hw_tick_burst_callback(void* user) {
    auto* hw = static_cast<XboxHardware*>(user);
    // Time spent spinning is time on hardware: the device clock, the
    // device events due by then, APU frames and kernel time advance as in
    // hw_tick_callback.  Only VBLANKs are not re-asserted.
    ++hw->device_time;
    hw_pace(hw);
    hw->commit_device_events();
    hw->pit.advance_to(device_time_cycles(hw->device_time, PitState::PIT_HZ));
    // Skip nv2a.tick_timer() — don't fire VBLANKs during burst
    hw->usb0.tick();
    hw->usb1.tick();
    hw->nvnet.tick();
    apu_device_tick(hw->apu, hw->device_time);
    hw->ac97.device_tick();
    hw->ide.tick(hw->device_time);
    if (hw->cmos.tick()) {
        hw->pic.raise_irq(8);
    }
    hw_tick_kernel_time(hw);
    hw->commit_device_events();
}

// NV2A IRQ callback: assert/deassert PIC IRQ 3 (PCI INTA# routing on Xbox).
inline void apu_irq_callback(void* user, bool level) {
    auto* pic = static_cast<PicPair*>(user);
    if (level) pic->raise_irq(5);
    else       pic->lower_irq(5);
}

// ACI (AC'97) interrupt: PIC IRQ 6.
inline void ac97_irq_callback(void* user, bool level) {
    auto* pic = static_cast<PicPair*>(user);
    if (level) pic->raise_irq(6);
    else       pic->lower_irq(6);
}

// IDE INTRQ: the primary channel (hard disk, DVD drive) on PIC IRQ 14, the
// secondary (no devices) on IRQ 15.
inline void ide_irq_callback(void* user, int irq, bool level) {
    auto* pic = static_cast<PicPair*>(user);
    if (level) pic->raise_irq(irq);
    else       pic->lower_irq(irq);
}

// OHCI interrupts: USB0 on PIC IRQ 1, USB1 on IRQ 9.
inline void usb0_irq_callback(void* user, bool level) {
    auto* pic = static_cast<PicPair*>(user);
    if (level) pic->raise_irq(1);
    else       pic->lower_irq(1);
}
inline void usb1_irq_callback(void* user, bool level) {
    auto* pic = static_cast<PicPair*>(user);
    if (level) pic->raise_irq(9);
    else       pic->lower_irq(9);
}

// NVNet (MCPX Ethernet) interrupts on PIC IRQ 4.
inline void nvnet_irq_callback(void* user, bool level) {
    auto* pic = static_cast<PicPair*>(user);
    if (level) pic->raise_irq(NVNET_IRQ);
    else       pic->lower_irq(NVNET_IRQ);
}

// Plug in (or pull) the controller of port `port` (0-3).  Controller ports
// 1-4 are USB0 root ports 3, 4, 1 and 2, as wired on the motherboard.
inline void xbox_pad_set_connected(XboxHardware* hw, int port, bool connected) {
    static constexpr uint32_t kRootPort[XBOX_PAD_PORTS] = {2, 3, 0, 1};
    if (port < 0 || port >= XBOX_PAD_PORTS) return;
    hw->pads[port].connected = connected;
    if (connected == (hw->controllers[port] != nullptr)) return;
    if (connected) {
        hw->controllers[port] = std::make_unique<XboxController>(&hw->pads[port]);
        hw->usb0.attach(kRootPort[port], &hw->controllers[port]->hub);
    } else {
        hw->usb0.attach(kRootPort[port], nullptr);
        hw->controllers[port].reset();
    }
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
    const IdeChannel& ch = primary ? hw->ide.primary : hw->ide.secondary;
    const bool data = port == 0x1F0 || port == 0x170;
    return ide_pio_cost(hw->pci.config[0][9][0], primary ? 0 : 1, ch.bus.sel, data, size);
}

// The refresh rate (vblank) in Hz: num / den.  Below 55 Hz the RASTER
// register counts 625 lines a frame, else 525 (assumed from the TV
// standards; the CRTC's vertical total is not read).
inline void xbox_set_refresh(XboxHardware* hw, uint64_t num, uint64_t den) {
    hw->nv2a.refresh_num = num;
    hw->nv2a.refresh_den = den;
    hw->nv2a.raster_lines = num * 100 < den * 5500 ? 625 : 525;
}

// The guest wrote video encoder registers.  On the Conexant encoder the
// GPU's pixel clock is the encoder's CLKO, (PLL_INT.PLL_FRAC) x 13.5 MHz / 6
// (PLL ratio at 0x9C/0x9E/0xA0[5:0], 16.16 fixed point), and a frame of the
// GPU's raster is H_CLKI x V_LINESI clocks (0x8A + 0x8E[2:0], 0x90 + 0x96[1:0]
// + 0x38[1]), so the refresh rate is CLKO / (H_CLKI x V_LINESI); taken once
// all three are set and the rate is 20-100 Hz (the registers are written
// one at a time).  These relations are the ones oxkrnl's encoder
// programming uses (NTSC: 59.94 Hz, PAL: 50 Hz); not measured on hardware.
// The Focus and Xcalibur encoders are not decoded: the rate stays.
inline void hw_encoder_written(void* user) {
    auto* hw = static_cast<XboxHardware*>(user);
    if (hw->smbus.video_encoder != VideoEncoder::Conexant) return;
    const uint8_t* e = hw->smbus.encoder_regs;
    const uint64_t h_clki = e[0x8A] | uint32_t(e[0x8E] & 0x07) << 8;
    const uint64_t v_linesi = e[0x90] | uint32_t(e[0x96] & 0x03) << 8 | uint32_t(e[0x38] & 0x02) << 9;
    const uint64_t pll = e[0x9C] | uint32_t(e[0x9E]) << 8 | uint32_t(e[0xA0] & 0x3F) << 16;
    if (!h_clki || !v_linesi || !pll) return;
    const uint64_t num = pll * 2'250'000ull, den = 65536ull * h_clki * v_linesi;
    if (num < 20 * den || num > 100 * den) return;
    xbox_set_refresh(hw, num, den);
}

// The video standard asked for (XboxHardware::video_standard_requested,
// pal60_requested) into the SMBus EEPROM, and into `imported` (the user's
// EEPROM image) too when given; XboxHardware::video_standard / pal60 get
// what is in effect.  Until the guest programs the encoder the refresh
// rate is the standard's field rate: 50 Hz for PAL-I, else 59.94 Hz.
// Called by xbox_setup and again after an EEPROM import (load_eeprom).
inline void xbox_apply_video_standard(XboxHardware* hw, uint8_t* imported = nullptr) {
    if (imported) memcpy(hw->smbus.eeprom, imported, 256);
    eeprom_apply_video_standard(hw->smbus.eeprom, hw->video_standard_requested, hw->pal60_requested,
                                hw->video_standard, hw->pal60);
    if (imported) memcpy(imported, hw->smbus.eeprom, 256);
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
// and the CPU's steps into the next one (about a cycle each).  Within a
// trace the steps do not move, so each read also moves the counter at
// least TSC_STEP cycles past the last value read: back-to-back RDTSCs see
// time pass, as on hardware (an RDTSC takes about that long).
static constexpr uint64_t XBOX_CPU_HZ = 733'333'333;
inline uint64_t xbox_guest_tsc(void* user) {
    constexpr uint64_t TSC_STEP = 32;
    auto* hw = static_cast<XboxHardware*>(user);
    uint64_t tsc = device_step_cycles(hw->device_time, hw->sub_tick ? *hw->sub_tick : 0, XBOX_CPU_HZ);
    if (tsc < hw->tsc_last + TSC_STEP) tsc = hw->tsc_last + TSC_STEP;
    hw->tsc_last = tsc;
    return tsc;
}

inline XboxHardware* xbox_setup(Executor& exec, const XboxOptions& opts = XboxOptions{}) {
    auto* hw = new XboxHardware();
    hw->device_threads = opts.device_threads;
    hw->events.set_wake([](void* e) { static_cast<Executor*>(e)->signal_device_events(); }, &exec);
    exec.device_commit_fn   = hw_commit_device_events;
    exec.device_commit_user = hw;

    hw->pci.init_xbox_devices();
    exec.init(&hw->mmio);
    hw->bars.attach(&exec, &hw->mmio, &hw->pci);
    // Port I/O takes bus time (io_timing.hpp): LPC-class unless registered
    // with another cost (PCI functions, emulator ports).
    exec.io_cost_default = IO_COST_LPC;

    hw->ram = exec.phys;   // devices: physical addresses (Executor::phys)
    hw->ram_size = exec.ram_size;

    // The RAM mirror, where it does not overlap RAM (256 MB of RAM covers
    // its first half).
    if (const uint32_t mirror_lo = std::max(RAM_MIRROR_BASE, exec.ram_size);
        mirror_lo < RAM_MIRROR_BASE + RAM_MIRROR_SIZE)
        hw->mmio.add(mirror_lo, RAM_MIRROR_BASE + RAM_MIRROR_SIZE - mirror_lo,
                     ram_mirror_read, ram_mirror_write, exec.phys);
    hw->aperture.ram  = exec.phys;
    hw->aperture.size = std::min(exec.ram_size, NV2A_APERTURE_SIZE);
    // The GPU's BARs: fixed (moving them is not modelled; pci_bars.hpp).
    hw->bars.add_mmio(1, 0, 0, 1, NV2A_APERTURE_SIZE, ram_aperture_read, ram_aperture_write, &hw->aperture, true);
    hw->bars.add_mmio(1, 0, 0, 0, NV2A_SIZE, nv2a_read, nv2a_write, &hw->nv2a, true);

    // Wire PFIFO → PGRAPH: push buffer methods dispatch to pgraph state shadow.
    hw->nv2a.method_handler = pgraph_method_handler;
    hw->nv2a.method_user    = &hw->pgraph;
    hw->nv2a.pgraph_ptr     = &hw->pgraph;

    // Wire PFIFO notification → NV2A thread.
    hw->nv2a.fifo_notify      = nv2a_thread_notify;
    hw->nv2a.fifo_notify_user = &hw->nv2a_thread;

    // Wire NV2A PCI INTA# → PIC IRQ 3.
    hw->nv2a.irq_callback = nv2a_irq_callback;
    hw->nv2a.irq_user     = &hw->pic;
    // PTIMER follows the device clock (deterministic, not wall time).
    hw->nv2a.device_clock    = &hw->device_time;
    hw->nv2a.device_clock_hz = DEVICE_TICKS_PER_SECOND;
    // So does the CPU's time-stamp counter.
    exec.guest_tsc      = xbox_guest_tsc;
    exec.guest_tsc_user = hw;

    // Wire PRAMIN to the Xbox instance memory pages in guest RAM.
    // On Xbox, NV2A instance memory lives at physical 0x03FE0000 (16 pages).
    // The D3D runtime writes RAMFC/DMA objects here via normal RAM access,
    // and MmClaimGpuInstanceMemory may shrink it later.  Wire early so
    // PRAMIN reads see the correct RAMFC context from the start.
    hw->nv2a.pramin_ram      = exec.phys;
    hw->nv2a.pramin_ram_base = 0x03FE0000;
    hw->nv2a.pramin_ram_size = 16 * 4096;  // 64 KB
    hw->nv2a.ram_bytes       = exec.ram_size;

    // If the 4GB fastmem window committed NV2A pages, wire the pointer so
    // update_irq() can sync computed registers to fastmem for direct reads.
    if (exec.nv2a_committed_) {
        hw->nv2a.fastmem_nv2a = exec.ram + 0xFD000000u;
    }

    hw->bars.add_mmio(0, 5, 0, 0, APU_SIZE, apu_read, apu_write, &hw->apu, false, MMIO_COST_PCI_READ, MMIO_COST_PCI_WRITE);
    // APU: voice memory and notifiers in guest RAM, PCI INTA# -> PIC IRQ 5.
    hw->apu.ram          = exec.phys;
    hw->apu.ram_size     = exec.ram_size;
    hw->apu.irq_callback = apu_irq_callback;
    hw->apu.irq_user     = &hw->pic;
    // Frames on the APU thread (or the CPU thread), results through the
    // device event queue.
    apu_start_thread(hw->apu, &hw->events, hw->device_threads);
    // ACI: bus-master DMA from guest RAM, PCI INTA# -> PIC IRQ 6.
    hw->ac97.ram          = exec.phys;
    hw->ac97.ram_size     = exec.ram_size;
    hw->ac97.irq_callback = ac97_irq_callback;
    hw->ac97.irq_user     = &hw->pic;
    // The GP's six output rings for the host when the guest's own output
    // cannot be heard (surround_tap.hpp); the console mode from the EEPROM.
    hw->surround.eeprom   = hw->smbus.eeprom;
    audio_notice::take();                     // the last machine's notices
    apu_set_surround(hw->apu, &hw->surround);
    hw->ac97.surround     = &hw->surround;
    // The host's audio sink outlives machines: nothing the last one queued
    // plays on this one.
    audio_sink_default()->reset();
    hw->bars.add_io(0, 6, 0, 0, {{0, ACI_NAM_IO_SIZE, ac97_nam_io_read, ac97_nam_io_write, &hw->ac97}}, IO_COST_PCI);
    hw->bars.add_io(0, 6, 0, 1, {{0, ACI_NABM_IO_SIZE, ac97_nabm_io_read, ac97_nabm_io_write, &hw->ac97}}, IO_COST_PCI);
    hw->bars.add_mmio(0, 6, 0, 2, ACI_SIZE, ac97_read, ac97_write, &hw->ac97, false, MMIO_COST_PCI_READ, MMIO_COST_PCI_WRITE);
    // IDE: bus-master DMA from guest RAM, INTRQ -> PIC IRQ 14 / 15.
    hw->ide.set_ram(exec.phys, exec.ram_size);
    hw->ide.set_irq(ide_irq_callback, &hw->pic);
    hw->usb0.init(4);
    hw->usb1.init(4);
    for (OhciState* u : {&hw->usb0, &hw->usb1}) {
        u->ram = exec.phys;
        u->ram_size = exec.ram_size;
        u->irq_user = &hw->pic;
        u->sub_tick = &exec.tick_counter;   // HcFmRemaining to the CPU step
    }
    hw->usb0.irq_callback = usb0_irq_callback;
    hw->usb1.irq_callback = usb1_irq_callback;
    // A controller in port 1, nothing pressed, until the frontend says
    // otherwise.
    xbox_pad_set_connected(hw, 0, true);
    hw->bars.add_mmio(0, 2, 0, 0, USB0_SIZE, ohci_read, ohci_write, &hw->usb0, false, MMIO_COST_PCI_READ, MMIO_COST_PCI_WRITE);
    hw->bars.add_mmio(0, 3, 0, 0, USB1_SIZE, ohci_read, ohci_write, &hw->usb1, false, MMIO_COST_PCI_READ, MMIO_COST_PCI_WRITE);
    hw->nvnet.ram = exec.phys;
    hw->nvnet.ram_size = exec.ram_size;
    hw->nvnet.irq_callback = nvnet_irq_callback;
    hw->nvnet.irq_user = &hw->pic;
    hw->nvnet.reset();
    if (opts.network == NetworkMode::Nat) {
        hw->net = make_user_nat(hw->nvnet);
        if (hw->net) {
            hw->nvnet.attach_backend(hw->net.get());
            hw->online.begin();
        }
        xlog::print(xlog::Level::info, "[net] user-mode NAT %s (guest 10.0.2.15, gateway 10.0.2.2)\n",
                    hw->net ? "on" : "failed to start");
    }
    hw->bars.add_mmio(0, 4, 0, 0, NVNET_SIZE, nvnet_read, nvnet_write, &hw->nvnet, false, MMIO_COST_PCI_READ, MMIO_COST_PCI_WRITE);
    hw->mmio.add(BIOS_BASE, BIOS_SIZE,
                 flash_read, flash_write, &hw->flash);

    exec.register_io(0x20, pic_master_read, pic_master_write, &hw->pic);
    exec.register_io(0x21, pic_master_read, pic_master_write, &hw->pic);
    exec.register_io(0xA0, pic_slave_read, pic_slave_write, &hw->pic);
    exec.register_io(0xA1, pic_slave_read, pic_slave_write, &hw->pic);

    exec.irq_check = pic_irq_check;
    exec.irq_ack   = pic_irq_ack;
    exec.irq_user  = &hw->pic;

    exec.register_io(0x40, pit_io_read, pit_io_write, &hw->pit);
    exec.register_io(0x41, pit_io_read, pit_io_write, &hw->pit);
    exec.register_io(0x42, pit_io_read, pit_io_write, &hw->pit);
    exec.register_io(0x43, pit_io_read, pit_io_write, &hw->pit);

    hw->pit.pic  = &hw->pic;
    hw->sub_tick     = &exec.tick_counter;
    hw->pit.clock    = &hw->device_time;
    hw->pit.sub_tick = &exec.tick_counter;
    hw->nv2a.sub_tick = &exec.tick_counter;
    hw->misc.pit = &hw->pit;   // port 0x61: channel 2 gate and OUT

    hw->cmos.pic = &hw->pic;
    hw->cmos.device_clock = &hw->device_time;
    hw->cmos.device_hz = DEVICE_TICKS_PER_SECOND;
    hw->cmos.init();
    exec.register_io(0x70, cmos_io_read, cmos_io_write, &hw->cmos);
    exec.register_io(0x71, cmos_io_read, cmos_io_write, &hw->cmos);
    exec.register_io(0x4D0, elcr_io_read, elcr_io_write, &hw->pic);
    exec.register_io(0x4D1, elcr_io_read, elcr_io_write, &hw->pic);

    exec.tick_fn       = hw_tick_callback;
    exec.tick_fn_burst = hw_tick_burst_callback;
    exec.tick_user     = hw;
    exec.tick_period   = DEVICE_STEPS_PER_TICK;

    exec.register_io(0x61, sysctl_read, sysctl_write, &hw->misc);
    exec.register_io(0x80, post_code_read, post_code_write, &hw->misc);
    exec.register_io(0xE9, debug_console_read, debug_console_write, nullptr, IO_COST_HOST);
    exec.register_io_range(UartState::COM1, 8, uart_io_read, uart_io_write, &hw->uart);
    exec.register_io_range(0xCF8, 4, pci_io_read_cf8, pci_io_write_cf8, &hw->pci, IO_COST_PCI);
    exec.register_io_range(0xCFC, 4, pci_io_read_cfc, pci_io_write_cfc, &hw->pci, IO_COST_PCI);
    exec.register_io_range(0x00, 16, dma1_read, dma1_write, &hw->dma);
    exec.register_io_range(0xC0, 32, dma2_read, dma2_write, &hw->dma);
    exec.register_io_range(0x81, 15, dma_page_read, dma_page_write, &hw->dma);
    exec.register_io(0x92, port92_read, port92_write, &hw->port92);
    exec.register_io_range(0x2E, 2, open_bus_read, open_bus_write);   // SuperIO (debug kits only)

    hw->bars.add_io(0, 1, 1, 1, {{0, 16, smbus_io_read, smbus_io_write, &hw->smbus}}, IO_COST_PCI);
    hw->smbus2.empty_bus = true;
    hw->bars.add_io(0, 1, 1, 2, {{0, 16, smbus_io_read, smbus_io_write, &hw->smbus2}}, IO_COST_PCI);
    hw->smbus.pic = &hw->pic;
    hw->smbus.clock = &hw->device_time;   // the EEPROM's write cycle
    hw->smbus.video_encoder = opts.video_encoder;
    hw->smbus.encoder_written = hw_encoder_written;
    hw->smbus.encoder_written_user = hw;
    hw->video_standard_requested = opts.video_standard;
    hw->pal60_requested = opts.pal60;
    xbox_apply_video_standard(hw);
    hw->smbus.smc_av_pack   = opts.av_pack;
    // SMC power-off: the console stops; the CPU's run ends (the host reads
    // smc_power_request).  Reset and power cycle are left to the host.
    hw->smbus.power_fn = [](void* e, uint8_t v) {
        if (v & smc::POWER_SHUTDOWN) static_cast<Executor*>(e)->request_exit();
    };
    hw->smbus.power_user = &exec;
    // The SMC's DVD tray is the drive's (primary slave).
    hw->smbus.disc_present = [](void* u) { return static_cast<IdeState*>(u)->dvd.disc_inserted(); };
    hw->smbus.tray_moved   = [](void* u, bool open) { static_cast<IdeState*>(u)->dvd.set_tray(open); };
    hw->smbus.tray_user    = &hw->ide;

    for (uint16_t p = 0x1F0; p <= 0x1F7; p++)
        exec.register_io(p, ide_io_read, ide_io_write, &hw->ide);
    exec.register_io(0x3F6, ide_io_read, ide_io_write, &hw->ide);

    for (uint16_t p = 0x170; p <= 0x177; p++)
        exec.register_io(p, ide_io_read, ide_io_write, &hw->ide);
    exec.register_io(0x376, ide_io_read, ide_io_write, &hw->ide);
    // Their bus cycles follow the controller's timing registers.
    for (uint16_t p : { uint16_t(0x1F0), uint16_t(0x1F1), uint16_t(0x1F2), uint16_t(0x1F3), uint16_t(0x1F4),
                        uint16_t(0x1F5), uint16_t(0x1F6), uint16_t(0x1F7), uint16_t(0x3F6), uint16_t(0x170),
                        uint16_t(0x171), uint16_t(0x172), uint16_t(0x173), uint16_t(0x174), uint16_t(0x175),
                        uint16_t(0x176), uint16_t(0x177), uint16_t(0x376) })
        exec.set_io_cost_fn(p, hw_ide_pio_cost, hw);
    // IDE timing (after the network is set up: online, always accurate).
    hw->ide_timing = opts.ide_timing;
    if (hw->ide_timing == IdeTiming::Instant && !online_safe_allows("Instant IDE timing")) {
        hw->ide_timing = IdeTiming::Accurate;
        xlog::print(xlog::Level::info, "[ide] instant timing ignored: the network is on (accurate timing)\n");
    } else if (hw->ide_timing == IdeTiming::Instant) {
        xlog::print(xlog::Level::info, "[ide] instant timing: DMA and PIO take no bus time (not hardware timing)\n");
    }
    // Accurate: DMA transfers take their bus time (the channel tagged in
    // bit 0).  Instant: no clock, a transfer completes when it starts.
    if (hw->ide_timing == IdeTiming::Accurate) {
        hw->ide.set_dma_timing(&hw->device_time, hw_ide_dma_ticks, hw,
                               reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(hw) | 1));
        hw->ide.hdd.mech_model = true;   // seek, rotation and media time of reads (drive_mechanics.hpp)
        hw->ide.dvd.mech_model = true;   // the DVD drive's too
    }

    // IDE Bus Master DMA (BAR4 = 0xFF60, 16 ports; relocatable)
    hw->bars.add_io(0, 9, 0, 4, {{0, 16, ide_bm_read, ide_bm_write, &hw->ide}}, IO_COST_PCI);

    // ACPI block (I/O 0x8000): PM1a, the PM timer (read from the device
    // clock), GPE0, GPIO.
    hw->acpi.clock = &hw->device_time;
    hw->acpi.sub_tick = &exec.tick_counter;
    hw->acpi.pic = &hw->pic;
    hw->smbus.extsmi = [](void* a) { static_cast<AcpiState*>(a)->extsmi(); };
    hw->smbus.extsmi_user = &hw->acpi;
    hw->bars.add_io(0, 1, 0, 0, {
        {0x00, 6, acpi_pm1a_read, acpi_pm1a_write, &hw->acpi},
        {0x08, 4, acpi_pmtmr_read, nullptr, &hw->acpi},
        {0x20, 4, acpi_gpe0_read, acpi_gpe0_write, &hw->acpi},
        {0xC0, 26, acpi_gpio_read, acpi_gpio_write, &hw->acpi},
        {0x06, 2, acpi_other_read, acpi_other_write, &hw->acpi},
        {0x0C, 0x14, acpi_other_read, acpi_other_write, &hw->acpi},
        {0x24, 0x9C, acpi_other_read, acpi_other_write, &hw->acpi},
        {0xDA, 0x26, acpi_other_read, acpi_other_write, &hw->acpi},
    });
    // No port is a pure read (Executor::add_pure_io_read: a value that only
    // changes with device ticks): the PM timer counts within a tick too.
    if (const char* ff = std::getenv("XERMU_POLL_FF")) exec.poll_fast_forward = std::atoi(ff) != 0;

    // NV2A PFIFO: The GPU compute shader is the sole method dispatcher.
    // The NV2A thread is disabled — it would race with the compute shader
    // by advancing DMA_GET before the shader can see push buffer data.
    // Guest-visible DMA_GET is maintained by reading back from the GPU buffer.
    // hw->nv2a_thread.start(&hw->nv2a, hw->ram, hw->ram_size);

    return hw;
}

} // namespace xbox
