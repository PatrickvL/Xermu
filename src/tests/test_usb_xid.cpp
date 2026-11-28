// test_usb_xid.cpp — the OHCI controller with an Xbox controller plugged in
// (src/xbox/usb.hpp), driven the way XAPI's USB stack drives it: endpoint
// and transfer descriptors in guest RAM, one frame per 716 device ticks,
// the done queue written back to the HCCA.  Enumerates the controller's hub
// and the XID gamepad behind it, then reads input reports and sends a
// rumble report.
#include "xbox/usb.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

using namespace xbox;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

static std::vector<uint8_t> ram(0x100000);
static OhciState hc;
static int irq_level = 0;

static constexpr uint32_t USB0_PA = 0xFED00000;

static uint32_t rd32(uint32_t a) { uint32_t v; memcpy(&v, ram.data() + a, 4); return v; }
static void wr32(uint32_t a, uint32_t v) { memcpy(ram.data() + a, &v, 4); }
static uint32_t reg(uint32_t off) { return ohci_read(USB0_PA + off, 4, &hc); }
static void set_reg(uint32_t off, uint32_t v) { ohci_write(USB0_PA + off, v, 4, &hc); }

static constexpr uint32_t HCCA = 0x10000, ED = 0x11000, TD0 = 0x12000, BUF = 0x20000;
static constexpr uint32_t INT_ED = 0x11100, INT_TD = 0x13000, INT_BUF = 0x21000;

static void run_frames(int n) { for (int i = 0; i < n * (int)OHCI_FRAME_TICKS; ++i) hc.tick(); }

// Take the done queue as the driver's DPC would: returns its head TD.
static uint32_t take_done() {
    const uint32_t head = rd32(HCCA + 0x84) & ~0xFu;
    wr32(HCCA + 0x84, 0);
    set_reg(ohci::INTERRUPT_STATUS, ohci::INTR_WDH);
    return head;
}

// A general TD: direction pid (0 SETUP, 1 OUT, 2 IN), toggle (-1: from the
// ED), buffer [buf, buf+len), next TD.
static void make_td(uint32_t td, uint32_t pid, int toggle, uint32_t buf, uint32_t len, uint32_t next) {
    uint32_t w0 = (1u << 18) | (pid << 19) | (7u << 21) | (0xFu << 28);   // R, DP, no DI delay, CC not accessed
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
    set_reg(ohci::CONTROL_HEAD_ED, ED);
    set_reg(ohci::COMMAND_STATUS, ohci::CMD_CLF);
    run_frames(1);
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
    const uint8_t s[8] = {0x80, usb::GET_DESCRIPTOR, 0, type, 0, 0, (uint8_t)len, (uint8_t)(len >> 8)};
    return control(addr, s, got);
}

int main() {
    hc.init(4);
    hc.ram = ram.data();
    hc.ram_size = (uint32_t)ram.size();
    hc.irq_callback = [](void*, bool level) { irq_level = level; };

    XboxPadInput pad;
    pad.connected = true;
    XboxController ctrl(&pad);

    // ---- Root hub: 4 ports, always powered; a connect raises RHSC ----
    CHECK((reg(ohci::RH_DESCRIPTOR_A) & 0xFF) == 4);
    hc.attach(2, &ctrl.hub);                                  // controller port 1 = root port 3
    CHECK((reg(ohci::RH_PORT_STATUS0 + 8) & (ohci::PS_CCS | ohci::PS_CSC | ohci::PS_PPS)) ==
          (ohci::PS_CCS | ohci::PS_CSC | ohci::PS_PPS));
    CHECK(reg(ohci::INTERRUPT_STATUS) & ohci::INTR_RHSC);
    CHECK(irq_level == 0);                                    // not enabled yet
    set_reg(ohci::INTERRUPT_ENABLE, ohci::INTR_MIE | ohci::INTR_RHSC | ohci::INTR_WDH);
    CHECK(irq_level == 1);
    set_reg(ohci::RH_PORT_STATUS0 + 8, ohci::PS_CSC);         // acknowledge
    set_reg(ohci::INTERRUPT_STATUS, ohci::INTR_RHSC);
    CHECK(irq_level == 0);
    set_reg(ohci::RH_PORT_STATUS0 + 8, 0x10);                 // SetPortReset
    CHECK((reg(ohci::RH_PORT_STATUS0 + 8) & (ohci::PS_PES | ohci::PS_PRS | ohci::PS_PRSC)) ==
          (ohci::PS_PES | ohci::PS_PRSC));
    set_reg(ohci::RH_PORT_STATUS0 + 8, ohci::PS_PRSC);
    set_reg(ohci::INTERRUPT_STATUS, ohci::INTR_RHSC);

    // ---- Frames: 1 ms each, only while operational; FrameNumber in the HCCA ----
    set_reg(ohci::HCCA, HCCA);
    run_frames(3);
    CHECK(reg(ohci::FM_NUMBER) == 0);
    set_reg(ohci::CONTROL, ohci::CTRL_HCFS_OPER | ohci::CTRL_CLE | ohci::CTRL_PLE);
    run_frames(3);
    CHECK(reg(ohci::FM_NUMBER) == 3);
    CHECK((rd32(HCCA + 0x80) & 0xFFFF) == 3);
    for (uint32_t i = 0; i < OHCI_FRAME_TICKS / 2; ++i) hc.tick();
    const uint32_t rem = reg(ohci::FM_REMAINING) & 0x3FFF;
    CHECK(rem > 0x2EDF / 2 - 50 && rem < 0x2EDF / 2 + 50);

    // ---- The hub, at address 0 ----
    uint32_t got = 0;
    CHECK(get_descriptor(0, usb::DT_DEVICE, 8, &got) == 0);
    CHECK(got == 8 && ram[BUF + 8] == 18 && ram[BUF + 9] == usb::DT_DEVICE && ram[BUF + 12] == 0x09);   // hub class
    {
        const uint8_t s[8] = {0x00, usb::SET_ADDRESS, 1, 0, 0, 0, 0, 0};
        CHECK(control(0, s) == 0);
    }
    CHECK(get_descriptor(0, usb::DT_DEVICE, 8, &got) == ohci::CC_DEVICENOTRESPONDING);   // moved to address 1
    CHECK((rd32(ED + 8) & 1) == 1);                            // halted on the error
    CHECK(get_descriptor(1, usb::DT_CONFIG, 0x30, &got) == 0);
    CHECK(got == 25 && ram[BUF + 8 + 9 + 5] == 0x09);          // short packet: 25 bytes, hub interface
    {
        const uint8_t s[8] = {0x00, usb::SET_CONFIGURATION, 1, 0, 0, 0, 0, 0};
        CHECK(control(1, s) == 0);
    }
    {
        const uint8_t s[8] = {0xA0, usb::GET_DESCRIPTOR, 0, usb::DT_HUB, 0, 0, 8, 0};
        CHECK(control(1, s, &got) == 0);
        CHECK(ram[BUF + 8 + 1] == usb::DT_HUB && ram[BUF + 8 + 2] == 3);   // 3 ports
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
        const uint8_t s[8] = {0x23, usb::SET_FEATURE, UsbHub::F_PORT_POWER, 0, (uint8_t)port, 0, 0, 0};
        CHECK(control(1, s) == 0);
    }
    // (retired in the frame after port 1 powered; that control transfer took the done queue)
    CHECK((rd32(INT_ED + 8) & ~0xFu) == INT_TD + 0x10);
    CHECK((rd32(INT_TD) >> 28) == 0 && ram[INT_BUF] == 0x02);  // bit 1 = port 1
    wr32(INT_ED + 8, 0); wr32(INT_ED + 4, 0);                  // (off the schedule)
    {
        const uint8_t s[8] = {0xA3, usb::GET_STATUS, 0, 0, 1, 0, 4, 0};
        CHECK(control(1, s, &got) == 0);
        const uint16_t st = ram[BUF + 8] | (ram[BUF + 9] << 8), ch = ram[BUF + 10] | (ram[BUF + 11] << 8);
        CHECK(st == (UsbHub::PS_CONNECTION | UsbHub::PS_POWER) && ch == UsbHub::PC_CONNECTION);
    }
    {
        const uint8_t s1[8] = {0x23, usb::CLEAR_FEATURE, UsbHub::F_C_PORT_CONNECTION, 0, 1, 0, 0, 0};
        CHECK(control(1, s1) == 0);
        const uint8_t s2[8] = {0x23, usb::SET_FEATURE, UsbHub::F_PORT_RESET, 0, 1, 0, 0, 0};
        CHECK(control(1, s2) == 0);
        const uint8_t s3[8] = {0xA3, usb::GET_STATUS, 0, 0, 1, 0, 4, 0};
        CHECK(control(1, s3, &got) == 0);
        const uint16_t st = ram[BUF + 8] | (ram[BUF + 9] << 8), ch = ram[BUF + 10] | (ram[BUF + 11] << 8);
        CHECK((st & UsbHub::PS_ENABLE) && ch == UsbHub::PC_RESET);
    }

    // ---- The XID gamepad behind the hub, at address 0 ----
    CHECK(get_descriptor(0, usb::DT_DEVICE, 18, &got) == 0);
    CHECK(got == 18 && ram[BUF + 8 + 8] == 0x5E && ram[BUF + 8 + 9] == 0x04 &&
          ram[BUF + 8 + 10] == 0x02 && ram[BUF + 8 + 11] == 0x02 && ram[BUF + 8 + 7] == 0x40);
    {
        const uint8_t s[8] = {0x00, usb::SET_ADDRESS, 2, 0, 0, 0, 0, 0};
        CHECK(control(0, s) == 0);
    }
    CHECK(get_descriptor(2, usb::DT_CONFIG, 0x50, &got) == 0);
    CHECK(got == 32 && ram[BUF + 8 + 9 + 5] == 0x58 && ram[BUF + 8 + 9 + 6] == 0x42);   // XID interface
    {
        const uint8_t s[8] = {0x00, usb::SET_CONFIGURATION, 1, 0, 0, 0, 0, 0};
        CHECK(control(2, s) == 0);
    }
    {
        const uint8_t s[8] = {0xC1, usb::GET_DESCRIPTOR, 0x00, 0x42, 0, 0, 0x10, 0};   // XID descriptor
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
        CHECK(control(2, s) == ohci::CC_STALL);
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
    run_frames(1);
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
    run_frames(1);
    CHECK(take_done() == INT_TD);
    CHECK(pad.rumble_left == 0x4000 && pad.rumble_right == 0xFFFF);
    wr32(INT_ED + 8, 0); wr32(INT_ED + 4, 0);

    // A controller reset leaves the root hub (and the attached hub) alone.
    set_reg(ohci::COMMAND_STATUS, ohci::CMD_HCR);
    CHECK((reg(ohci::CONTROL) & ohci::CTRL_HCFS_MASK) == ohci::CTRL_HCFS_SUSPEND);
    CHECK(reg(ohci::RH_PORT_STATUS0 + 8) & ohci::PS_PES);

    // Unplugged: a connect status change and no device.
    hc.attach(2, nullptr);
    CHECK((reg(ohci::RH_PORT_STATUS0 + 8) & (ohci::PS_CCS | ohci::PS_PES | ohci::PS_CSC)) == ohci::PS_CSC);

    printf("test_usb_xid: %s\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
