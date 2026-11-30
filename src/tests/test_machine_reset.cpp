// ---------------------------------------------------------------------------
// test_machine_reset.cpp — nothing of one emulated machine reaches the next.
//
// The frontend drops the machine when another title is picked (or the title
// reboots into another XBE) and creates a new one in the same process.  What
// lives in the machine (XboxHardware, the Executor, the HLE heap) starts at
// power-on by construction; what outlives it (the host audio sink, the GPU
// renderer's state buffer) must be reset on attach (doc/DESIGN.md, "Machine
// lifetime").  This test powers a machine on, dirties its devices the way a
// title would (APU registers and DSP memories, NV2A registers, the PIC, CMOS
// RAM, a few hundred device ticks), drops it, powers on another and checks
// what the guest sees is what a first machine saw.  No GPU, no XBE.
// ---------------------------------------------------------------------------
#include "xbox/setup.hpp"
#ifdef XERMU_TEST_RENDERER_RESET
#include "gpu/nv2a_vk_renderer.hpp"
#endif

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

namespace {

int g_failures = 0;

void check(bool ok, const char* what) {
    std::printf("  %-66s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}

// A host sink that only counts: the process-wide default, as the frontend's.
struct CountingSink final : xbox::AudioSink {
    int resets = 0;
    uint64_t frames = 0;
    void push(const int16_t*, uint32_t n, uint32_t, uint32_t) override { frames += n; }
    void reset() override { ++resets; frames = 0; }
};

struct Machine {
    std::unique_ptr<Executor> exec = std::make_unique<Executor>();
    std::unique_ptr<xbox::XboxHardware> hw;
    // The NV2A's register window as fastmem commits it (exec.ram +
    // 0xFD000000), when the Executor did not commit one: the PFIFO poll in
    // hw_tick_callback reads the title's channel set-up from there.
    std::vector<uint8_t> nv2a_window;
    Machine() {
        hw.reset(xbox::xbox_setup(*exec, xbox::XboxOptions{}));
        if (!hw->nv2a.fastmem_nv2a) {
            nv2a_window.assign(xbox::NV2A_SIZE, 0);
            hw->nv2a.fastmem_nv2a = nv2a_window.data();
        }
    }
    ~Machine() {
        // (as XboxSystem::shutdown)
        if (hw) hw->stop_device_threads();
        exec->destroy();
        hw.reset();
    }
    uint32_t rd(uint32_t pa) { return hw->mmio.read(pa, 4); }
    void wr(uint32_t pa, uint32_t v) { hw->mmio.write(pa, v, 4); }
    uint8_t cmos(uint8_t i) { exec->io_write(0x70, i, 1); return uint8_t(exec->io_read(0x71, 1)); }
    void ticks(uint32_t n) { for (uint32_t i = 0; i < n; ++i) xbox::hw_tick_callback(hw.get()); }
    void nv2a_window_write(uint32_t off, uint32_t v) { memcpy(hw->nv2a.fastmem_nv2a + off, &v, 4); }
};

// What the guest sees of the devices the test dirties.
struct Probe {
    std::vector<uint32_t> apu_regs, gp_xmem, ep_xmem, nv2a;
    uint8_t pic_imr[2] = {};
    std::vector<uint8_t> cmos_ram;
    uint64_t device_time = 0;
};

constexpr uint32_t APU_REGS[] = {xbox::papu::IEN, xbox::papu::FENADDR, xbox::papu::VPVADDR,
                                 xbox::papu::VPSGEADDR, xbox::papu::VPSSLADDR, xbox::papu::GPSADDR,
                                 xbox::papu::GPFADDR, xbox::papu::EPSADDR, xbox::papu::EPFADDR};
constexpr uint32_t NV2A_REGS[] = {0x002000 + xbox::pfifo::RAMFC, 0x002000 + xbox::pfifo::CACHE1_PUSH1,
                                  0x600000 + xbox::pcrtc::START, 0x600000 + xbox::pcrtc::INTR_EN};
constexpr uint32_t GP_WORDS = 64, EP_WORDS = 64;

Probe probe(Machine& m) {
    using namespace xbox;
    Probe p;
    for (uint32_t r : APU_REGS) p.apu_regs.push_back(m.rd(APU_BASE + r));
    for (uint32_t i = 0; i < GP_WORDS; ++i)
        p.gp_xmem.push_back(m.rd(APU_BASE + papu::GP_BASE + papu::GPXMEM + i * 4));
    for (uint32_t i = 0; i < EP_WORDS; ++i)
        p.ep_xmem.push_back(m.rd(APU_BASE + papu::EP_BASE + papu::EPXMEM + i * 4));
    for (uint32_t r : NV2A_REGS) p.nv2a.push_back(m.rd(NV2A_BASE + r));
    p.pic_imr[0] = uint8_t(m.exec->io_read(0x21, 1));
    p.pic_imr[1] = uint8_t(m.exec->io_read(0xA1, 1));
    for (uint8_t i = 0x10; i < 0x80; ++i) p.cmos_ram.push_back(m.cmos(i));
    p.device_time = m.hw->device_time;
    return p;
}

// A title's worth of device state.
void dirty(Machine& m) {
    using namespace xbox;
    uint32_t v = 0x1000;
    for (uint32_t r : APU_REGS) m.wr(APU_BASE + r, (v += 0x1000) & 0x03FFF000u);
    for (uint32_t i = 0; i < GP_WORDS; ++i)
        m.wr(APU_BASE + papu::GP_BASE + papu::GPXMEM + i * 4, 0x00A5A500u + i);
    for (uint32_t i = 0; i < EP_WORDS; ++i)
        m.wr(APU_BASE + papu::EP_BASE + papu::EPXMEM + i * 4, 0x005A5A00u + i);
    m.wr(NV2A_BASE + 0x600000 + pcrtc::INTR_EN, 1);
    m.exec->io_write(0x21, 0x5A, 1);
    m.exec->io_write(0xA1, 0xA5, 1);
    for (uint8_t i = 0x10; i < 0x80; ++i) {
        m.exec->io_write(0x70, i, 1);
        m.exec->io_write(0x71, uint8_t(i ^ 0xC3), 1);
    }
    // What D3D writes straight into the committed NV2A window, which the
    // PFIFO poll picks up: the channel set-up (RAMFC, CACHE1_PUSH1: channel
    // 1, DMA mode) and the frame buffer address.
    m.nv2a_window_write(0x002000 + pfifo::RAMFC, 0x00012000u);
    m.nv2a_window_write(0x002000 + pfifo::CACHE1_PUSH1, 0x101);
    m.nv2a_window_write(0x600000 + pcrtc::START, 0x00200000u);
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

// The PFIFO poll acts on a change of the channel set-up in the committed
// NV2A window.  What it last saw is the machine's: a title that sets up the
// same channel as the one before it still gets its RAMFC context loaded
// (function statics once kept the last machine's values, and the second
// title's pusher never started).
void test_pfifo_poll_per_machine() {
    std::printf("The fastmem PFIFO poll starts afresh on each machine\n");
    for (int n = 0; n < 2; ++n) {
        Machine m;
        check(m.hw->fastmem_pfifo_seen.push0 == 0 && m.hw->fastmem_pfifo_seen.push1 == 0 &&
                  m.hw->fastmem_pfifo_seen.inst == 0,
              n ? "second machine: nothing seen yet" : "first machine: nothing seen yet");
        m.nv2a_window_write(0x002000 + xbox::pfifo::CACHE1_PUSH1, 0x101);
        m.ticks(1);
        check(m.hw->nv2a.pfifo_regs[xbox::pfifo::CACHE1_PUSH1 / 4] == 0x101,
              n ? "second machine: its channel select reached PFIFO" : "first machine: its channel select reached PFIFO");
    }
}

// The host audio sink outlives machines: each power-on drops what the last
// machine queued.
void test_audio_sink_reset() {
    std::printf("The host audio sink is reset at each power-on\n");
    CountingSink sink;
    xbox::audio_sink_set_default(&sink);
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
    xbox::audio_sink_set_default(nullptr);
}

#ifdef XERMU_TEST_RENDERER_RESET
// The renderer is host-lifetime too: attach_guest_ram() starts each machine
// from the power-on state buffer (reset_state()).  Without a GPU, what it
// writes: all zero but "no pending draw".
void test_renderer_power_on_state() {
    std::printf("The renderer's state buffer at power-on\n");
    using xbox::GpuBufferLayout;
    std::vector<uint8_t> buf(GpuBufferLayout::TOTAL_SIZE, 0xA5);   // a title's leftovers
    auto* ctl = reinterpret_cast<xbox::PfifoControlBlock*>(buf.data() + GpuBufferLayout::CTL_OFFSET);
    ctl->pending_kind = 1;
    xbox::Nv2aVkRenderer::power_on_state(buf.data());
    check(ctl->pending_kind == ~0u, "no pending draw");
    ctl->pending_kind = 0;
    bool zero = true;
    for (uint8_t b : buf) zero &= b == 0;
    check(zero, "everything else zero (pusher, CACHE1, PGRAPH, vertex state, draws)");
}
#endif

} // namespace

int main() {
    test_devices_at_power_on();
    test_pfifo_poll_per_machine();
    test_audio_sink_reset();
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
