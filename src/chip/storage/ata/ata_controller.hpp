#pragma once
// ---------------------------------------------------------------------------
// ata_controller.hpp — the MCPX IDE controller: two ATA channels, the hard disk as the
// primary master (device 0) and the DVD drive (ATAPI) as the primary slave
// (device 1), as on the console's single IDE cable (xemu attaches them the
// same way); the secondary channel has no devices.  PIO and bus-master DMA
// data transfer.
//
// Per channel (AtaBus): the task-file registers (0x1F0-0x1F7 / 0x170-0x177),
// the device control / alternate status port (0x3F6 / 0x376) and the
// bus-master registers (BAR4, 0xFF60: primary +0, secondary +8).  As on the
// ATA cable, writes to the task-file registers and the device control
// register reach both devices; the DEV bit of the device register selects
// the one whose registers read back and that executes commands.  EXECUTE
// DEVICE DIAGNOSTIC and a software reset run on both devices.  With an
// absent device selected, device 0 answers (status 0); a channel without
// devices reads 0 (as QEMU).  Commands complete synchronously; BSY is only
// seen during a software reset.
//
// INTRQ (each channel's IrqLine; IRQ 14 / 15 on the Xbox) follows the selected device: asserted
// while that device has an interrupt pending and its nIEN is clear; reading
// the status register (not the alternate status) clears it.
//
// The devices: ata_device.hpp.
// ---------------------------------------------------------------------------
#include "chip/storage/ata/ata_device.hpp"
#include "chip/chip_link.hpp"
#include <cstdint>
#include <cstring>

namespace chip {
inline namespace storage {


// A channel: the bus and its master and slave positions.
struct AtaChannel {
    AtaBus    bus;
    AtaDevice dev[2];

    AtaChannel() {
        for (uint8_t i = 0; i < 2; i++) {
            dev[i].bus = &bus;
            dev[i].index = i;
            bus.dev[i] = &dev[i];
        }
    }
    AtaChannel(const AtaChannel&) = delete;
    AtaChannel& operator=(const AtaChannel&) = delete;

    // The device that answers register reads: the selected one, or device 0
    // for an absent device 1.  Null: no device on the channel.
    AtaDevice* responder() {
        if (dev[bus.sel].present) return &dev[bus.sel];
        return dev[0].present ? &dev[0] : nullptr;
    }

    // Device register write: every device latches it; DEV selects.
    void select(uint8_t v) {
        for (auto& d : dev) d.regs[ata::tf::DEVICE] = v;
        bus.sel = (v & ata::dev::DEV) ? 1 : 0;
        bus.update_irq();                  // INTRQ follows the selected device
    }

    // EXECUTE DEVICE DIAGNOSTIC: both devices run it, device 0 ends
    // selected and asserts INTRQ.
    void diagnostic() {
        for (auto& d : dev) {
            d.irq_pending = false;
            if (d.present) d.diagnostic_done();
        }
        bus.sel = 0;
        if (dev[0].present) dev[0].raise_irq();
        else bus.update_irq();
    }

    void command(uint8_t cmd) {
        if (cmd == ata::cmd::EXEC_DIAGNOSTIC) { diagnostic(); return; }
        AtaDevice& d = dev[bus.sel];
        if (d.present) d.command(cmd);     // absent device: ignored
    }

    void control(uint8_t v) {
        const bool release = !(v & ata::ctl::SRST) && (dev[0].regs[ata::tf::ALT_CTL] & ata::ctl::SRST);
        for (auto& d : dev) d.control(v);
        if (release) bus.sel = 0;
        bus.update_irq();
    }

    // Bus master started: the device with a DMA command waiting.
    void try_dma() {
        dev[bus.sel].try_dma();
        dev[bus.sel ^ 1].try_dma();
    }
    void dma_tick(uint64_t now) {
        dev[0].dma_tick(now);
        dev[1].dma_tick(now);
    }
};

// Save states: the bus (selection, interrupt, bus master) and its devices.
template<class Ar> void state(Ar& ar, AtaChannel& c) {
    ar(c.bus.sel, c.bus.irq_level, c.bus.bm_cmd, c.bus.bm_status, c.bus.bm_prdt, c.dev[0], c.dev[1]);
}

// =========================== IDE State =====================================

struct AtaController {
    AtaChannel primary;
    AtaChannel secondary;
    AtaDevice& hdd = primary.dev[0];   // primary master
    AtaDevice& dvd = primary.dev[1];   // primary slave

    AtaController(const AtaController&) = delete;
    AtaController& operator=(const AtaController&) = delete;
    ~AtaController() {
        dvd.close_disc();
    }

    AtaController() {
        hdd.present = true;
        init_hdd_identify(hdd);
        dvd.present  = true;
        dvd.is_atapi = true;
        init_dvd_identify(dvd);
        dvd.set_signature();
    }

    // The drives' model strings (IDENTIFY words 27-46) and the hard disk's
    // serial number (words 10-19): the machine's choice, set before the guest
    // reads them; blank until then.
    void set_models(const char* hdd_model, const char* hdd_serial, const char* dvd_model) {
        set_ata_string(reinterpret_cast<uint16_t*>(hdd.identify) + 27, hdd_model, 40);
        set_ata_string(reinterpret_cast<uint16_t*>(hdd.identify) + 10, hdd_serial, 20);
        set_ata_string(reinterpret_cast<uint16_t*>(dvd.identify) + 27, dvd_model, 40);
    }

    // INTRQ of both channels.
    void set_irq(IrqLine primary_irq, IrqLine secondary_irq) {
        primary.bus.irq = primary_irq;
        secondary.bus.irq = secondary_irq;
    }
    // Guest RAM for bus-master DMA.
    void set_ram(GuestMemory mem) { primary.bus.mem = secondary.bus.mem = mem; }
    // The drives' byte counts (AtaBus::activity).
    void set_activity(void (*fn)(void*, AtaBus::Io, uint32_t), void* user) {
        primary.bus.activity = secondary.bus.activity = fn;
        primary.bus.activity_user = secondary.bus.activity_user = user;
    }
    // The machine's tick rate, the unit of the drives' times.
    void set_tick_rate(uint64_t hz) {
        for (AtaChannel* c : {&primary, &secondary})
            for (AtaDevice& d : c->dev) d.hdd_mech.tick_hz = d.dvd_mech.tick_hz = hz;
    }
    // Pending GPU reads of a DMA destination run before it is overwritten
    // (AtaBus::gpu_flush; Executor::gpu_flush_before_store).
    void set_gpu_flush(void (*fn)(void*, uint32_t, uint32_t), void* user) {
        primary.bus.gpu_flush = secondary.bus.gpu_flush = fn;
        primary.bus.gpu_flush_user = secondary.bus.gpu_flush_user = user;
    }
    // DMA bus time (AtaBus::dma_ticks): `user` is given per channel.
    void set_dma_timing(const uint64_t* clock, uint64_t (*fn)(void*, int, uint8_t, uint32_t), void* primary_user,
                        void* secondary_user) {
        primary.bus.clock = secondary.bus.clock = clock;
        primary.bus.dma_ticks = secondary.bus.dma_ticks = fn;
        primary.bus.dma_user = primary_user;
        secondary.bus.dma_user = secondary_user;
    }
    // Every device tick: transfers whose bus time is up end.
    void tick(uint64_t now) {
        primary.dma_tick(now);
        secondary.dma_tick(now);
    }

    static void init_hdd_identify(AtaDevice& ch) {
        memset(ch.identify, 0, 512);
        auto* w = reinterpret_cast<uint16_t*>(ch.identify);
        w[0]  = 0x0040;
        w[1]  = 16383;
        w[3]  = 16;
        w[6]  = 63;
        set_ata_string(w + 27, "", 40);   // model: set_models
        set_ata_string(w + 10, "0123456789", 20);   // serial (set_models sets the machine's)
        set_ata_string(w + 23, "1.00", 8);
        w[47] = 0x8000 | AtaDevice::MAX_MULTIPLE;
        w[49] = 0x0300;   // LBA, DMA
        w[53] = 0x0007;   // words 54-58, 64-70 and 88 valid
        w[54] = 16383;
        w[55] = 16;
        w[56] = 63;
        w[64] = 0x0003;   // PIO modes 3, 4
        w[80] = 0x007E;
        w[82] = 0x4000;
        w[83] = 0x4000;
        w[84] = 0x4000;
        w[87] = 0x4000;
        ch.refresh_identify();
    }

    static void init_dvd_identify(AtaDevice& ch) {
        memset(ch.identify, 0, 512);
        auto* w = reinterpret_cast<uint16_t*>(ch.identify);
        w[0]  = 0x8580;   // ATAPI, CD/DVD, removable, 12-byte packets
        set_ata_string(w + 27, "", 40);   // model: set_models
        set_ata_string(w + 10, "0000000001", 20);
        set_ata_string(w + 23, "1.00", 8);
        w[49] = 0x0300;   // LBA, DMA
        w[53] = 0x0006;   // words 64-70 and 88 valid
        w[63] = 0x0007;   // multiword DMA 0-2
        w[64] = 0x0003;   // PIO modes 3, 4
        w[80] = 0x007E;
        w[88] = 0x0007;   // UDMA 0-2
    }

    static void set_ata_string(uint16_t* dst, const char* src, int byte_len) {
        char buf[64] = {};
        int slen = 0;
        while (src[slen] && slen < byte_len) { buf[slen] = src[slen]; slen++; }
        for (int i = slen; i < byte_len; i++) buf[i] = ' ';
        for (int i = 0; i < byte_len; i += 2)
            dst[i / 2] = (uint16_t)((uint8_t)buf[i] << 8 | (uint8_t)buf[i + 1]);
    }
};

template<class Ar> void state(Ar& ar, AtaController& c) { ar(c.primary, c.secondary); }

// ========================== I/O Handlers ===================================

inline AtaChannel* ide_decode_port(AtaController* ide, uint16_t port, int& reg) {
    if (port >= 0x1F0 && port <= 0x1F7)    { reg = port - 0x1F0; return &ide->primary; }
    if (port == 0x3F6)                     { reg = 8;            return &ide->primary; }
    if (port >= 0x170 && port <= 0x177)    { reg = port - 0x170; return &ide->secondary; }
    if (port == 0x376)                     { reg = 8;            return &ide->secondary; }
    return nullptr;
}

inline uint32_t ide_io_read(uint16_t port, unsigned size, void* user) {
    int reg = 0;
    AtaChannel* ch = ide_decode_port(static_cast<AtaController*>(user), port, reg);
    if (!ch) return 0xFF;
    AtaDevice* d = ch->responder();
    if (!d) return 0x00;                   // no device on the channel
    const bool absent = !ch->dev[ch->bus.sel].present;   // device 0 answers for it
    switch (reg) {
    case 0:
        if (absent) return 0;
        if (size >= 4) {
            const uint32_t lo = d->data_read16();
            return lo | ((uint32_t)d->data_read16() << 16);
        }
        return d->data_read16();
    case 7:
        if (absent) return 0x00;
        d->clear_irq();                    // reading STATUS acknowledges INTRQ
        return d->regs[ata::tf::STAT_CMD];
    case 8:
        if (absent) return 0x00;
        return d->regs[ata::tf::STAT_CMD];
    default:
        return d->regs[reg];
    }
}

inline void ide_io_write(uint16_t port, uint32_t val, unsigned size, void* user) {
    int reg = 0;
    AtaChannel* ch = ide_decode_port(static_cast<AtaController*>(user), port, reg);
    if (!ch || !ch->bus.any_present()) return;
    const uint8_t v = (uint8_t)val;
    AtaDevice& d = ch->dev[ch->bus.sel];
    switch (reg) {
    case 0:
        if (!d.present) break;
        d.data_write16((uint16_t)(val & 0xFFFF));
        if (size >= 4) d.data_write16((uint16_t)(val >> 16));
        break;
    case 1:
        for (auto& x : ch->dev) x.features = v;
        break;
    case 6:
        ch->select(v);
        break;
    case 2: case 3: case 4: case 5:
        for (auto& x : ch->dev) x.regs[reg] = v;
        break;
    case 7:
        ch->command(v);
        break;
    case 8:
        ch->control(v);
        break;
    }
}

// ========================= Bus Master DMA I/O ==============================
// BAR4 base is 0xFF60 on Xbox.
// Primary channel: offsets 0x00-0x07, Secondary: 0x08-0x0F.

inline uint32_t ide_bm_read(uint16_t port, unsigned size, void* user) {
    auto* ide = static_cast<AtaController*>(user);
    uint32_t off = port & 0x0F;
    AtaBus& bm = ((off < 8) ? ide->primary : ide->secondary).bus;
    uint32_t reg = off & 0x07;

    switch (reg) {
    case ata::bm::CMD:    return bm.bm_cmd;
    case ata::bm::STATUS: return bm.bm_status;
    case ata::bm::PRDT_ADDR:
        if (size >= 4) return bm.bm_prdt;
        return (uint8_t)(bm.bm_prdt >> ((off & 3) * 8));
    default: return 0;
    }
}

inline void ide_bm_write(uint16_t port, uint32_t val, unsigned size, void* user) {
    auto* ide = static_cast<AtaController*>(user);
    uint32_t off = port & 0x0F;
    AtaChannel& ch = (off < 8) ? ide->primary : ide->secondary;
    AtaBus& bm = ch.bus;
    uint32_t reg = off & 0x07;

    switch (reg) {
    case ata::bm::CMD: {
        const uint8_t old = bm.bm_cmd;
        bm.bm_cmd = (uint8_t)(val & 0x09);  // only bits 0,3 writable
        if (!(val & ata::bm::CMD_START))
            bm.bm_status &= ~ata::bm::STAT_ACTIVE;  // stop clears active
        else if (!(old & ata::bm::CMD_START))
            ch.try_dma();                    // a DMA command may be waiting
        break;
    }
    case ata::bm::STATUS: {
        // Bits 1,2 are W1C; bits 5,6 are writable (DMA capable); bit 0 read-only.
        uint8_t w1c = (uint8_t)(val & (ata::bm::STAT_ERROR | ata::bm::STAT_IRQ));
        bm.bm_status &= ~w1c;
        constexpr uint8_t dma_cap = ata::bm::STAT_DMA0_CAP | ata::bm::STAT_DMA1_CAP;
        bm.bm_status = (bm.bm_status & ~dma_cap) | (uint8_t)(val & dma_cap);
        break;
    }
    case ata::bm::PRDT_ADDR:
        if (size >= 4) {
            bm.bm_prdt = val & 0xFFFFFFFC;  // must be dword-aligned
        }
        break;
    }
}

} // namespace storage
} // namespace chip
