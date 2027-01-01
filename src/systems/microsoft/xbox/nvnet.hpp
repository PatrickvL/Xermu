// ---------------------------------------------------------------------------
// nvnet.hpp — MCPX Ethernet controller (NVNet), MMIO at 0xFEF00000, IRQ 4.
//
// The Xbox network stack (XNet, linked into every title that goes online)
// drives the NIC as hardware: it reads the MAC address from the EEPROM,
// programs it into the controller, sets up a transmit and a receive
// descriptor ring in contiguous memory and kicks the controller.  This
// models what that driver uses (the register semantics follow the nForce
// documentation reverse-engineered for Linux's forcedeth and xemu's model):
//
// - Descriptors: 8 bytes, { buffer address, length, flags }.  Transmit
//   length is bytes - 1; a frame may span descriptors up to one with
//   LASTPACKET.  Receive descriptors are handed to the NIC with AVAIL set;
//   the NIC writes the frame, its length and DESCRIPTORVALID back.
// - The ring pointers: base, size (RING_SIZE: rx << 16 | tx, minus one),
//   and the current / next descriptor registers the driver reads back.
// - PHY 1 on the MDIO bus: BMCR, BMSR (link, autonegotiation complete),
//   ANAR / ANLPAR.  The link comes up an autonegotiation time after reset
//   when a backend is attached, with a MII link-change interrupt.
// - Interrupts: IRQ_STATUS & IRQ_MASK on PIC IRQ 4; status bits are write
//   one to clear.  The polling timer (POLLING_INTERVAL) sets IRQ_TIMER
//   periodically; Linux's forcedeth relies on it on this chip ("timirq")
//   and its ethtool interrupt self-test checks it.
//
// Frames go to and come from a NetBackend (user-mode NAT, a bridge, or a
// test loopback).  Receiving is decoupled: the backend queues frames from
// any thread (deliver()), and the device tick moves them into the receive
// ring while it has buffers.
//
// Wire time (IEEE 802.3 100BASE-TX, 100 Mbit/s: 80 ns a byte): a frame
// occupies the wire for the preamble and SFD (8 bytes) and the frame with
// its FCS (4 bytes; 64 bytes at least), and the next one starts an
// interframe gap (12 bytes) later.  A transmitted frame goes to the backend
// when the NIC takes it (host networking is not delayed), but its
// descriptors are handed back (VALID cleared) and IRQ_TX raised when its
// last byte is on the wire.  A received frame reaches the receive ring and
// raises IRQ_RX when its last byte has arrived.  The link runs 100 Mbit/s
// full duplex (transmit and receive independent): the PHY and its link
// partner both advertise 10/100 half/full, and IEEE 802.3 Annex 28B's
// priority resolution picks 100BASE-TX full duplex.  Half duplex
// (collisions, deferral) is not modelled.
// ---------------------------------------------------------------------------
#pragma once

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace systems::inline microsoft::xbox {

static constexpr uint32_t NVNET_BASE = 0xFEF00000u;
static constexpr uint32_t NVNET_SIZE = 0x00000400u;   // 1 KB of registers
static constexpr uint32_t NVNET_IRQ  = 4;

namespace nvnet {
// Registers (byte offsets).
constexpr uint32_t IRQ_STATUS          = 0x000;
constexpr uint32_t IRQ_MASK            = 0x004;
constexpr uint32_t SETUP_REG6          = 0x008;   // forcedeth: NvRegUnknownSetupReg6
constexpr uint32_t POLLING_INTERVAL    = 0x00C;   // timer interrupt period (16 bits)
constexpr uint32_t TRANSMITTER_CONTROL = 0x084;
constexpr uint32_t TRANSMITTER_STATUS  = 0x088;
constexpr uint32_t PACKET_FILTER       = 0x08C;
constexpr uint32_t RECEIVER_CONTROL    = 0x094;
constexpr uint32_t RECEIVER_STATUS     = 0x098;
constexpr uint32_t MAC_ADDR_A          = 0x0A8;
constexpr uint32_t MAC_ADDR_B          = 0x0AC;
constexpr uint32_t MULTICAST_ADDR_A    = 0x0B0;
constexpr uint32_t MULTICAST_ADDR_B    = 0x0B4;
constexpr uint32_t MULTICAST_MASK_A    = 0x0B8;
constexpr uint32_t MULTICAST_MASK_B    = 0x0BC;
constexpr uint32_t TX_RING_ADDR        = 0x100;
constexpr uint32_t RX_RING_ADDR        = 0x104;
constexpr uint32_t RING_SIZE           = 0x108;   // [31:16] rx - 1, [15:0] tx - 1
constexpr uint32_t TX_RING_CURRENT     = 0x11C;
constexpr uint32_t RX_RING_CURRENT     = 0x120;
constexpr uint32_t SETUP_REG5          = 0x130;
constexpr uint32_t TX_RING_NEXT        = 0x134;
constexpr uint32_t RX_RING_NEXT        = 0x138;
constexpr uint32_t TX_RX_CONTROL       = 0x144;
constexpr uint32_t MII_STATUS          = 0x180;
constexpr uint32_t ADAPTER_CONTROL     = 0x188;
constexpr uint32_t MDIO_ADDR           = 0x190;
constexpr uint32_t MDIO_DATA           = 0x194;

// IRQ_STATUS / IRQ_MASK.
constexpr uint32_t IRQ_RX       = 0x02;
constexpr uint32_t IRQ_RX_NOBUF = 0x04;   // (not raised: the driver refills on IRQ_RX)
constexpr uint32_t IRQ_TX       = 0x10;
constexpr uint32_t IRQ_TIMER    = 0x20;   // the polling timer (POLLING_INTERVAL)
constexpr uint32_t IRQ_MII      = 0x40;
// TRANSMITTER_CONTROL / RECEIVER_CONTROL.
constexpr uint32_t START = 0x01;
// PACKET_FILTER.
constexpr uint32_t FILTER_PROMISC = 0x80;
constexpr uint32_t FILTER_MYADDR  = 0x20;
// TX_RX_CONTROL.
constexpr uint32_t TXRX_KICK      = 0x01;
constexpr uint32_t TXRX_CLEAR_IRQ = 0x02;   // clears IRQ_STATUS
constexpr uint32_t TXRX_DMA_OFF   = 0x04;   // descriptor DMA disabled
constexpr uint32_t TXRX_IDLE      = 0x08;   // read-only: DMA idle
constexpr uint32_t TXRX_RESET     = 0x10;   // ring pointers back to the bases
constexpr uint32_t SETUP_REG5_READY = 0x80000000u;
// MII_STATUS.
constexpr uint32_t MII_LINKCHANGE = 0x08;
// ADAPTER_CONTROL.
constexpr uint32_t ADAPTER_LINKUP = 0x04;
// MDIO_ADDR.
constexpr uint32_t MDIO_INUSE  = 0x8000;
constexpr uint32_t MDIO_WRITE  = 0x0400;
constexpr uint32_t PHY_ADDRESS = 1;

// Descriptor flags.
constexpr uint16_t TX_LASTPACKET = 1u << 0;
constexpr uint16_t TX_ERRORS     = (1u << 3) | (1u << 10) | (1u << 11) | (1u << 12) |
                                   (1u << 13) | (1u << 14);
constexpr uint16_t TX_VALID      = 1u << 15;
constexpr uint16_t RX_DESCRIPTORVALID = 1u << 0;
constexpr uint16_t RX_BIT4       = 1u << 4;     // set by hardware with a received frame
constexpr uint16_t RX_AVAIL      = 1u << 15;
constexpr uint32_t DESC_SIZE     = 8;

// PHY registers and bits (IEEE 802.3 clause 22).
constexpr uint32_t MII_BMCR   = 0;
constexpr uint32_t MII_BMSR   = 1;
constexpr uint32_t MII_ANAR   = 4;
constexpr uint32_t MII_ANLPAR = 5;
constexpr uint16_t BMCR_RESET      = 0x8000;
constexpr uint16_t BMCR_AUTOEN     = 0x1000;
constexpr uint16_t BMCR_ANRESTART  = 0x0200;
constexpr uint16_t BMCR_FULLDUPLEX = 0x0100;
constexpr uint16_t BMSR_AN_COMPLETE = 0x0020;
constexpr uint16_t BMSR_AN_ABLE     = 0x0008;
constexpr uint16_t BMSR_LINK        = 0x0004;
constexpr uint16_t ANLPAR_ACK       = 0x4000;
constexpr uint16_t AN_ABILITIES     = 0x03E0 | 0x0001;  // 10/100, half/full, T4; IEEE 802.3

constexpr uint32_t MAX_FRAME   = 1514;   // without the FCS
constexpr uint32_t MIN_FRAME   = 60;
constexpr size_t   RX_QUEUE_MAX = 256;   // frames waiting for receive buffers
}

// PhyGetLinkState() flags (XNet's XNET_ETHERNET_LINK_*).
static constexpr uint32_t XNET_LINK_ACTIVE      = 0x01;
static constexpr uint32_t XNET_LINK_100MBPS     = 0x02;
static constexpr uint32_t XNET_LINK_10MBPS      = 0x04;
static constexpr uint32_t XNET_LINK_FULL_DUPLEX = 0x08;
static constexpr uint32_t XNET_LINK_HALF_DUPLEX = 0x10;

// Where the NIC's frames go.  send() is called on the emulation thread;
// a backend hands received frames to NvNetState::deliver(), from any thread.
struct NetBackend {
    virtual ~NetBackend() = default;
    virtual void send(const uint8_t* frame, size_t len) = 0;

    // What the guest got from the network so far, for the frontend's
    // status line (any thread).
    struct Status {
        bool        dhcp_leased = false;   // the guest took its address
        uint32_t    dns_answered = 0, dns_failed = 0;
        uint32_t    udp_out = 0, udp_in = 0, tcp_connects = 0;
        uint32_t    frames_out = 0, frames_in = 0;   // a bridge: Ethernet frames
        std::string last_error;            // "" when none
    };
    virtual Status status() const { return {}; }
};

struct NvNetState {
    uint32_t regs[NVNET_SIZE / 4] = {};       // 1 KB of registers, word-indexed
    uint16_t phy[32] = {};
    uint8_t* ram = nullptr;
    uint32_t ram_size = 0;
    NetBackend* backend = nullptr;            // null: no cable

    using IrqCallback = void(*)(void* user, bool level);
    IrqCallback irq_callback = nullptr;
    void*       irq_user = nullptr;

    // Device ticks until autonegotiation completes (0 = not running).
    static constexpr uint32_t AUTONEG_TICKS = 716'000 / 4;   // 250 ms of device time
    // Long enough for a few frames to arrive (tests wait this long).
    static constexpr uint32_t POLL_TICKS    = 716;           // ~1 ms
    uint32_t autoneg_left = 0;
    // Wire time, in units of 1e-6 device tick: 100 Mbit/s is 80 ns a byte,
    // 0.05728 device ticks (716,000 a second).
    static constexpr uint64_t WIRE_UNITS_PER_TICK = 1'000'000;
    static constexpr uint64_t WIRE_UNITS_PER_BYTE = 57'280;
    static constexpr uint32_t WIRE_PREAMBLE = 8, WIRE_FCS = 4, WIRE_MIN_FRAME = 64, WIRE_IFG = 12;
    // The units from the start of a frame of `len` bytes (without its FCS)
    // to its last byte on the wire.
    static uint64_t wire_units(size_t len) {
        const size_t frame = len + WIRE_FCS < WIRE_MIN_FRAME ? WIRE_MIN_FRAME : len + WIRE_FCS;
        return uint64_t(WIRE_PREAMBLE + frame) * WIRE_UNITS_PER_BYTE;
    }
    uint64_t wire_now = 0;                    // device ticks so far, in wire units
    // Transmit: the frame on the wire, its descriptors (address, length,
    // flags) to hand back when it is done, and kicks seen meanwhile.
    struct TxDesc { uint32_t addr; uint16_t len, flags; };
    std::vector<TxDesc> tx_done_descs;
    bool     tx_busy = false;
    uint64_t tx_done_at = 0, tx_free_at = 0;
    uint32_t tx_kicks = 0;
    // Receive: the frame arriving, when its last byte is in, and when the
    // wire is free for the next one.
    std::vector<uint8_t> rx_frame;
    bool     rx_busy = false;
    uint64_t rx_done_at = 0, rx_free_at = 0;
    // The NIC's timer: IRQ_TIMER every POLLING_INTERVAL units of 1/97 ms
    // (forcedeth: "NVREG_POLL_DEFAULT=97 would result in an interval length
    // of 1 ms"; it uses 13 and 65535).  0 = off.  Phase in units of
    // 1/(97000 * 716000) s: each device tick adds 97000, a period is
    // interval * 716000.  Whether SETUP_REG6 gates it is not known (not
    // modelled).
    static constexpr uint64_t TIMER_UNITS_PER_SECOND = 97'000;
    uint64_t timer_phase = 0;

    std::vector<uint8_t> tx_frame;            // frame being gathered across descriptors
    std::mutex rx_lock;
    std::deque<std::vector<uint8_t>> rx_queue;
    std::atomic<uint32_t> rx_queued{0};       // rx_queue.size(), read without the lock
    // The backend is a real segment (the tap bridge): frames arriving while
    // the receiver is off pass by, as on hardware, the one in flight too.
    // The user-mode NAT's replies wait for the receiver instead (it answers
    // at once, inside send(), what the guest may send just before it starts).
    bool external_wire = false;
    uint64_t stat_tx_frames = 0, stat_rx_frames = 0, stat_rx_dropped = 0;

    uint32_t& reg(uint32_t off) { return regs[(off & (NVNET_SIZE - 1)) >> 2]; }

    void reset() {
        memset(regs, 0, sizeof regs);
        reg(nvnet::TX_RX_CONTROL) = nvnet::TXRX_IDLE;
        memset(phy, 0, sizeof phy);
        phy[nvnet::MII_BMCR]   = nvnet::BMCR_AUTOEN | nvnet::BMCR_FULLDUPLEX;
        phy[nvnet::MII_BMSR]   = nvnet::BMSR_AN_ABLE;
        phy[nvnet::MII_ANAR]   = nvnet::AN_ABILITIES;
        phy[nvnet::MII_ANLPAR] = nvnet::AN_ABILITIES;
        tx_frame.clear();
        {
            std::lock_guard<std::mutex> g(rx_lock);
            rx_queue.clear();
            rx_queued = 0;
        }
        autoneg_left = backend ? AUTONEG_TICKS : 0;
        wire_reset();
        timer_phase = 0;
        update_irq();
    }

    void attach_backend(NetBackend* b) {
        backend = b;
        if (b) restart_autoneg();
        else   set_link(false);
    }

    bool link_up() const { return (phy[nvnet::MII_BMSR] & nvnet::BMSR_LINK) != 0; }

    uint32_t link_state_flags() const {
        if (!link_up()) return 0;
        return XNET_LINK_ACTIVE | XNET_LINK_100MBPS |
               ((phy[nvnet::MII_BMCR] & nvnet::BMCR_FULLDUPLEX) ? XNET_LINK_FULL_DUPLEX
                                                                : XNET_LINK_HALF_DUPLEX);
    }

    // A frame from the network; any thread.  Dropped when the queue is full,
    // and, from an external wire, at the next device tick while the receiver
    // is off (receive_step).
    void deliver(const uint8_t* frame, size_t len) {
        if (len < 14 || len > nvnet::MAX_FRAME) return;
        std::lock_guard<std::mutex> g(rx_lock);
        if (rx_queue.size() >= nvnet::RX_QUEUE_MAX) { ++stat_rx_dropped; return; }
        rx_queue.emplace_back(frame, frame + len);
        rx_queued.fetch_add(1, std::memory_order_release);
    }

    bool irq_pending() const {
        return (regs[nvnet::IRQ_STATUS >> 2] & regs[nvnet::IRQ_MASK >> 2]) != 0;
    }

    // One device tick.
    void tick() {
        if (autoneg_left && --autoneg_left == 0) finish_autoneg();
        if (const uint32_t interval = reg(nvnet::POLLING_INTERVAL) & 0xFFFF) {
            const uint64_t period = uint64_t(interval) * 716'000;   // device ticks per second
            timer_phase += TIMER_UNITS_PER_SECOND;
            if (timer_phase >= period) {
                timer_phase -= period;
                raise(nvnet::IRQ_TIMER);
            }
        }
        wire_now += WIRE_UNITS_PER_TICK;
        if (tx_busy && wire_now >= tx_done_at) finish_tx();
        if (rx_busy || rx_queued.load(std::memory_order_acquire)) receive_step();
    }

    // Restart autonegotiation (PHY reset, ANRESTART, a new cable).
    void restart_autoneg() {
        phy[nvnet::MII_BMSR] &= uint16_t(~nvnet::BMSR_AN_COMPLETE);
        phy[nvnet::MII_ANLPAR] &= uint16_t(~nvnet::ANLPAR_ACK);
        set_link(false);
        autoneg_left = backend ? AUTONEG_TICKS : 0;
    }

    // The kernel's PhyInitialize: bring the PHY up, waiting for
    // autonegotiation (a forced reset renegotiates).
    void phy_initialize(bool force_reset) {
        if (force_reset || !link_up()) {
            restart_autoneg();
            finish_autoneg();
        }
    }

    void finish_autoneg() {
        autoneg_left = 0;
        if (!backend) return;
        phy[nvnet::MII_BMSR] |= nvnet::BMSR_AN_COMPLETE;
        phy[nvnet::MII_ANLPAR] |= nvnet::ANLPAR_ACK;
        set_link(true);
    }

    // ----- MMIO -----
    uint32_t mmio_read(uint32_t off, unsigned size) {
        off &= NVNET_SIZE - 1;
        uint32_t v = regs[off >> 2] >> ((off & 3) * 8);
        return size >= 4 ? v : v & ((1u << (size * 8)) - 1);
    }

    void mmio_write(uint32_t off, uint32_t val, unsigned size) {
        off &= NVNET_SIZE - 1;
        if (size < 4) {   // byte / word writes merge into the register
            uint32_t shift = (off & 3) * 8, mask = ((1u << (size * 8)) - 1) << shift;
            off &= ~3u;
            val = (regs[off >> 2] & ~mask) | ((val << shift) & mask);
        }
        uint32_t& r = regs[off >> 2];
        switch (off) {
        case nvnet::IRQ_STATUS:
        case nvnet::MII_STATUS:
            r &= ~val;                                   // write one to clear
            update_irq();
            break;
        case nvnet::IRQ_MASK:
            r = val;
            update_irq();
            break;
        case nvnet::POLLING_INTERVAL:      // a new period starts now
            r = val;
            timer_phase = 0;
            break;
        case nvnet::MDIO_ADDR:
            r = val;
            mdio_access();
            break;
        case nvnet::TX_RX_CONTROL:
            r = (val & ~nvnet::TXRX_IDLE) | (r & nvnet::TXRX_IDLE);
            if (val & nvnet::TXRX_RESET) {
                reg(nvnet::TX_RING_CURRENT) = reg(nvnet::TX_RING_NEXT) = reg(nvnet::TX_RING_ADDR);
                reg(nvnet::RX_RING_CURRENT) = reg(nvnet::RX_RING_NEXT) = reg(nvnet::RX_RING_ADDR);
                tx_frame.clear();
                wire_reset();                            // frames in flight are lost
            }
            if (val & nvnet::TXRX_KICK) transmit();
            if (val & nvnet::TXRX_CLEAR_IRQ) {
                reg(nvnet::IRQ_STATUS) = 0;
                update_irq();
            } else if (val == 0) {
                reg(nvnet::SETUP_REG5) = nvnet::SETUP_REG5_READY;   // the driver waits for it
            }
            break;
        case nvnet::RECEIVER_CONTROL:
            r = val;
            if (val & nvnet::START) receive_step();
            break;
        case nvnet::TRANSMITTER_STATUS:
        case nvnet::RECEIVER_STATUS:
            break;                                       // read-only: never busy
        default:
            r = val;
            break;
        }
    }

private:
    void update_irq() {
        if (irq_callback) irq_callback(irq_user, irq_pending());
    }
    void raise(uint32_t bits) {
        reg(nvnet::IRQ_STATUS) |= bits;
        update_irq();
    }

    void set_link(bool up) {
        bool was = link_up();
        if (up) {
            phy[nvnet::MII_BMSR] |= nvnet::BMSR_LINK;
            reg(nvnet::ADAPTER_CONTROL) |= nvnet::ADAPTER_LINKUP;
        } else {
            phy[nvnet::MII_BMSR] &= uint16_t(~nvnet::BMSR_LINK);
            reg(nvnet::ADAPTER_CONTROL) &= ~nvnet::ADAPTER_LINKUP;
        }
        if (was != up) {
            reg(nvnet::MII_STATUS) |= nvnet::MII_LINKCHANGE;
            raise(nvnet::IRQ_MII);
        }
    }

    void mdio_access() {
        uint32_t a = reg(nvnet::MDIO_ADDR);
        uint32_t phy_addr = (a >> 5) & 0x1F, phy_reg = a & 0x1F;
        if (a & nvnet::MDIO_WRITE) {
            if (phy_addr == nvnet::PHY_ADDRESS) phy_write(phy_reg, uint16_t(reg(nvnet::MDIO_DATA)));
        } else {
            reg(nvnet::MDIO_DATA) = phy_addr == nvnet::PHY_ADDRESS ? phy[phy_reg] : 0xFFFFFFFFu;
        }
        reg(nvnet::MDIO_ADDR) &= ~nvnet::MDIO_INUSE;          // done at once
    }

    void phy_write(uint32_t r, uint16_t v) {
        if (r == nvnet::MII_BMSR) return;                      // read-only
        if (r == nvnet::MII_BMCR) {
            phy[r] = uint16_t(v & ~(nvnet::BMCR_RESET | nvnet::BMCR_ANRESTART));
            if (v & (nvnet::BMCR_RESET | nvnet::BMCR_ANRESTART)) restart_autoneg();
            return;
        }
        phy[r] = v;
    }

    bool dma_enabled() const { return (regs[nvnet::TX_RX_CONTROL >> 2] & nvnet::TXRX_DMA_OFF) == 0; }

    bool ram_ok(uint32_t addr, uint32_t len) const {
        return addr < ram_size && len <= ram_size - addr;
    }
    bool load_desc(uint32_t addr, uint32_t& buf, uint16_t& len, uint16_t& flags) const {
        if (!ram_ok(addr, nvnet::DESC_SIZE)) return false;
        memcpy(&buf, ram + addr, 4);
        memcpy(&len, ram + addr + 4, 2);
        memcpy(&flags, ram + addr + 6, 2);
        return true;
    }
    void store_desc(uint32_t addr, uint16_t len, uint16_t flags) {
        memcpy(ram + addr + 4, &len, 2);
        memcpy(ram + addr + 6, &flags, 2);
    }

    // The ring's current descriptor (the next one, or the base when the
    // next is outside the ring), recorded in the CURRENT register.
    uint32_t current_desc(uint32_t base_reg, uint32_t next_reg, uint32_t cur_reg, uint32_t count) {
        uint32_t base = reg(base_reg), end = base + count * nvnet::DESC_SIZE;
        uint32_t cur = reg(next_reg);
        if (cur < base || cur + nvnet::DESC_SIZE > end) cur = base;
        reg(cur_reg) = cur;
        return cur;
    }
    void advance(uint32_t base_reg, uint32_t next_reg, uint32_t cur_reg, uint32_t count) {
        uint32_t base = reg(base_reg), next = reg(cur_reg) + nvnet::DESC_SIZE;
        reg(next_reg) = next >= base + count * nvnet::DESC_SIZE ? base : next;
    }
    uint32_t tx_count() { return (reg(nvnet::RING_SIZE) & 0xFFFF) + 1; }
    uint32_t rx_count() { return (reg(nvnet::RING_SIZE) >> 16) + 1; }

    // Nothing on the wire (reset): the wire time starts over.
    void wire_reset() {
        tx_busy = false; tx_done_descs.clear(); tx_kicks = 0; tx_free_at = 0;
        rx_busy = false; rx_frame.clear(); rx_free_at = 0;
        reg(nvnet::TX_RX_CONTROL) |= nvnet::TXRX_IDLE;
    }

    // A kick: the next frame of the transmit ring, or after the one on the
    // wire.
    void transmit() {
        if (tx_busy) { ++tx_kicks; return; }
        start_tx();
    }

    // Take the next frame from the transmit ring (descriptors up to one
    // with LASTPACKET): to the backend now, its descriptors handed back
    // when its wire time is up.
    void start_tx() {
        if (!(reg(nvnet::TRANSMITTER_CONTROL) & nvnet::START) || !dma_enabled() || !link_up()) return;
        for (uint32_t i = 0, n = tx_count(); i < n; ++i) {
            uint32_t d = current_desc(nvnet::TX_RING_ADDR, nvnet::TX_RING_NEXT, nvnet::TX_RING_CURRENT, n);
            uint32_t buf; uint16_t len, flags;
            if (!load_desc(d, buf, len, flags) || !(flags & nvnet::TX_VALID)) break;
            uint32_t bytes = uint32_t(len) + 1;
            if (ram_ok(buf, bytes) && tx_frame.size() + bytes <= 2 * nvnet::MAX_FRAME)
                tx_frame.insert(tx_frame.end(), ram + buf, ram + buf + bytes);
            bool last = (flags & nvnet::TX_LASTPACKET) != 0;
            tx_done_descs.push_back({ d, len, uint16_t(flags & ~(nvnet::TX_VALID | nvnet::TX_ERRORS)) });
            advance(nvnet::TX_RING_ADDR, nvnet::TX_RING_NEXT, nvnet::TX_RING_CURRENT, n);
            if (last) {
                if (backend && !tx_frame.empty()) backend->send(tx_frame.data(), tx_frame.size());
                ++stat_tx_frames;
                const uint64_t start = wire_now > tx_free_at ? wire_now : tx_free_at;
                tx_done_at = start + wire_units(tx_frame.size());
                tx_free_at = tx_done_at + uint64_t(WIRE_IFG) * WIRE_UNITS_PER_BYTE;
                tx_frame.clear();
                tx_busy = true;
                reg(nvnet::TX_RX_CONTROL) &= ~nvnet::TXRX_IDLE;
                return;
            }
        }
        // No whole frame yet: the descriptors taken so far are handed back
        // (the frame continues at the next kick).
        for (const TxDesc& t : tx_done_descs) store_desc(t.addr, t.len, t.flags);
        tx_done_descs.clear();
    }

    // The frame's last byte is on the wire: its descriptors back, IRQ_TX,
    // then the next kick's frame.
    void finish_tx() {
        for (const TxDesc& t : tx_done_descs) store_desc(t.addr, t.len, t.flags);
        tx_done_descs.clear();
        tx_busy = false;
        reg(nvnet::TX_RX_CONTROL) |= nvnet::TXRX_IDLE;
        raise(nvnet::IRQ_TX);
        if (tx_kicks) { --tx_kicks; start_tx(); }
    }

    bool accept(const std::vector<uint8_t>& f) {
        const uint8_t* dst = f.data();
        static const uint8_t bcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
        uint32_t filter = reg(nvnet::PACKET_FILTER);
        if (!memcmp(dst, bcast, 6) || (filter & nvnet::FILTER_PROMISC) || !(filter & nvnet::FILTER_MYADDR))
            return true;
        uint8_t mac[8], mcast[8], mmask[8];
        auto words = [&](uint8_t* out, uint32_t a, uint32_t b) {
            uint32_t w[2] = { reg(a), reg(b) };
            memcpy(out, w, 8);
        };
        words(mac, nvnet::MAC_ADDR_A, nvnet::MAC_ADDR_B);
        if (!memcmp(dst, mac, 6)) return true;
        if (dst[0] & 1) {                               // multicast: masked compare
            words(mcast, nvnet::MULTICAST_ADDR_A, nvnet::MULTICAST_ADDR_B);
            words(mmask, nvnet::MULTICAST_MASK_A, nvnet::MULTICAST_MASK_B);
            bool match = true;
            for (int i = 0; i < 6; ++i) match &= (dst[i] & mmask[i]) == (mcast[i] & mmask[i]);
            return match;
        }
        return false;
    }

    // Receiving, each device tick: a frame whose last byte has arrived goes
    // into the receive ring (it waits there for a buffer), then the next
    // queued frame starts arriving.
    void receive_step() {
        if (!(reg(nvnet::RECEIVER_CONTROL) & nvnet::START) || !dma_enabled() || !link_up()) {
            if (external_wire) drop_arrivals();
            return;
        }
        if (rx_busy) {
            if (wire_now < rx_done_at) return;
            const int r = deposit(rx_frame);
            if (r == 0) return;                          // no buffer yet
            rx_busy = false;
            rx_frame.clear();
            if (r == 1) raise(nvnet::IRQ_RX);
        }
        while (rx_queued.load(std::memory_order_acquire)) {
            std::vector<uint8_t> f;
            {
                std::lock_guard<std::mutex> g(rx_lock);
                if (rx_queue.empty()) break;
                f = std::move(rx_queue.front());
                rx_queue.pop_front();
                rx_queued.fetch_sub(1, std::memory_order_acq_rel);
            }
            if (!accept(f)) continue;                    // filtered: dropped as it arrives (not timed)
            if (f.size() < nvnet::MIN_FRAME) f.resize(nvnet::MIN_FRAME, 0);   // Ethernet padding
            const uint64_t start = wire_now > rx_free_at ? wire_now : rx_free_at;
            rx_done_at = start + wire_units(f.size());
            rx_free_at = rx_done_at + uint64_t(WIRE_IFG) * WIRE_UNITS_PER_BYTE;
            rx_frame = std::move(f);
            rx_busy = true;
            break;
        }
    }

    void drop_arrivals() {
        if (rx_busy) {
            rx_busy = false;
            rx_frame.clear();
            ++stat_rx_dropped;
        }
        if (!rx_queued.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> g(rx_lock);
        stat_rx_dropped += rx_queue.size();
        rx_queue.clear();
        rx_queued = 0;
    }

    // A received frame into the next receive descriptor: 1 written, 0 no
    // descriptor available (the frame waits), 2 dropped (too big for it).
    int deposit(const std::vector<uint8_t>& f) {
        uint32_t n = rx_count();
        uint32_t d = current_desc(nvnet::RX_RING_ADDR, nvnet::RX_RING_NEXT, nvnet::RX_RING_CURRENT, n);
        uint32_t buf; uint16_t len, flags;
        if (!load_desc(d, buf, len, flags) || !(flags & nvnet::RX_AVAIL)) return 0;
        uint32_t bytes = uint32_t(f.size());
        if (bytes > uint32_t(len) + 1 || !ram_ok(buf, bytes)) { ++stat_rx_dropped; return 2; }
        memcpy(ram + buf, f.data(), bytes);
        store_desc(d, uint16_t(bytes), uint16_t(nvnet::RX_BIT4 | nvnet::RX_DESCRIPTORVALID));
        advance(nvnet::RX_RING_ADDR, nvnet::RX_RING_NEXT, nvnet::RX_RING_CURRENT, n);
        ++stat_rx_frames;
        return 1;
    }
};

// Save states: the registers, the PHY, the wire and the frames on it, the
// timer.  (No backend while a state is saved: the network is off.)
template<class Ar> void state(Ar& ar, NvNetState::TxDesc& d) { ar(d.addr, d.len, d.flags); }
template<class Ar> void state(Ar& ar, NvNetState& n) {
    ar(n.regs, n.phy, n.autoneg_left, n.wire_now, n.tx_done_descs, n.tx_busy, n.tx_done_at, n.tx_free_at, n.tx_kicks,
       n.rx_frame, n.rx_busy, n.rx_done_at, n.rx_free_at, n.timer_phase, n.tx_frame);
    std::lock_guard<std::mutex> g(n.rx_lock);
    ar(n.rx_queue);
    if (ar.stores()) n.rx_queued.store(uint32_t(n.rx_queue.size()), std::memory_order_release);
}

// Host networking for the NIC.
enum class NetworkMode : uint8_t { Off, Nat, Tap };

// XERMU_NET=nat turns the user-mode NAT on, XERMU_NET=tap:NAME bridges the
// NIC to the host's tap device NAME (default off).
inline NetworkMode network_mode_from_env() {
    const char* e = std::getenv("XERMU_NET");
    if (e && (!strcmp(e, "nat") || !strcmp(e, "NAT") || !strcmp(e, "1"))) return NetworkMode::Nat;
    if (e && !strncmp(e, "tap:", 4)) return NetworkMode::Tap;
    return NetworkMode::Off;
}
// The tap device XERMU_NET=tap:NAME names ("" otherwise).
inline std::string tap_name_from_env() {
    const char* e = std::getenv("XERMU_NET");
    return e && !strncmp(e, "tap:", 4) ? std::string(e + 4) : std::string();
}

// The user-mode NAT (net_nat.hpp), started and delivering into `nic`; null
// when the host sockets cannot be set up.  Defined in net_nat.cpp, which
// keeps the socket headers out of everything else.
std::unique_ptr<NetBackend> make_user_nat(NvNetState& nic);
// The bridge to the existing tap device `name` (net_tap.hpp), delivering
// into `nic`; null with `err` set when it cannot be opened.  net_tap.cpp.
std::unique_ptr<NetBackend> make_tap_bridge(NvNetState& nic, const std::string& name, std::string& err);

inline uint32_t nvnet_read(uint32_t pa, unsigned size, void* user) {
    return static_cast<NvNetState*>(user)->mmio_read(pa - NVNET_BASE, size);
}
inline void nvnet_write(uint32_t pa, uint32_t val, unsigned size, void* user) {
    static_cast<NvNetState*>(user)->mmio_write(pa - NVNET_BASE, val, size);
}

} // namespace systems::xbox
