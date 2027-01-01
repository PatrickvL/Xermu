// ---------------------------------------------------------------------------
// test_machine_reset.cpp — nothing of one emulated machine reaches the next.
//
// The frontend drops the machine when another title is picked (or the title
// reboots into another XBE) and creates a new one in the same process.  What
// lives in the machine (XboxHardware, the Executor, the HLE heap) starts at
// power-on by construction; what outlives it (the host audio sink, the GPU
// renderer's state buffer) must be reset on attach (doc/design/cpu-jit.md, "Machine
// lifetime").  This test powers a machine on, dirties its devices the way a
// title would (APU registers and DSP memories, NV2A registers, the PIC, CMOS
// RAM, a few hundred device ticks), drops it, powers on another and checks
// what the guest sees is what a first machine saw.  No GPU, no XBE.
//
// The one exception, as on hardware: a quick reboot into another XBE keeps
// the pages the title persisted (MmPersistContiguousMemory) at the same
// physical addresses, and the saved frame buffer (AvSetSavedDataAddress).
// That part boots two HLE machines on a minimal, generated XBE.
// ---------------------------------------------------------------------------
#include "systems/microsoft/xbox/xbox_system.hpp"
#include "systems/microsoft/xbox/hle/bootstrap.hpp"
#include "systems/microsoft/xbox/hle/relaunch.hpp"
#include "systems/microsoft/xbox/emu_thread.hpp"
#ifdef XERMU_TEST_RENDERER_RESET
#include "gpu/nv2a_vk_renderer.hpp"
#endif
#include "test_executor.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

void check(bool ok, const char* what) {
    std::printf("  %-66s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}

// A host sink that only counts: the process-wide default, as the frontend's.
struct CountingSink final : systems::xbox::AudioSink {
    int resets = 0;
    uint64_t frames = 0;
    void push(const int16_t*, uint32_t n, uint32_t, uint32_t) override { frames += n; }
    void reset() override { ++resets; frames = 0; }
};

struct Machine {
    std::unique_ptr<Executor> exec = make_test_executor();
    std::unique_ptr<systems::xbox::XboxHardware> hw;
    Machine() { hw.reset(systems::xbox::xbox_setup(*exec, systems::xbox::XboxOptions{})); }
    ~Machine() {
        // (as XboxSystem::shutdown)
        if (hw) hw->stop_device_threads();
        exec->destroy();
        hw.reset();
    }
    uint32_t rd(uint32_t pa) { return hw->mmio.read(pa, 4); }
    void wr(uint32_t pa, uint32_t v) { hw->mmio.write(pa, v, 4); }
    uint8_t cmos(uint8_t i) { exec->io_write(0x70, i, 1); return uint8_t(exec->io_read(0x71, 1)); }
    void ticks(uint32_t n) { for (uint32_t i = 0; i < n; ++i) systems::xbox::hw_tick_callback(hw.get()); }
};

// What the guest sees of the devices the test dirties.
struct Probe {
    std::vector<uint32_t> apu_regs, gp_xmem, ep_xmem, nv2a;
    uint8_t pic_imr[2] = {};
    std::vector<uint8_t> cmos_ram;
    uint64_t device_time = 0;
};

constexpr uint32_t APU_REGS[] = {chip::papu::IEN, chip::papu::FENADDR, chip::papu::VPVADDR,
                                 chip::papu::VPSGEADDR, chip::papu::VPSSLADDR, chip::papu::GPSADDR,
                                 chip::papu::GPFADDR, chip::papu::EPSADDR, chip::papu::EPFADDR};
constexpr uint32_t NV2A_REGS[] = {0x002000 + systems::xbox::pfifo::RAMFC, 0x002000 + systems::xbox::pfifo::CACHE1_PUSH1,
                                  0x600000 + systems::xbox::pcrtc::START, 0x600000 + systems::xbox::pcrtc::INTR_EN};
constexpr uint32_t GP_WORDS = 64, EP_WORDS = 64;

Probe probe(Machine& m) {
    using namespace systems::xbox;
    Probe p;
    for (uint32_t r : APU_REGS) p.apu_regs.push_back(m.rd(APU_BASE + r));
    for (uint32_t i = 0; i < GP_WORDS; ++i)
        p.gp_xmem.push_back(m.rd(APU_BASE + chip::papu::GP_BASE + chip::papu::GPXMEM + i * 4));
    for (uint32_t i = 0; i < EP_WORDS; ++i)
        p.ep_xmem.push_back(m.rd(APU_BASE + chip::papu::EP_BASE + chip::papu::EPXMEM + i * 4));
    for (uint32_t r : NV2A_REGS) p.nv2a.push_back(m.rd(NV2A_BASE + r));
    p.pic_imr[0] = uint8_t(m.exec->io_read(0x21, 1));
    p.pic_imr[1] = uint8_t(m.exec->io_read(0xA1, 1));
    for (uint8_t i = 0x10; i < 0x80; ++i) p.cmos_ram.push_back(m.cmos(i));
    p.device_time = m.hw->device_time;
    return p;
}

// A title's worth of device state.
void dirty(Machine& m) {
    using namespace systems::xbox;
    uint32_t v = 0x1000;
    for (uint32_t r : APU_REGS) m.wr(APU_BASE + r, (v += 0x1000) & 0x03FFF000u);
    for (uint32_t i = 0; i < GP_WORDS; ++i)
        m.wr(APU_BASE + chip::papu::GP_BASE + chip::papu::GPXMEM + i * 4, 0x00A5A500u + i);
    for (uint32_t i = 0; i < EP_WORDS; ++i)
        m.wr(APU_BASE + chip::papu::EP_BASE + chip::papu::EPXMEM + i * 4, 0x005A5A00u + i);
    m.wr(NV2A_BASE + 0x600000 + pcrtc::INTR_EN, 1);
    m.exec->io_write(0x21, 0x5A, 1);
    m.exec->io_write(0xA1, 0xA5, 1);
    for (uint8_t i = 0x10; i < 0x80; ++i) {
        m.exec->io_write(0x70, i, 1);
        m.exec->io_write(0x71, uint8_t(i ^ 0xC3), 1);
    }
    // The channel set-up (RAMFC, CACHE1_PUSH1: channel 1, DMA mode) and the
    // frame buffer address.
    m.wr(NV2A_BASE + 0x002000 + pfifo::RAMFC, 0x00012000u);
    m.wr(NV2A_BASE + 0x002000 + pfifo::CACHE1_PUSH1, 0x101);
    m.wr(NV2A_BASE + 0x600000 + pcrtc::START, 0x00200000u);
    m.ticks(500);
}

template <class T> bool same(const std::vector<T>& a, const std::vector<T>& b) { return a == b; }
template <class T> bool all_differ(const std::vector<T>& a, const std::vector<T>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i] == b[i]) return false;
    return true;
}

void test_devices_at_power_on() {
    std::printf("A machine after a dirtied one starts at power-on\n");
    Probe first;
    { Machine m; first = probe(m); }

    Probe dirtied;
    {
        Machine m;
        dirty(m);
        dirtied = probe(m);
        // (else the comparison below proves nothing)
        check(all_differ(first.apu_regs, dirtied.apu_regs), "the title changed the APU registers");
        check(all_differ(first.gp_xmem, dirtied.gp_xmem), "  the GP DSP's X memory");
        check(all_differ(first.ep_xmem, dirtied.ep_xmem), "  the EP DSP's X memory");
        check(all_differ(first.nv2a, dirtied.nv2a), "  the NV2A registers (PFIFO, PCRTC)");
        check(first.pic_imr[0] != dirtied.pic_imr[0] && first.pic_imr[1] != dirtied.pic_imr[1], "  the PIC masks");
        check(all_differ(first.cmos_ram, dirtied.cmos_ram), "  the CMOS RAM");
        check(dirtied.device_time == 500, "  the device clock");
    }

    Machine next;
    const Probe p = probe(next);
    check(same(p.apu_regs, first.apu_regs), "next machine: APU registers at power-on");
    check(same(p.gp_xmem, first.gp_xmem), "next machine: GP DSP memory at power-on");
    check(same(p.ep_xmem, first.ep_xmem), "next machine: EP DSP memory at power-on");
    check(same(p.nv2a, first.nv2a), "next machine: NV2A registers at power-on");
    check(p.pic_imr[0] == first.pic_imr[0] && p.pic_imr[1] == first.pic_imr[1], "next machine: PIC masks at power-on");
    check(same(p.cmos_ram, first.cmos_ram), "next machine: CMOS RAM at power-on");
    check(p.device_time == 0, "next machine: device clock at zero");
}

// The host audio sink outlives machines: each power-on drops what the last
// machine queued.
void test_audio_sink_reset() {
    std::printf("The host audio sink is reset at each power-on\n");
    CountingSink sink;
    systems::xbox::audio_sink_set_default(&sink);
    {
        Machine a;
        check(sink.resets == 1, "first machine: sink reset at power-on");
        const int16_t pcm[64] = {1, 2, 3};
        sink.push(pcm, 32, 48000, 2);   // (audio the title queued)
    }
    {
        Machine b;
        check(sink.resets == 2, "second machine: sink reset at power-on");
        check(sink.frames == 0, "second machine: the first one's audio dropped");
    }
    systems::xbox::audio_sink_set_default(nullptr);
}

#ifdef XERMU_TEST_RENDERER_RESET
// The renderer is host-lifetime too: attach_guest_ram() starts each machine
// from the power-on state buffer (reset_state()).  Without a GPU, what it
// writes: all zero but "no pending draw".
void test_renderer_power_on_state() {
    std::printf("The renderer's state buffer at power-on\n");
    using systems::xbox::GpuBufferLayout;
    std::vector<uint8_t> buf(GpuBufferLayout::TOTAL_SIZE, 0xA5);   // a title's leftovers
    auto* ctl = reinterpret_cast<systems::xbox::PfifoControlBlock*>(buf.data() + GpuBufferLayout::CTL_OFFSET);
    ctl->pending_kind = 1;
    systems::xbox::Nv2aVkRenderer::power_on_state(buf.data());
    check(ctl->pending_kind == ~0u, "no pending draw");
    ctl->pending_kind = 0;
    bool zero = true;
    for (uint8_t b : buf) zero &= b == 0;
    check(zero, "everything else zero (pusher, CACHE1, PGRAPH, vertex state, draws)");
}
#endif

// ---- The persistence exception: a quick reboot ----

// The smallest XBE boot_hle takes: headers only, a 64 KB image at 0x10000,
// an entry point and an empty kernel thunk table inside it.  It never runs.
std::vector<uint8_t> tiny_xbe() {
    std::vector<uint8_t> f(0x1000, 0);
    auto put = [&](uint32_t off, uint32_t v) { memcpy(&f[off], &v, 4); };
    const uint32_t base = 0x10000;
    memcpy(f.data(), "XBEH", 4);
    put(0x104, base);
    put(0x108, 0x1000);                          // size of headers
    put(0x10C, 0x10000);                         // size of image
    put(0x110, 0x178);
    put(0x120, base + 0x800);                    // section headers (none)
    put(0x128, (base + 0x900) ^ 0xA8FC57ABu);    // entry point (retail key)
    put(0x130, 0x10000);                         // stack
    put(0x158, (base + 0xA00) ^ 0x5B6D40B6u);    // kernel thunk table (empty)
    return f;
}

struct HleMachine {
    systems::xbox::XboxSystem sys;
    bool ok = false;
    uint32_t scratch = 0;   // a page for the calls' stack frames
    explicit HleMachine(const systems::xbox::BootConfig& cfg) {
        ok = systems::xbox::boot_hle(sys, cfg);
        if (ok) scratch = sys.hle_heap.alloc(0x1000);
    }
    uint8_t* ram(uint32_t pa) { return sys.exec->phys + pa; }
    // A kernel export, as the title's thunk calls it (stdcall).
    uint32_t call(uint32_t ordinal, std::initializer_list<uint32_t> args) {
        Executor& e = *sys.exec;
        const uint32_t esp = scratch + 0x800;
        uint32_t at = esp;
        const uint32_t ret = 0;
        memcpy(ram(at), &ret, 4);
        for (uint32_t a : args) { at += 4; memcpy(ram(at), &a, 4); }
        e.ctx.gp[GP_ESP] = esp;
        xbe::default_hle_handler(e, ordinal, &sys.hle_heap);
        return e.ctx.gp[GP_EAX];
    }
    uint32_t alloc_contiguous(uint32_t size, uint8_t fill) {
        const uint32_t va = call(xbe::ORD_MmAllocateContiguousMemory, {size});
        if (va) memset(ram(va & 0x7FFFFFFFu), fill, size);
        return va;
    }
    bool filled(uint32_t va, uint32_t size, uint8_t fill) {
        const uint8_t* p = ram(va & 0x7FFFFFFFu);
        for (uint32_t i = 0; i < size; ++i)
            if (p[i] != fill) return false;
        return true;
    }
    bool none_filled(uint32_t va, uint32_t size, uint8_t fill) {
        const uint8_t* p = ram(va & 0x7FFFFFFFu);
        for (uint32_t i = 0; i < size; ++i)
            if (p[i] == fill) return false;
        return true;
    }
    bool is_free(uint32_t pa) const { return sys.hle_heap.pages.is_free(pa >> 12); }
};

void test_quick_reboot_persistence() {
    std::printf("A quick reboot keeps exactly the persisted pages and the saved frame buffer\n");
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() /
        ("xermu_machine_reset_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir / "hdd");
    const std::vector<uint8_t> xbe = tiny_xbe();
    std::ofstream(dir / "default.xbe", std::ios::binary)
        .write(reinterpret_cast<const char*>(xbe.data()), std::streamsize(xbe.size()));
    systems::xbox::BootConfig cold;
    cold.xbe_path = (dir / "default.xbe").string();
    cold.hdd_dir = (dir / "hdd").string();

    constexpr uint32_t KEEP = 0x3000, LOOSE = 0x2000, FB = 0x4000, UNDONE = 0x1000;
    uint32_t keep = 0, loose = 0, fb = 0, undone = 0;
    systems::xbox::BootConfig next = cold;
    {
        HleMachine a(cold);
        check(a.ok, "first title boots (HLE)");
        if (!a.ok) return;
        check(a.call(xbe::ORD_AvGetSavedDataAddress, {}) == 0, "cold boot: no saved frame buffer");
        keep   = a.alloc_contiguous(KEEP, 0x11);
        loose  = a.alloc_contiguous(LOOSE, 0x22);
        fb     = a.alloc_contiguous(FB, 0x33);
        undone = a.alloc_contiguous(UNDONE, 0x44);
        check(keep && loose && fb && undone, "the title allocates contiguous memory");
        a.call(xbe::ORD_MmPersistContiguousMemory, {keep, KEEP, 1});
        a.call(xbe::ORD_MmPersistContiguousMemory, {undone, UNDONE, 1});
        a.call(xbe::ORD_MmPersistContiguousMemory, {undone, UNDONE, 0});   // changed its mind
        a.call(xbe::ORD_AvSetSavedDataAddress, {fb});                        // D3D's PersistDisplay
        check(a.call(xbe::ORD_AvGetSavedDataAddress, {}) == fb, "AvGetSavedDataAddress: what was set");

        systems::xbox::BootConfig full = cold;
        systems::xbox::carry_persisted_memory(a.sys.hle_heap, *a.sys.exec, 1, full);
        check(full.persisted_memory.empty() && full.av_saved_data == 0, "a full reboot keeps nothing");
        systems::xbox::carry_persisted_memory(a.sys.hle_heap, *a.sys.exec, 2, next);
        uint32_t bytes = 0;
        for (const auto& r : next.persisted_memory) bytes += uint32_t(r.data.size());
        check(bytes == KEEP + FB && next.av_saved_data == fb,
              "a quick reboot carries the persisted pages and the frame buffer");
        // The machine goes; its RAM with it.
    }

    {
        HleMachine b(next);
        check(b.ok, "next title boots after the quick reboot");
        if (!b.ok) return;
        check(b.filled(keep, KEEP, 0x11), "next title: persisted pages kept at the same address");
        check(b.filled(fb, FB, 0x33), "next title: the saved frame buffer kept");
        check(b.call(xbe::ORD_AvGetSavedDataAddress, {}) == fb, "next title: AvGetSavedDataAddress returns it");
        check(b.none_filled(loose, LOOSE, 0x22), "next title: pages not persisted are gone");
        check(b.none_filled(undone, UNDONE, 0x44), "next title: pages un-persisted are gone");
        check(!b.is_free(keep & 0x7FFFFFFFu) && !b.is_free(fb & 0x7FFFFFFFu),
              "next title: kept pages are allocated, not free memory");
        check(b.sys.hle_heap.persisted_pages.count((keep & 0x7FFFFFFFu) >> 12) == 1,
              "next title: kept pages are still persisted");
        b.call(xbe::ORD_MmPersistContiguousMemory, {fb, FB, 0});
        b.call(xbe::ORD_MmFreeContiguousMemory, {fb});
        check(b.is_free(fb & 0x7FFFFFFFu), "next title: the frame buffer can be freed");
    }

    {
        HleMachine c(cold);
        check(c.ok && c.call(xbe::ORD_AvGetSavedDataAddress, {}) == 0 && c.none_filled(keep, KEEP, 0x11),
              "a cold boot after it keeps nothing");
    }
    std::error_code ec;
    fs::remove_all(dir, ec);

    // The next title's image pages (just below the kernel image) go around
    // persisted pages in their way, and those outside RAM are dropped.
    systems::xbox::BootConfig cfg;
    cfg.persisted_memory.push_back({0x03E00000u, std::vector<uint8_t>(0x8000, 0)});
    cfg.persisted_memory.push_back({0x08000000u, std::vector<uint8_t>(0x1000, 0)});   // past 64 MB
    const auto kept = systems::xbox::persisted_ranges_to_keep(cfg, 0x04000000u, 0x03F00000u);
    check(kept.size() == 1 && kept[0]->pa == 0x03E00000u, "persisted ranges outside RAM are dropped");
    check(systems::xbox::place_image_pages(0x03F00000u, 0x200000u, 0x20000u, kept) == 0x03C00000u,
          "the image's pages go below persisted pages in their way");
    check(systems::xbox::place_image_pages(0x03F00000u, 0x80000u, 0x20000u, {}) == 0x03E80000u,
          "  and just below the kernel image otherwise");
}

// The frontend's per-frame GPU pusher run goes to the emulation thread: the
// pusher writes back device state (PGRAPH's flip counters, DMA_GET, traps)
// that the guest's CPU thread writes too, and from the frontend's thread a
// guest write landing during a render was lost (a vblank ISR's flip read
// increment: the pusher then waited in a flip stall for good).
void test_gpu_pusher_on_emu_thread() {
    std::printf("GPU pusher requests run on the emulation thread\n");
    struct Hook {
        std::atomic<int> runs{0};
        std::atomic<bool> other_thread{false};
        std::thread::id caller;
    } hook;
    hook.caller = std::this_thread::get_id();
    systems::xbox::XboxSystem sys;
    systems::xbox::XboxOptions opts;
    opts.device_threads = false;
    sys.hw = systems::xbox::xbox_setup(*sys.exec, opts);
    sys.running = false;   // no guest code: the thread only serves requests
    systems::xbox::Nv2aState& nv = sys.hw->nv2a;
    nv.gpu_pusher = true;
    nv.pusher_sync_user = &hook;
    nv.pusher_sync = [](void* u) {
        auto* h = static_cast<Hook*>(u);
        if (std::this_thread::get_id() != h->caller) h->other_thread = true;
        ++h->runs;
    };
    systems::xbox::EmuThread t;
    check(!t.request_gpu_pusher(), "not started: the caller runs the pusher itself");
    t.start(&sys, nullptr, systems::xbox::BootMode::Hle);
    check(t.request_gpu_pusher(), "started: the request is queued");
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (hook.runs == 0 && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    t.stop();
    check(hook.runs == 1, "the pusher ran once for one request");
    check(hook.other_thread, "on the emulation thread, not the caller's");
    check(!t.request_gpu_pusher(), "stopped: the caller runs the pusher itself");
    nv.pusher_sync = nullptr;
}

// The window's display latch (EmuThread::request_frame_hook) runs on the
// emulation thread, the one that runs the guest CPU, also while paused: the
// window thread never reads guest RAM, whose GPU-guarded pages fault into
// that thread's flush of the GPU's work and a wait for it (a frozen window,
// or a deadlock in the fault handler when another thread ran the flush).
void test_frame_hook_on_emu_thread() {
    std::printf("Display latch requests run on the emulation thread, also paused\n");
    struct Hook {
        std::atomic<int> runs{0};
        std::atomic<bool> other_thread{false};
        std::atomic<bool> device_thread{false};
        std::thread::id caller;
    } hook;
    hook.caller = std::this_thread::get_id();
    systems::xbox::XboxSystem sys;
    systems::xbox::XboxOptions opts;
    opts.device_threads = false;
    sys.hw = systems::xbox::xbox_setup(*sys.exec, opts);
    sys.running = false;   // no guest code: the thread only serves requests
    systems::xbox::EmuThread t;
    t.frame_hook_user = &hook;
    t.frame_hook = [](void* u) {
        auto* h = static_cast<Hook*>(u);
        if (std::this_thread::get_id() != h->caller) h->other_thread = true;
        if (Executor::tl_device_thread) h->device_thread = true;   // (it must not be one)
        ++h->runs;
    };
    auto wait_runs = [&](int n) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (hook.runs < n && std::chrono::steady_clock::now() < until)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    };
    check(!t.request_frame_hook(), "not started: the caller latches itself");
    t.start(&sys, nullptr, systems::xbox::BootMode::Hle);
    check(t.request_frame_hook(), "started: the request is queued");
    wait_runs(1);
    check(hook.runs == 1, "the latch ran once for one request");
    check(hook.other_thread, "on the emulation thread, not the caller's");
    check(!hook.device_thread, "not a device thread (a device thread reads pages the GPU's posted work will write as they are)");
    t.pause();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));   // (the thread waits paused)
    check(t.request_frame_hook(), "paused: the request is queued");
    wait_runs(2);
    check(hook.runs == 2, "paused: the latch still runs (frame advance shows its frame)");
    t.resume();
    t.stop();
    check(!t.request_frame_hook(), "stopped: the caller latches itself");
}

} // namespace

int main() {
    test_devices_at_power_on();
    test_audio_sink_reset();
    test_quick_reboot_persistence();
    test_gpu_pusher_on_emu_thread();
    test_frame_hook_on_emu_thread();
#ifdef XERMU_TEST_RENDERER_RESET
    test_renderer_power_on_state();
#endif
    if (g_failures) {
        std::printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("all checks passed\n");
    return 0;
}
