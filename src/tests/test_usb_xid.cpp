// test_usb_xid.cpp — the OHCI controller with an Xbox controller plugged in
// (src/chip/bus/usb/ohci/ohci.hpp, usb_device.hpp, xid_gamepad.hpp), driven the way XAPI's USB stack drives it: endpoint
// and transfer descriptors in guest RAM, one frame per 716 device ticks,
// the done queue written back to the HCCA.  Enumerates the controller's hub
// and the XID gamepad behind it, then reads input reports and sends a
// rumble report.  Then the frame timer against the OHCI 1.0a specification
// (frame_timing): FrameNumber on entering USBOPERATIONAL, HccaPad1,
// FrameInterval and FRT taken at the next SOF, FmRemaining to the CPU step,
// periodic lists from PeriodicStart, the Done Queue Interrupt Counter.
#include "systems/microsoft/xbox/chips.hpp"
#include "devices/usb/xid_gamepad.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

using namespace systems::xbox;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

static std::vector<uint8_t> ram(0x100000);
static OhciState hc;
static int irq_level = 0;

static constexpr uint32_t USB0_PA = 0xFED00000;

static uint32_t rd32(uint32_t a) { uint32_t v; memcpy(&v, ram.data() + a, 4); return v; }
static void wr32(uint32_t a, uint32_t v) { memcpy(ram.data() + a, &v, 4); }
static uint32_t reg(uint32_t off) { return OhciState::mmio_read(USB0_PA + off, 4, &hc); }
static void set_reg(uint32_t off, uint32_t v) { OhciState::mmio_write(USB0_PA + off, v, 4, &hc); }

static constexpr uint32_t HCCA = 0x10000, ED = 0x11000, TD0 = 0x12000, BUF = 0x20000;
static constexpr uint32_t INT_ED = 0x11100, INT_TD = 0x13000, INT_BUF = 0x21000;

static void run_frames(int n) { for (int i = 0; i < n * (int)OhciState::FRAME_TICKS; ++i) hc.tick(); }

// Take the done queue as the driver's DPC would: returns its head TD.
static uint32_t take_done() {
    const uint32_t head = rd32(HCCA + 0x84) & ~0xFu;
    wr32(HCCA + 0x84, 0);
    set_reg(chip::ohci::INTERRUPT_STATUS, chip::ohci::INTR_WDH);
    return head;
}

// A general TD: direction pid (0 SETUP, 1 OUT, 2 IN), toggle (-1: from the
// ED), buffer [buf, buf+len), next TD.
static void make_td(uint32_t td, uint32_t pid, int toggle, uint32_t buf, uint32_t len, uint32_t next) {
    uint32_t w0 = (1u << 18) | (pid << 19) | (0u << 21) | (0xFu << 28);   // R, DP, DI 0, CC not accessed
    if (toggle >= 0) w0 |= (2u | (uint32_t)toggle) << 24;
    wr32(td, w0);
    wr32(td + 4, len ? buf : 0);
    wr32(td + 8, next);
    wr32(td + 12, len ? buf + len - 1 : 0);
}

// A control transfer to `addr` on the control list; returns the condition
// code of the first failing TD (0 if all completed) and leaves the data
// stage's bytes at BUF + 8.
static uint32_t control(uint8_t addr, const uint8_t setup[8], uint32_t* got = nullptr, const uint8_t* out = nullptr) {
    const uint16_t wlength = setup[6] | (setup[7] << 8);
    const bool in = setup[0] & 0x80;
    memcpy(ram.data() + BUF, setup, 8);
    if (out) memcpy(ram.data() + BUF + 8, out, wlength);
    else memset(ram.data() + BUF + 8, 0xCC, 0x100);
    const uint32_t t_setup = TD0, t_data = TD0 + 0x10, t_status = TD0 + 0x20, t_tail = TD0 + 0x30;
    make_td(t_setup, 0, 0, BUF, 8, wlength ? t_data : t_status);
    if (wlength) make_td(t_data, in ? 2 : 1, 1, BUF + 8, wlength, t_status);
    make_td(t_status, in ? 1 : 2, 1, 0, 0, t_tail);           // status: the other direction
    wr32(ED, addr | (0u << 7) | (64u << 16));                  // FA, EP 0, D from TD, full speed, MPS 64
    wr32(ED + 4, t_tail);
    wr32(ED + 8, t_setup);
    wr32(ED + 12, 0);
    set_reg(chip::ohci::CONTROL_HEAD_ED, ED);
    set_reg(chip::ohci::COMMAND_STATUS, chip::ohci::CMD_CLF);
    run_frames(2);   // run at a frame boundary, written back at the next
    const uint32_t done = take_done();
    CHECK(done != 0);
    for (uint32_t td : {t_setup, wlength ? t_data : 0u, t_status}) {
        if (!td) continue;
        const uint32_t cc = rd32(td) >> 28;
        if (cc != 0) return cc;
    }
    if (got) {
        const uint32_t cbp = rd32(t_data + 4);
        *got = cbp ? cbp - (BUF + 8) : wlength;
    }
    return 0;
}

static uint32_t get_descriptor(uint8_t addr, uint8_t type, uint16_t len, uint32_t* got) {
    const uint8_t s[8] = {0x80, device::usb::GET_DESCRIPTOR, 0, type, 0, 0, (uint8_t)len, (uint8_t)(len >> 8)};
    return control(addr, s, got);
}

// The frame timer (OHCI 1.0a 5.4, 6.3.1, 6.3.2, 6.4.4.6, 6.4.5.1, 7.1.2,
// 7.3), on a controller of its own.
static void frame_timing() {
    printf("frame timing\n");
    OhciState h;
    h.init(4);
    h.mem = {ram.data(), (uint32_t)ram.size()};
    uint32_t sub = 0;
    h.clock.sub = &sub;
    auto r = [&](uint32_t off) { return OhciState::mmio_read(USB0_PA + off, 4, &h); };
    auto w = [&](uint32_t off, uint32_t v) { OhciState::mmio_write(USB0_PA + off, v, 4, &h); };
    auto ticks = [&](uint32_t n) { for (uint32_t i = 0; i < n; ++i) h.tick(); };
    const uint32_t hcca = 0x30000;
    w(chip::ohci::HCCA, hcca);
    wr32(hcca + 0x80, 0xFFFFFFFFu);

    // Entering USBOPERATIONAL: FrameNumber + 1, FrameRemaining = FI, no SOF.
    CHECK(r(chip::ohci::FM_NUMBER) == 0 && r(chip::ohci::FM_REMAINING) == 0);
    w(chip::ohci::CONTROL, chip::ohci::CTRL_HCFS_OPER);
    CHECK(r(chip::ohci::FM_NUMBER) == 1);
    CHECK(r(chip::ohci::FM_REMAINING) == 0x2EDF);
    CHECK(!(r(chip::ohci::INTERRUPT_STATUS) & chip::ohci::INTR_SF));
    CHECK(rd32(hcca + 0x80) == 0xFFFFFFFFu);                  // not written yet

    // FmRemaining: one count a bit time (3000/179 a device tick), to the
    // CPU step (1024 a tick).
    ticks(179);                                               // 3000 bit times
    CHECK(r(chip::ohci::FM_REMAINING) == 0x2EDF - 3000);
    sub = 512;                                                // + 8.38 bit times
    CHECK(r(chip::ohci::FM_REMAINING) == 0x2EDF - 3008);
    sub = 0;

    // The frame boundary after 12000 bit times (716 ticks): FrameNumber 2,
    // HccaFrameNumber and HccaPad1 (0), StartOfFrame.
    ticks(716 - 179 - 1);
    CHECK(r(chip::ohci::FM_NUMBER) == 1 && !(r(chip::ohci::INTERRUPT_STATUS) & chip::ohci::INTR_SF));
    ticks(1);
    CHECK(r(chip::ohci::FM_NUMBER) == 2 && (r(chip::ohci::INTERRUPT_STATUS) & chip::ohci::INTR_SF));
    CHECK(rd32(hcca + 0x80) == 2);
    CHECK(r(chip::ohci::FM_REMAINING) == 0x2EDF);
    w(chip::ohci::INTERRUPT_STATUS, chip::ohci::INTR_SF);

    // A new FrameInterval (and its toggle) takes effect at the next SOF:
    // this frame keeps 12000 bit times, the next has 11001.
    w(chip::ohci::FM_INTERVAL, 0x80000000u | (0x2778u << 16) | (0x2EDF - 999));
    CHECK(r(chip::ohci::FM_REMAINING) == 0x2EDF);                   // FRT still 0
    ticks(716);
    CHECK(r(chip::ohci::FM_NUMBER) == 3);
    CHECK(r(chip::ohci::FM_REMAINING) == (0x80000000u | (0x2EDF - 999)));
    w(chip::ohci::FM_INTERVAL, (0x2778u << 16) | 0x2EDF);           // for the frame after this one
    // 11001 bit times = 656.39 ticks: the boundary at the 657th.
    ticks(656);
    CHECK(r(chip::ohci::FM_NUMBER) == 3);
    ticks(1);
    CHECK(r(chip::ohci::FM_NUMBER) == 4);
    CHECK(r(chip::ohci::FM_REMAINING) == 0x2EDF - 10);              // 657 ticks = 11011.2 bit times
    auto next_frame = [&]() {                                 // tick to the next frame boundary
        const uint32_t fn = r(chip::ohci::FM_NUMBER);
        for (int i = 0; i < 2000 && r(chip::ohci::FM_NUMBER) == fn; ++i) h.tick();
    };

    // Periodic list from FrameRemaining = PeriodicStart (90%: 0x2A3F),
    // control and bulk at the frame boundary.  An interrupt TD to a device
    // that is not there retires (DeviceNotResponding) when the periodic
    // lists run, in the first tick that takes FrameRemaining to
    // PeriodicStart, after three attempts; as an error it writes the done
    // queue back at the end of that frame.
    const uint32_t ed = 0x31000, td = 0x32000;
    for (int i = 0; i < 32; ++i) wr32(hcca + 4 * i, ed);
    make_td(td, 2, -1, 0x33000, 8, td + 0x10);
    wr32(ed, 5 | (1u << 7) | (2u << 11) | (8u << 16));       // FA 5, EP 1, IN
    wr32(ed + 4, td + 0x10);
    wr32(ed + 8, td);
    wr32(ed + 12, 0);
    w(chip::ohci::PERIODIC_START, 0x2A3F);
    next_frame();
    w(chip::ohci::CONTROL, chip::ohci::CTRL_HCFS_OPER | chip::ohci::CTRL_PLE);  // from this frame on
    uint32_t prev_fr = r(chip::ohci::FM_REMAINING) & 0x3FFF;
    CHECK((rd32(ed + 8) & ~0xFu) == td && prev_fr > 0x2A3F);
    // No device answers: a timeout, retried in the next frames (error
    // count 1, 2), retired at the third attempt (4.3.1.3.3).
    for (uint32_t attempt = 1; attempt <= 3; ++attempt) {
        const uint32_t fnow = r(chip::ohci::FM_NUMBER);
        const uint32_t ec0 = (rd32(td) >> 26) & 3;
        for (int i = 0; i < 716 && ((rd32(td) >> 26) & 3) == ec0 && (rd32(ed + 8) & ~0xFu) == td; ++i) {
            prev_fr = r(chip::ohci::FM_REMAINING) & 0x3FFF;
            h.tick();
        }
        const uint32_t fr = r(chip::ohci::FM_REMAINING) & 0x3FFF;
        CHECK(prev_fr > 0x2A3F && fr <= 0x2A3F && r(chip::ohci::FM_NUMBER) == fnow);   // at PeriodicStart
        CHECK((rd32(td) >> 28) == chip::ohci::CC_DEVICENOTRESPONDING);
        if (attempt < 3) {
            CHECK((rd32(ed + 8) & ~0xFu) == td && ((rd32(td) >> 26) & 3) == attempt);
            next_frame();
            prev_fr = r(chip::ohci::FM_REMAINING) & 0x3FFF;
        }
    }
    CHECK((rd32(ed + 8) & ~0xFu) == td + 0x10 && (rd32(ed + 8) & 1));   // retired, the ED halted
    const uint32_t fn1 = r(chip::ohci::FM_NUMBER);
    bool early = false;
    for (int i = 0; i < 716 && r(chip::ohci::FM_NUMBER) == fn1; ++i) { early |= rd32(hcca + 0x84) != 0; h.tick(); }
    CHECK(!early);                                            // not before the frame ends
    CHECK((rd32(hcca + 0x84) & ~0xFu) == td);                 // the error cleared the counter
    CHECK(r(chip::ohci::INTERRUPT_STATUS) & chip::ohci::INTR_WDH);
    wr32(ed + 8, 0); wr32(ed + 4, 0);
    w(chip::ohci::CONTROL, chip::ohci::CTRL_HCFS_OPER);
    wr32(hcca + 0x84, 0);
    w(chip::ohci::INTERRUPT_STATUS, chip::ohci::INTR_WDH);

    // DelayInterrupt: a TD retired without error with DI 2 is written back
    // at the third frame boundary after it (the counter 2, 1, 0 at the end
    // of the frames, written back after the frame where it is 0); DI 7
    // (no interrupt wanted) leaves the counter, and nothing is written
    // back.  A hub at address 0 on root port 1 ACKs a SETUP.
    XboxPadInput none;
    XboxController ctl(&none);
    h.attach(0, &ctl.hub);
    w(chip::ohci::RH_PORT_STATUS0, 0x10);                           // reset: enabled
    const uint8_t getstatus[8] = {0x80, device::usb::GET_STATUS, 0, 0, 0, 0, 2, 0};
    const uint32_t ced = 0x34000, ctd = 0x35000, cbuf = 0x36000;
    auto queue_setup = [&](uint32_t di) {
        memcpy(ram.data() + cbuf, getstatus, 8);
        make_td(ctd, 0, 0, cbuf, 8, ctd + 0x10);
        wr32(ctd, (rd32(ctd) & ~(7u << 21)) | (di << 21));
        wr32(ced, 0 | (64u << 16));
        wr32(ced + 4, ctd + 0x10);
        wr32(ced + 8, ctd);
        wr32(ced + 12, 0);
        w(chip::ohci::CONTROL_HEAD_ED, ced);
        w(chip::ohci::CONTROL, chip::ohci::CTRL_HCFS_OPER | chip::ohci::CTRL_CLE);
        w(chip::ohci::COMMAND_STATUS, chip::ohci::CMD_CLF);
    };
    queue_setup(2);
    for (int i = 0; i < 716 && (rd32(ced + 8) & ~0xFu) == ctd; ++i) h.tick();   // the next control service
    CHECK((rd32(ced + 8) & ~0xFu) == ctd + 0x10 && (rd32(ctd) >> 28) == 0);
    next_frame();  CHECK(rd32(hcca + 0x84) == 0);             // counter 2 -> 1
    next_frame();  CHECK(rd32(hcca + 0x84) == 0);             // 1 -> 0
    next_frame();  CHECK((rd32(hcca + 0x84) & ~0xFu) == ctd); // 0: written back
    wr32(hcca + 0x84, 0);
    w(chip::ohci::INTERRUPT_STATUS, chip::ohci::INTR_WDH);
    queue_setup(7);
    for (int i = 0; i < 716 && (rd32(ced + 8) & ~0xFu) == ctd; ++i) h.tick();
    for (int i = 0; i < 4; ++i) next_frame();
    CHECK((rd32(ced + 8) & ~0xFu) == ctd + 0x10);             // retired
    CHECK(rd32(hcca + 0x84) == 0 && !(r(chip::ohci::INTERRUPT_STATUS) & chip::ohci::INTR_WDH));
    CHECK(r(chip::ohci::DONE_HEAD) == ctd);                         // still on the controller's queue
}

// A full-speed device with a bulk sink (OUT, endpoint 2) and source (IN,
// endpoint 1) that always ACK: for bus time.
struct SinkDevice : UsbDevice {
    uint32_t out_bytes = 0, in_packets = 0;
    int descriptor(uint8_t, uint8_t, uint8_t*, int) override { return 0; }
    UsbStatus data_out(uint8_t, const uint8_t*, int len) override { out_bytes += uint32_t(len); return UsbStatus::ack; }
    UsbStatus data_in(uint8_t, uint8_t* buf, int max, int& len) override {
        memset(buf, 0, size_t(max)); len = max; ++in_packets; return UsbStatus::ack;
    }
};

// Bus time (USB 1.1 chapters 7-8, OHCI 6.3.2 / 6.4.4): packet bit times
// with bit stuffing, bulk throughput bounded by the frame, and a periodic
// list that cannot finish as a scheduling overrun.
static void bus_time() {
    printf("bus time\n");
    // A SETUP token to address 0, endpoint 0 (2D 00 10): SYNC 8 + 24 + EOP 3.
    CHECK(OhciState::token_bits(OhciState::PID_SETUP, 0, 0) == 35);
    CHECK(OhciState::handshake_bits(OhciState::PID_ACK) == 19);
    uint8_t zeros[8] = {}, ones[8];
    memset(ones, 0xFF, 8);
    const uint32_t dz = OhciState::data_bits(OhciState::PID_DATA0, zeros, 8);
    const uint32_t d1 = OhciState::data_bits(OhciState::PID_DATA0, ones, 8);
    CHECK(dz >= 8 + 11 * 8 + 3 && d1 >= dz + 10);             // 64 ones: at least 10 stuffed bits
    CHECK(OhciState::host_packet(35, true) == 16 + 4 + 35 * 8);   // low speed: PRE, hub setup, 8x

    OhciState h;
    h.init(4);
    h.mem = {ram.data(), (uint32_t)ram.size()};
    auto w = [&](uint32_t off, uint32_t v) { OhciState::mmio_write(USB0_PA + off, v, 4, &h); };
    auto r = [&](uint32_t off) { return OhciState::mmio_read(USB0_PA + off, 4, &h); };
    SinkDevice sink;
    h.attach(0, &sink);
    w(chip::ohci::RH_PORT_STATUS0, 0x10);
    const uint32_t hcca = 0x40000;
    memset(ram.data() + hcca, 0, 256);
    w(chip::ohci::HCCA, hcca);
    w(chip::ohci::FM_INTERVAL, (0x2778u << 16) | 0x2EDF);           // FSMPS 10104 bits
    w(chip::ohci::PERIODIC_START, 0x2A2F);
    w(chip::ohci::CONTROL, chip::ohci::CTRL_HCFS_OPER | chip::ohci::CTRL_BLE);
    auto next_frame = [&]() {
        const uint32_t fn = r(chip::ohci::FM_NUMBER);
        for (int i = 0; i < 2000 && r(chip::ohci::FM_NUMBER) == fn; ++i) h.tick();
    };
    next_frame();

    // Bulk OUT of 8 KB (a TD's two pages) in 64-byte packets: about 18 a frame
    // (each ~607 bit times; up to where FSLargestDataPacket stops them).
    const uint32_t ed = 0x41000, td = 0x42000, buf = 0x50000;
    memset(ram.data() + buf, 0, 0x2000);
    wr32(td, (0u << 21) | (1u << 19) | (0xFu << 28) | (2u << 24));   // DI 0, OUT, DATA0
    wr32(td + 4, buf);
    wr32(td + 8, td + 0x10);
    wr32(td + 12, buf + 0x2000 - 1);
    wr32(ed, 0 | (2u << 7) | (1u << 11) | (64u << 16));       // FA 0, EP 2, OUT, MPS 64
    wr32(ed + 4, td + 0x10);
    wr32(ed + 8, td);
    wr32(ed + 12, 0);
    w(chip::ohci::BULK_HEAD_ED, ed);
    w(chip::ohci::COMMAND_STATUS, chip::ohci::CMD_BLF);
    next_frame();
    const uint32_t per_frame = sink.out_bytes / 64;
    printf("  bulk OUT: %u packets in a frame\n", per_frame);
    CHECK(per_frame >= 16 && per_frame <= 19);
    int frames = 1;
    while (sink.out_bytes < 0x2000 && frames < 100) { next_frame(); ++frames; }
    printf("  bulk OUT: 8 KB in %d frames\n", frames);
    CHECK(sink.out_bytes == 0x2000 && frames >= 6 && frames <= 8);     // 128 packets at ~18.5 a frame
    next_frame();
    CHECK((rd32(hcca + 0x84) & ~0xFu) == td && (rd32(td) >> 28) == 0 && rd32(td + 4) == 0);
    w(chip::ohci::CONTROL, chip::ohci::CTRL_HCFS_OPER);

    // Periodic list from PeriodicStart at 300 bit times before the end of
    // the frame: of 8 interrupt IN EDs of 64 bytes only the ones that fit
    // run; the frame's list is a scheduling overrun, reported (SO, count)
    // at the next frame start.
    wr32(hcca + 0x84, 0);
    w(chip::ohci::INTERRUPT_STATUS, 0xFFFFFFFFu);
    const uint32_t ied = 0x43000, itd = 0x44000, ibuf = 0x60000;
    for (int i = 0; i < 8; ++i) {
        const uint32_t e = ied + 0x10 * i, t = itd + 0x20 * i;
        wr32(t, (7u << 21) | (2u << 19) | (0xFu << 28));
        wr32(t + 4, ibuf + 64 * i); wr32(t + 8, t + 0x10); wr32(t + 12, ibuf + 64 * i + 63);
        wr32(e, 0 | (1u << 7) | (2u << 11) | (64u << 16));
        wr32(e + 4, t + 0x10); wr32(e + 8, t); wr32(e + 12, i < 7 ? e + 0x10 : 0);
    }
    for (int i = 0; i < 32; ++i) wr32(hcca + 4 * i, ied);
    w(chip::ohci::PERIODIC_START, 1100);                            // the periodic section from 10899 bit times
    w(chip::ohci::CONTROL, chip::ohci::CTRL_HCFS_OPER | chip::ohci::CTRL_PLE);
    const uint32_t before = sink.in_packets;
    next_frame();
    next_frame();
    const uint32_t ran = sink.in_packets - before;
    printf("  periodic: %u of 8 EDs in 2 frames\n", ran);
    CHECK(ran < 8);
    CHECK((r(chip::ohci::INTERRUPT_STATUS) & chip::ohci::INTR_SO) && ((r(chip::ohci::COMMAND_STATUS) >> 16) & 3) != 0);
    w(chip::ohci::CONTROL, chip::ohci::CTRL_HCFS_OPER);
}

// A hub behind a hub (the 1.0 board: its internal TUSB2046 hub on root port
// 1, the controller's own hub on the TUSB2046's port 3, the pad behind
// that): each tier enumerates at address 0 once the port above it is reset.
static void two_tiers() {
    XboxPadInput pad;
    pad.connected = true;
    XboxController ctrl(&pad);
    device::usb::Tusb2046Hub board_hub;
    board_hub.attach(2, &ctrl.hub);                            // controller port 1 = hub port 3
    hc.attach(0, &board_hub);
    set_reg(chip::ohci::RH_PORT_STATUS0, 0x10);                // SetPortReset
    CHECK(reg(chip::ohci::RH_PORT_STATUS0) & chip::ohci::PS_PES);
    set_reg(chip::ohci::HCCA, HCCA);
    set_reg(chip::ohci::CONTROL, chip::ohci::CTRL_HCFS_OPER | chip::ohci::CTRL_CLE);
    uint32_t got = 0;
    // Configure the hub at address 0 as `addr`; check its IDs and ports.
    auto hub = [&](uint8_t addr, uint8_t vid_lo, uint8_t pid_lo, uint8_t ports) {
        CHECK(get_descriptor(0, device::usb::DT_DEVICE, 18, &got) == 0);
        CHECK(got == 18 && ram[BUF + 8 + 4] == 0x09 && ram[BUF + 8 + 8] == vid_lo && ram[BUF + 8 + 10] == pid_lo);
        const uint8_t a[8] = {0x00, device::usb::SET_ADDRESS, addr, 0, 0, 0, 0, 0};
        CHECK(control(0, a) == 0);
        const uint8_t c[8] = {0x00, device::usb::SET_CONFIGURATION, 1, 0, 0, 0, 0, 0};
        CHECK(control(addr, c) == 0);
        const uint8_t d[8] = {0xA0, device::usb::GET_DESCRIPTOR, 0, device::usb::DT_HUB, 0, 0, 8, 0};
        CHECK(control(addr, d, &got) == 0 && ram[BUF + 8 + 2] == ports);
    };
    // Power and reset port `port` of the hub at `addr`: enabled.
    auto port_on = [&](uint8_t addr, uint8_t port) {
        const uint8_t pw[8] = {0x23, device::usb::SET_FEATURE, device::usb::Hub::F_PORT_POWER, 0, port, 0, 0, 0};
        CHECK(control(addr, pw) == 0);
        const uint8_t rs[8] = {0x23, device::usb::SET_FEATURE, device::usb::Hub::F_PORT_RESET, 0, port, 0, 0, 0};
        CHECK(control(addr, rs) == 0);
        const uint8_t st[8] = {0xA3, device::usb::GET_STATUS, 0, 0, port, 0, 4, 0};
        CHECK(control(addr, st, &got) == 0 && (ram[BUF + 8] & device::usb::Hub::PS_ENABLE));
    };
    hub(3, 0x51, 0x46, 4);                                     // 0451:2046, 4 ports
    port_on(3, 3);
    hub(4, 0x5E, 0x88, 3);                                     // 045E:0288, 3 ports
    port_on(4, 1);
    CHECK(get_descriptor(0, device::usb::DT_DEVICE, 18, &got) == 0);
    CHECK(ram[BUF + 8 + 8] == 0x5E && ram[BUF + 8 + 10] == 0x02);   // the pad, 045E:0202
    const uint8_t a[8] = {0x00, device::usb::SET_ADDRESS, 5, 0, 0, 0, 0, 0};
    CHECK(control(0, a) == 0);
    pad.buttons = XPAD_START;
    const uint8_t r[8] = {0xA1, 0x01, 0x00, 0x01, 0, 0, 20, 0};   // HID GET_REPORT (input)
    CHECK(control(5, r, &got) == 0 && got == 20 && ram[BUF + 8 + 2] == 0x10);
    hc.attach(0, nullptr);
}

int main() {
    hc.init(4);
    hc.mem = {ram.data(), (uint32_t)ram.size()};
    hc.irq = {[](void*, unsigned, bool level) { irq_level = level; }};

    XboxPadInput pad;
    pad.connected = true;
    XboxController ctrl(&pad);

    // ---- Root hub: 4 ports, always powered; a connect raises RHSC ----
    CHECK((reg(chip::ohci::RH_DESCRIPTOR_A) & 0xFF) == 4);
    hc.attach(2, &ctrl.hub);                                  // controller port 1 = root port 3
    CHECK((reg(chip::ohci::RH_PORT_STATUS0 + 8) & (chip::ohci::PS_CCS | chip::ohci::PS_CSC | chip::ohci::PS_PPS)) ==
          (chip::ohci::PS_CCS | chip::ohci::PS_CSC | chip::ohci::PS_PPS));
    CHECK(reg(chip::ohci::INTERRUPT_STATUS) & chip::ohci::INTR_RHSC);
    CHECK(irq_level == 0);                                    // not enabled yet
    set_reg(chip::ohci::INTERRUPT_ENABLE, chip::ohci::INTR_MIE | chip::ohci::INTR_RHSC | chip::ohci::INTR_WDH);
    CHECK(irq_level == 1);
    set_reg(chip::ohci::RH_PORT_STATUS0 + 8, chip::ohci::PS_CSC);         // acknowledge
    set_reg(chip::ohci::INTERRUPT_STATUS, chip::ohci::INTR_RHSC);
    CHECK(irq_level == 0);
    set_reg(chip::ohci::RH_PORT_STATUS0 + 8, 0x10);                 // SetPortReset
    CHECK((reg(chip::ohci::RH_PORT_STATUS0 + 8) & (chip::ohci::PS_PES | chip::ohci::PS_PRS | chip::ohci::PS_PRSC)) ==
          (chip::ohci::PS_PES | chip::ohci::PS_PRSC));
    set_reg(chip::ohci::RH_PORT_STATUS0 + 8, chip::ohci::PS_PRSC);
    set_reg(chip::ohci::INTERRUPT_STATUS, chip::ohci::INTR_RHSC);

    // ---- Frames: 1 ms each, only while operational; FrameNumber in the HCCA ----
    set_reg(chip::ohci::HCCA, HCCA);
    run_frames(3);
    CHECK(reg(chip::ohci::FM_NUMBER) == 0);
    set_reg(chip::ohci::PERIODIC_START, 0x2A2F);                    // 90% of the frame, as drivers set it
    set_reg(chip::ohci::CONTROL, chip::ohci::CTRL_HCFS_OPER | chip::ohci::CTRL_CLE | chip::ohci::CTRL_PLE);
    run_frames(3);
    CHECK(reg(chip::ohci::FM_NUMBER) == 4);                         // +1 on entering USBOPERATIONAL
    CHECK((rd32(HCCA + 0x80) & 0xFFFF) == 4);
    for (uint32_t i = 0; i < OhciState::FRAME_TICKS / 2; ++i) hc.tick();
    const uint32_t rem = reg(chip::ohci::FM_REMAINING) & 0x3FFF;
    CHECK(rem > 0x2EDF / 2 - 50 && rem < 0x2EDF / 2 + 50);

    // ---- The hub, at address 0 ----
    uint32_t got = 0;
    CHECK(get_descriptor(0, device::usb::DT_DEVICE, 8, &got) == 0);
    CHECK(got == 8 && ram[BUF + 8] == 18 && ram[BUF + 9] == device::usb::DT_DEVICE && ram[BUF + 12] == 0x09);   // hub class
    {
        const uint8_t s[8] = {0x00, device::usb::SET_ADDRESS, 1, 0, 0, 0, 0, 0};
        CHECK(control(0, s) == 0);
    }
    CHECK(get_descriptor(0, device::usb::DT_DEVICE, 8, &got) == chip::ohci::CC_DEVICENOTRESPONDING);   // moved to address 1
    CHECK((rd32(ED + 8) & 1) == 1);                            // halted on the error
    CHECK(get_descriptor(1, device::usb::DT_CONFIG, 0x30, &got) == 0);
    CHECK(got == 25 && ram[BUF + 8 + 9 + 5] == 0x09);          // short packet: 25 bytes, hub interface
    {
        const uint8_t s[8] = {0x00, device::usb::SET_CONFIGURATION, 1, 0, 0, 0, 0, 0};
        CHECK(control(1, s) == 0);
    }
    {
        const uint8_t s[8] = {0xA0, device::usb::GET_DESCRIPTOR, 0, device::usb::DT_HUB, 0, 0, 8, 0};
        CHECK(control(1, s, &got) == 0);
        CHECK(ram[BUF + 8 + 1] == device::usb::DT_HUB && ram[BUF + 8 + 2] == 3);   // 3 ports
    }

    // Hub status-change endpoint on the periodic list: NAK while nothing
    // changed (the TD stays queued), then the port 1 change bit.
    for (int i = 0; i < 32; ++i) wr32(HCCA + 4 * i, INT_ED);
    make_td(INT_TD, 2, -1, INT_BUF, 1, INT_TD + 0x10);
    wr32(INT_ED, 1 | (1u << 7) | (2u << 11) | (8u << 16));    // FA 1, EP 1, IN, MPS 8
    wr32(INT_ED + 4, INT_TD + 0x10);
    wr32(INT_ED + 8, INT_TD);
    wr32(INT_ED + 12, 0);
    run_frames(2);
    CHECK((rd32(INT_ED + 8) & ~0xFu) == INT_TD);              // NAKed: still queued
    CHECK((rd32(HCCA + 0x84) & ~0xFu) == 0);
    for (uint16_t port = 1; port <= 3; ++port) {               // ports powered: port 1 connects
        const uint8_t s[8] = {0x23, device::usb::SET_FEATURE, device::usb::Hub::F_PORT_POWER, 0, (uint8_t)port, 0, 0, 0};
        CHECK(control(1, s) == 0);
    }
    // (retired in the frame after port 1 powered; that control transfer took the done queue)
    CHECK((rd32(INT_ED + 8) & ~0xFu) == INT_TD + 0x10);
    CHECK((rd32(INT_TD) >> 28) == 0 && ram[INT_BUF] == 0x02);  // bit 1 = port 1
    wr32(INT_ED + 8, 0); wr32(INT_ED + 4, 0);                  // (off the schedule)
    {
        const uint8_t s[8] = {0xA3, device::usb::GET_STATUS, 0, 0, 1, 0, 4, 0};
        CHECK(control(1, s, &got) == 0);
        const uint16_t st = ram[BUF + 8] | (ram[BUF + 9] << 8), ch = ram[BUF + 10] | (ram[BUF + 11] << 8);
        CHECK(st == (device::usb::Hub::PS_CONNECTION | device::usb::Hub::PS_POWER) && ch == device::usb::Hub::PC_CONNECTION);
    }
    {
        const uint8_t s1[8] = {0x23, device::usb::CLEAR_FEATURE, device::usb::Hub::F_C_PORT_CONNECTION, 0, 1, 0, 0, 0};
        CHECK(control(1, s1) == 0);
        const uint8_t s2[8] = {0x23, device::usb::SET_FEATURE, device::usb::Hub::F_PORT_RESET, 0, 1, 0, 0, 0};
        CHECK(control(1, s2) == 0);
        const uint8_t s3[8] = {0xA3, device::usb::GET_STATUS, 0, 0, 1, 0, 4, 0};
        CHECK(control(1, s3, &got) == 0);
        const uint16_t st = ram[BUF + 8] | (ram[BUF + 9] << 8), ch = ram[BUF + 10] | (ram[BUF + 11] << 8);
        CHECK((st & device::usb::Hub::PS_ENABLE) && ch == device::usb::Hub::PC_RESET);
    }

    // ---- The XID gamepad behind the hub, at address 0 ----
    CHECK(get_descriptor(0, device::usb::DT_DEVICE, 18, &got) == 0);
    CHECK(got == 18 && ram[BUF + 8 + 8] == 0x5E && ram[BUF + 8 + 9] == 0x04 &&
          ram[BUF + 8 + 10] == 0x02 && ram[BUF + 8 + 11] == 0x02 && ram[BUF + 8 + 7] == 0x40);
    {
        const uint8_t s[8] = {0x00, device::usb::SET_ADDRESS, 2, 0, 0, 0, 0, 0};
        CHECK(control(0, s) == 0);
    }
    CHECK(get_descriptor(2, device::usb::DT_CONFIG, 0x50, &got) == 0);
    CHECK(got == 32 && ram[BUF + 8 + 9 + 5] == 0x58 && ram[BUF + 8 + 9 + 6] == 0x42);   // XID interface
    {
        const uint8_t s[8] = {0x00, device::usb::SET_CONFIGURATION, 1, 0, 0, 0, 0, 0};
        CHECK(control(2, s) == 0);
    }
    {
        const uint8_t s[8] = {0xC1, device::usb::GET_DESCRIPTOR, 0x00, 0x42, 0, 0, 0x10, 0};   // XID descriptor
        CHECK(control(2, s, &got) == 0);
        const uint8_t want[8] = {0x10, 0x42, 0x00, 0x01, 0x01, 0x01, 20, 6};
        CHECK(got == 16 && memcmp(ram.data() + BUF + 8, want, 8) == 0);
    }
    {
        const uint8_t s[8] = {0xC1, 0x01, 0x00, 0x02, 0, 0, 6, 0};   // output capabilities
        CHECK(control(2, s, &got) == 0);
        CHECK(got == 6 && ram[BUF + 8 + 1] == 6 && ram[BUF + 8 + 2] == 0xFF);
    }
    {
        const uint8_t s[8] = {0xC1, 0x07, 0x00, 0x00, 0, 0, 1, 0};   // unknown vendor request
        CHECK(control(2, s) == chip::ohci::CC_STALL);
        CHECK((rd32(ED + 8) & 1) == 1);
    }

    // Neutral pad: an all-zero report but for its header.
    {
        const uint8_t s[8] = {0xA1, 0x01, 0x00, 0x01, 0, 0, 20, 0};  // HID GET_REPORT (input)
        CHECK(control(2, s, &got) == 0);
        uint8_t want[20] = {0, 20};
        CHECK(got == 20 && memcmp(ram.data() + BUF + 8, want, 20) == 0);
    }

    // Interrupt IN on endpoint 1: the frontend's state, little-endian.
    pad.buttons = XPAD_START | XPAD_DPAD_LEFT;
    pad.analog[0] = 0xFF;                                     // A fully pressed
    pad.analog[7] = 0x80;                                     // right trigger half way
    pad.thumb[0] = -32768;
    pad.thumb[3] = 0x1234;
    make_td(INT_TD, 2, -1, INT_BUF, 32, INT_TD + 0x10);
    wr32(INT_ED, 2 | (1u << 7) | (2u << 11) | (32u << 16));   // FA 2, EP 1, IN, MPS 32
    wr32(INT_ED + 4, INT_TD + 0x10);
    wr32(INT_ED + 8, INT_TD);
    run_frames(2);                                            // run at PeriodicStart, written back at the frame's end
    CHECK(take_done() == INT_TD);
    CHECK((rd32(INT_TD) >> 28) == 0);                         // short packet, bufferRounding set
    CHECK(rd32(INT_TD + 4) == INT_BUF + 20);                  // CBP: 20 of 32 bytes
    const uint8_t want[20] = {0, 20, 0x14, 0x00, 0xFF, 0, 0, 0, 0, 0, 0, 0x80,
                              0x00, 0x80, 0, 0, 0, 0, 0x34, 0x12};
    CHECK(memcmp(ram.data() + INT_BUF, want, 20) == 0);
    CHECK((rd32(INT_ED + 8) & 2) == 2);                        // toggle carry now DATA1

    // Rumble: interrupt OUT on endpoint 2.
    const uint8_t rumble[6] = {0, 6, 0x00, 0x40, 0xFF, 0xFF};
    memcpy(ram.data() + INT_BUF, rumble, 6);
    make_td(INT_TD, 1, -1, INT_BUF, 6, INT_TD + 0x10);
    wr32(INT_ED, 2 | (2u << 7) | (1u << 11) | (32u << 16));   // FA 2, EP 2, OUT
    wr32(INT_ED + 8, INT_TD);
    run_frames(2);
    CHECK(take_done() == INT_TD);
    CHECK(pad.rumble_left == 0x4000 && pad.rumble_right == 0xFFFF);
    wr32(INT_ED + 8, 0); wr32(INT_ED + 4, 0);

    // A controller reset leaves the root hub (and the attached hub) alone.
    set_reg(chip::ohci::COMMAND_STATUS, chip::ohci::CMD_HCR);
    CHECK((reg(chip::ohci::CONTROL) & chip::ohci::CTRL_HCFS_MASK) == chip::ohci::CTRL_HCFS_SUSPEND);
    CHECK(reg(chip::ohci::RH_PORT_STATUS0 + 8) & chip::ohci::PS_PES);

    // Unplugged: a connect status change and no device.
    hc.attach(2, nullptr);
    CHECK((reg(chip::ohci::RH_PORT_STATUS0 + 8) & (chip::ohci::PS_CCS | chip::ohci::PS_PES | chip::ohci::PS_CSC)) == chip::ohci::PS_CSC);

    two_tiers();
    frame_timing();
    bus_time();

    printf("test_usb_xid: %s\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
