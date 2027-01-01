// test_nvnet.cpp — the MCPX Ethernet controller (src/systems/microsoft/xbox/nvnet.hpp), driven
// the way XNet's driver drives it: the PHY over MDIO, descriptor rings in
// guest RAM, the transmit kick and the receive ring refilled by the driver.
// A loopback backend stands in for the network.
#include "systems/microsoft/xbox/nvnet.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

using namespace systems::xbox;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

static std::vector<uint8_t> ram(0x100000);
static NvNetState nic;
static bool irq_level = false;

struct Loopback : NetBackend {
    std::vector<std::vector<uint8_t>> sent;
    void send(const uint8_t* f, size_t n) override { sent.emplace_back(f, f + n); }
};
static Loopback net;

static uint32_t reg(uint32_t off) { return nvnet_read(NVNET_BASE + off, 4, &nic); }
static void set_reg(uint32_t off, uint32_t v) { nvnet_write(NVNET_BASE + off, v, 4, &nic); }
static void wr16(uint32_t a, uint16_t v) { memcpy(ram.data() + a, &v, 2); }
static void wr32(uint32_t a, uint32_t v) { memcpy(ram.data() + a, &v, 4); }
static uint16_t rd16(uint32_t a) { uint16_t v; memcpy(&v, ram.data() + a, 2); return v; }

static uint16_t mdio_read(uint32_t r) {
    set_reg(nvnet::MDIO_ADDR, (nvnet::PHY_ADDRESS << 5) | r | nvnet::MDIO_INUSE);
    CHECK((reg(nvnet::MDIO_ADDR) & nvnet::MDIO_INUSE) == 0);
    return uint16_t(reg(nvnet::MDIO_DATA));
}
static void mdio_write(uint32_t r, uint16_t v) {
    set_reg(nvnet::MDIO_DATA, v);
    set_reg(nvnet::MDIO_ADDR, (nvnet::PHY_ADDRESS << 5) | r | nvnet::MDIO_WRITE | nvnet::MDIO_INUSE);
}
static void ticks(uint32_t n) { for (uint32_t i = 0; i < n; ++i) nic.tick(); }

static constexpr uint32_t TX_RING = 0x1000, RX_RING = 0x2000;
static constexpr uint32_t TX_BUF = 0x10000, RX_BUF = 0x20000, RX_BUF_SIZE = 0x600;
static const uint8_t MAC[6] = {0x00, 0x50, 0xF2, 0x12, 0x34, 0x56};

static void tx_desc(uint32_t i, uint32_t buf, uint32_t len, uint16_t flags) {
    wr32(TX_RING + i * 8, buf);
    wr16(TX_RING + i * 8 + 4, uint16_t(len - 1));
    wr16(TX_RING + i * 8 + 6, flags);
}
static void rx_desc(uint32_t i) {
    wr32(RX_RING + i * 8, RX_BUF + i * RX_BUF_SIZE);
    wr16(RX_RING + i * 8 + 4, uint16_t(RX_BUF_SIZE - 1));
    wr16(RX_RING + i * 8 + 6, nvnet::RX_AVAIL);
}

static std::vector<uint8_t> frame(const uint8_t dst[6], size_t len, uint8_t fill) {
    std::vector<uint8_t> f(len, fill);
    memcpy(f.data(), dst, 6);
    memcpy(f.data() + 6, "\x02\x00\x00\x00\x00\x01", 6);
    f[12] = 0x08; f[13] = 0x00;
    return f;
}

static void test_phy_and_link() {
    printf("PHY and link\n");
    CHECK(!nic.link_up());
    CHECK(nic.link_state_flags() == 0);
    CHECK((mdio_read(nvnet::MII_BMSR) & nvnet::BMSR_LINK) == 0);
    CHECK(mdio_read(nvnet::MII_BMCR) & nvnet::BMCR_AUTOEN);
    set_reg(nvnet::MDIO_ADDR, (2u << 5) | nvnet::MII_BMSR);   // no PHY at address 2
    CHECK(reg(nvnet::MDIO_DATA) == 0xFFFFFFFFu);

    // A cable: the link comes up after autonegotiation, with a MII event.
    set_reg(nvnet::IRQ_MASK, nvnet::IRQ_MII | nvnet::IRQ_RX | nvnet::IRQ_TX);
    nic.attach_backend(&net);
    ticks(NvNetState::AUTONEG_TICKS - 1);
    CHECK(!nic.link_up());
    ticks(1);
    CHECK(nic.link_up());
    CHECK(irq_level);
    CHECK(reg(nvnet::IRQ_STATUS) & nvnet::IRQ_MII);
    CHECK(reg(nvnet::MII_STATUS) & nvnet::MII_LINKCHANGE);
    CHECK(reg(nvnet::ADAPTER_CONTROL) & nvnet::ADAPTER_LINKUP);
    CHECK((mdio_read(nvnet::MII_BMSR) & (nvnet::BMSR_LINK | nvnet::BMSR_AN_COMPLETE)) ==
          (nvnet::BMSR_LINK | nvnet::BMSR_AN_COMPLETE));
    CHECK(nic.link_state_flags() == (XNET_LINK_ACTIVE | XNET_LINK_100MBPS | XNET_LINK_FULL_DUPLEX));

    // Write one to clear; the line drops.
    set_reg(nvnet::MII_STATUS, nvnet::MII_LINKCHANGE);
    set_reg(nvnet::IRQ_STATUS, nvnet::IRQ_MII);
    CHECK(reg(nvnet::IRQ_STATUS) == 0);
    CHECK(!irq_level);

    // Restarting autonegotiation drops the link until it completes.
    mdio_write(nvnet::MII_BMCR, nvnet::BMCR_AUTOEN | nvnet::BMCR_FULLDUPLEX | nvnet::BMCR_ANRESTART);
    CHECK(!nic.link_up());
    CHECK((mdio_read(nvnet::MII_BMCR) & nvnet::BMCR_ANRESTART) == 0);   // self-clearing
    ticks(NvNetState::AUTONEG_TICKS);
    CHECK(nic.link_up());

    // PhyInitialize(TRUE) renegotiates and returns with the link up.
    nic.phy_initialize(true);
    CHECK(nic.link_up());
    set_reg(nvnet::TX_RX_CONTROL, nvnet::TXRX_CLEAR_IRQ);
    set_reg(nvnet::TX_RX_CONTROL, 0);
    CHECK(reg(nvnet::IRQ_STATUS) == 0);
    CHECK(reg(nvnet::SETUP_REG5) & nvnet::SETUP_REG5_READY);
    set_reg(nvnet::MII_STATUS, 0xFFFFFFFFu);
}

static void setup_rings() {
    // The MAC as the driver programs it from the EEPROM: bytes 0-3, 4-5.
    uint32_t a, b = 0;
    memcpy(&a, MAC, 4);
    memcpy(&b, MAC + 4, 2);
    set_reg(nvnet::MAC_ADDR_A, a);
    set_reg(nvnet::MAC_ADDR_B, b);
    set_reg(nvnet::PACKET_FILTER, nvnet::FILTER_MYADDR);
    set_reg(nvnet::TX_RING_ADDR, TX_RING);
    set_reg(nvnet::RX_RING_ADDR, RX_RING);
    set_reg(nvnet::RING_SIZE, (2u << 16) | 2u);          // 3 descriptors each
    set_reg(nvnet::TX_RX_CONTROL, nvnet::TXRX_RESET);
    CHECK(reg(nvnet::TX_RING_NEXT) == TX_RING);
    CHECK(reg(nvnet::RX_RING_NEXT) == RX_RING);
    set_reg(nvnet::TX_RX_CONTROL, 0);
    set_reg(nvnet::TRANSMITTER_CONTROL, nvnet::START);
}

static void test_transmit() {
    printf("transmit\n");
    // One frame over two descriptors, then a one-descriptor frame that wraps.
    std::vector<uint8_t> f = frame(MAC, 100, 0xAB);
    memcpy(ram.data() + TX_BUF, f.data(), 40);
    memcpy(ram.data() + TX_BUF + 0x100, f.data() + 40, 60);
    tx_desc(0, TX_BUF, 40, nvnet::TX_VALID);
    tx_desc(1, TX_BUF + 0x100, 60, nvnet::TX_VALID | nvnet::TX_LASTPACKET);
    set_reg(nvnet::TX_RX_CONTROL, nvnet::TXRX_KICK);
    CHECK(net.sent.size() == 1 && net.sent[0] == f);         // to the network at once
    // Handed back after its wire time: 8 + 104 bytes at 80 ns = 6.4 ticks.
    CHECK(rd16(TX_RING + 14) & nvnet::TX_VALID);
    CHECK(!(reg(nvnet::IRQ_STATUS) & nvnet::IRQ_TX));
    CHECK(!(reg(nvnet::TX_RX_CONTROL) & nvnet::TXRX_IDLE));
    ticks(6);
    CHECK(rd16(TX_RING + 14) & nvnet::TX_VALID);
    ticks(1);
    CHECK((rd16(TX_RING + 6) & nvnet::TX_VALID) == 0);
    CHECK((rd16(TX_RING + 14) & nvnet::TX_VALID) == 0);
    CHECK(reg(nvnet::TX_RING_NEXT) == TX_RING + 16);
    CHECK(reg(nvnet::IRQ_STATUS) & nvnet::IRQ_TX);
    CHECK(irq_level);
    CHECK(reg(nvnet::TX_RX_CONTROL) & nvnet::TXRX_IDLE);
    set_reg(nvnet::IRQ_STATUS, nvnet::IRQ_TX);

    // Kicking with nothing valid sends nothing.
    set_reg(nvnet::TX_RX_CONTROL, nvnet::TXRX_KICK);
    CHECK(net.sent.size() == 1);

    tx_desc(2, TX_BUF, 64, nvnet::TX_VALID | nvnet::TX_LASTPACKET);
    set_reg(nvnet::TX_RX_CONTROL, nvnet::TXRX_KICK);
    CHECK(net.sent.size() == 2 && net.sent[1].size() == 64);
    CHECK(reg(nvnet::TX_RING_NEXT) == TX_RING);           // wrapped
    ticks(5);                                             // 8 + 68 bytes: 4.4 ticks
    CHECK((rd16(TX_RING + 22) & nvnet::TX_VALID) == 0);
    set_reg(nvnet::IRQ_STATUS, 0xFFFFFFFFu);

    // Stopped transmitter: the kick is ignored.
    set_reg(nvnet::TRANSMITTER_CONTROL, 0);
    tx_desc(0, TX_BUF, 64, nvnet::TX_VALID | nvnet::TX_LASTPACKET);
    set_reg(nvnet::TX_RX_CONTROL, nvnet::TXRX_KICK);
    CHECK(net.sent.size() == 2);
    CHECK(rd16(TX_RING + 6) & nvnet::TX_VALID);
    set_reg(nvnet::TRANSMITTER_CONTROL, nvnet::START);
    set_reg(nvnet::TX_RX_CONTROL, nvnet::TXRX_KICK);
    CHECK(net.sent.size() == 3);
    ticks(5);
    set_reg(nvnet::IRQ_STATUS, 0xFFFFFFFFu);
}

// Wire time (IEEE 802.3 at 100 Mbit/s): back-to-back frames are an
// interframe gap apart, and a received frame reaches the ring when its
// last byte is in.
static void test_wire_time() {
    printf("wire time\n");
    const uint64_t U = NvNetState::WIRE_UNITS_PER_TICK;
    auto ceil_ticks = [&](uint64_t units) { return uint32_t((units + U - 1) / U); };
    CHECK(NvNetState::wire_units(1514) == 1526ull * 57280);   // preamble 8 + 1514 + FCS 4
    CHECK(NvNetState::wire_units(42) == 72ull * 57280);       // padded to 64 with the FCS
    // Two full-size frames, two kicks: the second waits for the first and
    // the gap.
    set_reg(nvnet::IRQ_STATUS, 0xFFFFFFFFu);
    std::vector<uint8_t> big = frame(MAC, 1514, 0x5A);
    memcpy(ram.data() + TX_BUF, big.data(), big.size());
    const uint32_t d0 = (reg(nvnet::TX_RING_NEXT) - TX_RING) / 8, d1 = (d0 + 1) % 3;
    tx_desc(d0, TX_BUF, 1514, nvnet::TX_VALID | nvnet::TX_LASTPACKET);
    tx_desc(d1, TX_BUF, 1514, nvnet::TX_VALID | nvnet::TX_LASTPACKET);
    const size_t sent = net.sent.size();
    set_reg(nvnet::TX_RX_CONTROL, nvnet::TXRX_KICK);
    set_reg(nvnet::TX_RX_CONTROL, nvnet::TXRX_KICK);
    CHECK(net.sent.size() == sent + 1);                       // the second is not taken yet
    const uint64_t first = NvNetState::wire_units(1514);
    const uint64_t second = first + 12 * 57280 + NvNetState::wire_units(1514);
    uint32_t t = 0, t_first = 0, t_second = 0;
    while (t < 1000 && !t_second) {
        nic.tick(); ++t;
        if (!t_first && !(rd16(TX_RING + 8 * d0 + 6) & nvnet::TX_VALID)) t_first = t;
        if (!(rd16(TX_RING + 8 * d1 + 6) & nvnet::TX_VALID)) t_second = t;
    }
    CHECK(t_first == ceil_ticks(first));                      // 88 ticks (122.6 us)
    CHECK(t_second == ceil_ticks(second));                    // 176 ticks
    CHECK(net.sent.size() == sent + 2);
    set_reg(nvnet::IRQ_STATUS, 0xFFFFFFFFu);

    // Receive: a 42-byte frame (72 bytes on the wire, 4.1 ticks) starts
    // arriving at the next tick.
    const uint32_t r = (reg(nvnet::RX_RING_NEXT) - RX_RING) / 8;
    rx_desc(r);
    std::vector<uint8_t> small = frame(MAC, 42, 0x66);
    nic.deliver(small.data(), small.size());
    t = 0;
    while (t < 100 && !(reg(nvnet::IRQ_STATUS) & nvnet::IRQ_RX)) { nic.tick(); ++t; }
    CHECK(t == 1 + ceil_ticks(NvNetState::wire_units(42)));
    CHECK(rd16(RX_RING + 8 * r + 6) == (nvnet::RX_BIT4 | nvnet::RX_DESCRIPTORVALID));
    set_reg(nvnet::IRQ_STATUS, 0xFFFFFFFFu);
}

static void test_receive() {
    printf("receive\n");
    static const uint8_t other[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
    static const uint8_t bcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    rx_desc(0);
    rx_desc(1);
    set_reg(nvnet::RECEIVER_CONTROL, nvnet::START);

    std::vector<uint8_t> mine = frame(MAC, 200, 0x11);
    std::vector<uint8_t> small = frame(bcast, 42, 0x22);    // an ARP-sized frame
    std::vector<uint8_t> theirs = frame(other, 100, 0x33);
    nic.deliver(theirs.data(), theirs.size());              // filtered out
    nic.deliver(mine.data(), mine.size());
    nic.deliver(small.data(), small.size());
    ticks(NvNetState::POLL_TICKS);

    CHECK(rd16(RX_RING + 6) == (nvnet::RX_BIT4 | nvnet::RX_DESCRIPTORVALID));
    CHECK(rd16(RX_RING + 4) == 200);
    CHECK(memcmp(ram.data() + RX_BUF, mine.data(), 200) == 0);
    CHECK(rd16(RX_RING + 14) == (nvnet::RX_BIT4 | nvnet::RX_DESCRIPTORVALID));
    CHECK(rd16(RX_RING + 12) == nvnet::MIN_FRAME);           // padded
    CHECK(memcmp(ram.data() + RX_BUF + RX_BUF_SIZE, small.data(), 42) == 0);
    CHECK(reg(nvnet::IRQ_STATUS) & nvnet::IRQ_RX);
    CHECK(irq_level);
    CHECK(reg(nvnet::RX_RING_NEXT) == RX_RING + 16);
    CHECK(nic.stat_rx_frames == 2);
    set_reg(nvnet::IRQ_STATUS, nvnet::IRQ_RX);

    // Ring full: the frame waits for the driver to hand a buffer back.
    std::vector<uint8_t> next = frame(MAC, 300, 0x44);
    nic.deliver(next.data(), next.size());
    ticks(NvNetState::POLL_TICKS);
    CHECK(rd16(RX_RING + 22) == 0);                          // descriptor 2 never handed over
    CHECK(nic.stat_rx_frames == 2);
    CHECK((reg(nvnet::IRQ_STATUS) & nvnet::IRQ_RX) == 0);
    rx_desc(2);
    ticks(NvNetState::POLL_TICKS);
    CHECK(rd16(RX_RING + 20) == 300);
    CHECK(memcmp(ram.data() + RX_BUF + 2 * RX_BUF_SIZE, next.data(), 300) == 0);
    CHECK(reg(nvnet::RX_RING_NEXT) == RX_RING);              // wrapped
    CHECK(nic.stat_rx_frames == 3);

    // Promiscuous mode takes anyone's frames.
    set_reg(nvnet::PACKET_FILTER, nvnet::FILTER_MYADDR | nvnet::FILTER_PROMISC);
    rx_desc(0);
    nic.deliver(theirs.data(), theirs.size());
    ticks(NvNetState::POLL_TICKS);
    CHECK(rd16(RX_RING + 4) == 100);
    CHECK(nic.stat_rx_frames == 4);

    // Masked interrupts leave the line low.
    set_reg(nvnet::IRQ_MASK, 0);
    CHECK(!irq_level);
    CHECK(reg(nvnet::IRQ_STATUS) & nvnet::IRQ_RX);
}

// The receiver stopped: a frame the NAT answered meanwhile waits for it;
// frames from an external wire (the tap bridge) pass by, the one already
// arriving too.
static void test_receiver_off() {
    printf("receiver off\n");
    std::vector<uint8_t> f = frame(MAC, 100, 0x77);
    auto next_desc = [] { rx_desc((reg(nvnet::RX_RING_NEXT) - RX_RING) / 8); };

    // The NAT (default): queued while off, received after START.
    set_reg(nvnet::RECEIVER_CONTROL, 0);
    uint64_t frames = nic.stat_rx_frames, dropped = nic.stat_rx_dropped;
    nic.deliver(f.data(), f.size());
    ticks(NvNetState::POLL_TICKS);
    CHECK(nic.rx_queued.load() == 1 && nic.stat_rx_dropped == dropped);
    next_desc();
    set_reg(nvnet::RECEIVER_CONTROL, nvnet::START);
    ticks(NvNetState::POLL_TICKS);
    CHECK(nic.stat_rx_frames == frames + 1);
    set_reg(nvnet::IRQ_STATUS, 0xFFFFFFFFu);

    // An external wire: dropped while off.
    nic.external_wire = true;
    set_reg(nvnet::RECEIVER_CONTROL, 0);
    frames = nic.stat_rx_frames, dropped = nic.stat_rx_dropped;
    nic.deliver(f.data(), f.size());
    nic.tick();
    CHECK(nic.rx_queued.load() == 0 && nic.stat_rx_dropped == dropped + 1);
    // One arriving when the receiver stops is lost too.
    next_desc();
    set_reg(nvnet::RECEIVER_CONTROL, nvnet::START);
    nic.deliver(f.data(), f.size());
    nic.tick();                                              // it starts arriving
    CHECK(nic.rx_busy);
    set_reg(nvnet::RECEIVER_CONTROL, 0);
    nic.tick();
    CHECK(!nic.rx_busy && nic.stat_rx_dropped == dropped + 2);
    set_reg(nvnet::RECEIVER_CONTROL, nvnet::START);
    ticks(NvNetState::POLL_TICKS);
    CHECK(nic.stat_rx_frames == frames);                     // nothing stale arrives
    nic.external_wire = false;
    set_reg(nvnet::IRQ_STATUS, 0xFFFFFFFFu);
}

static void test_cable_pulled() {
    printf("cable pulled\n");
    set_reg(nvnet::IRQ_STATUS, 0xFFFFFFFFu);
    set_reg(nvnet::IRQ_MASK, nvnet::IRQ_MII);
    nic.attach_backend(nullptr);
    CHECK(!nic.link_up());
    CHECK(irq_level);
    CHECK(nic.link_state_flags() == 0);
    size_t sent = net.sent.size();
    tx_desc(0, TX_BUF, 64, nvnet::TX_VALID | nvnet::TX_LASTPACKET);
    set_reg(nvnet::TX_RX_CONTROL, nvnet::TXRX_KICK);
    CHECK(net.sent.size() == sent);                          // no link: nothing goes out
}

// The polling timer: IRQ_TIMER every POLLING_INTERVAL / 97 ms (forcedeth's
// interrupt self-test sets 13 and waits 100 ms for one).
static void test_timer() {
    printf("polling timer\n");
    set_reg(nvnet::IRQ_STATUS, 0xFFFFFFFFu);
    set_reg(nvnet::IRQ_MASK, nvnet::IRQ_TIMER);
    set_reg(nvnet::POLLING_INTERVAL, 0);
    ticks(10000);
    CHECK(!(reg(nvnet::IRQ_STATUS) & nvnet::IRQ_TIMER));         // 0: off
    // 97 units = 1 ms = 716 device ticks.
    set_reg(nvnet::POLLING_INTERVAL, 97);
    ticks(715);
    CHECK(!(reg(nvnet::IRQ_STATUS) & nvnet::IRQ_TIMER));
    ticks(1);
    CHECK(reg(nvnet::IRQ_STATUS) & nvnet::IRQ_TIMER);
    CHECK(irq_level);
    set_reg(nvnet::IRQ_STATUS, nvnet::IRQ_TIMER);                // W1C
    CHECK(!irq_level);
    // forcedeth's 13: 100 ms has 746 periods (13/97 ms = 134 us each).
    set_reg(nvnet::POLLING_INTERVAL, 13);
    int fired = 0;
    for (int i = 0; i < 71600; ++i) {
        nic.tick();
        if (reg(nvnet::IRQ_STATUS) & nvnet::IRQ_TIMER) { ++fired; set_reg(nvnet::IRQ_STATUS, nvnet::IRQ_TIMER); }
    }
    CHECK(fired == 746);
    // Masked: the status bit is set, the line stays low.
    set_reg(nvnet::IRQ_MASK, 0);
    ticks(200);
    CHECK(reg(nvnet::IRQ_STATUS) & nvnet::IRQ_TIMER);
    CHECK(!irq_level);
    set_reg(nvnet::POLLING_INTERVAL, 0);
    set_reg(nvnet::IRQ_STATUS, 0xFFFFFFFFu);
}

int main() {
    nic.ram = ram.data();
    nic.ram_size = uint32_t(ram.size());
    nic.irq_callback = [](void*, bool level) { irq_level = level; };
    nic.reset();

    test_phy_and_link();
    setup_rings();
    test_transmit();
    test_receive();
    test_wire_time();
    test_receiver_off();
    test_cable_pulled();
    test_timer();

    // Byte access merges into the register.
    nvnet_write(NVNET_BASE + nvnet::MAC_ADDR_B + 1, 0x99, 1, &nic);
    CHECK((reg(nvnet::MAC_ADDR_B) & 0xFF00) == 0x9900);
    CHECK(nvnet_read(NVNET_BASE + nvnet::MAC_ADDR_B + 1, 1, &nic) == 0x99);

    if (g_failures) { printf("%d failure(s)\n", g_failures); return 1; }
    printf("all passed\n");
    return 0;
}
