#pragma once
// ---------------------------------------------------------------------------
// ata_device.hpp — an ATA device on an IDE bus (AtaBus: what the two devices
// of a channel share, the bus master included): the hard disk (ATA) or the
// DVD drive (ATAPI).  The controller: ata_controller.hpp.
//
// ATA commands (hard disk, LBA28 addressing):
//   READ/WRITE SECTORS (0x20/0x21, 0x30/0x31): PIO, one sector per DRQ block
//   READ/WRITE MULTIPLE (0xC4/0xC5) and SET MULTIPLE MODE (0xC6): PIO, the
//     set number of sectors per DRQ block
//   READ/WRITE DMA (0xC8/0xC9, 0xCA/0xCB): through the bus master
//   READ VERIFY, SEEK, RECALIBRATE, IDENTIFY DEVICE, SET FEATURES, power
//   management, FLUSH CACHE, EXECUTE DEVICE DIAGNOSTIC
// A data-in block asserts INTRQ when its DRQ is raised; a data-out command
// asserts it after each block it has taken, the last one included (ATA PIO
// data-in / data-out protocols).  During a transfer the sector count counts
// down and the LBA registers hold the sector in the buffer, so at the end
// the count is 0 and the LBA is the last sector transferred.
//
// Disk backing: set AtaDevice::disk (a vfs::BlockDisk: a qcow2 file, a
// mapped or generated image; FLUSH CACHE flushes it), or image_data to a
// raw sector image in memory, and image_size (512 bytes per sector).  No
// image, or a sector past its end, reads as zeros; writes past it are
// discarded.  IDENTIFY reports `capacity`
// sectors, the limit for IDNF.
//
// The DVD drive (ATAPI, 12-byte packets, 2048-byte sectors): PACKET with
// byte-count-limited PIO data phases or DMA (features bit 0), and TEST UNIT
// READY, REQUEST SENSE, INQUIRY, START STOP UNIT, PREVENT ALLOW MEDIUM
// REMOVAL, READ CAPACITY, READ(10), READ(12), SEEK(10), MODE SENSE(10),
// MODE SELECT(10) and READ DVD STRUCTURE (refused: no per-disc structures).  Errors are CHECK CONDITION with sense data.  The disc is
// an image in memory (attach_disc) or a vfs::File (insert_disc), read
// only: an XISO (XDVDFS at sector 32), a full disc dump (its game partition
// is LBA 0), or any other ISO (systems/.../media/disc.hpp opens one from
// any path: a disc in an archive, a game folder).  For an Xbox disc the Xbox security mode page (0x3E) reads
// as a real drive reports an authenticated disc, as nboxkrnl and Cxbx-R do;
// the challenge/response itself is not emulated (MODE SELECT is taken and
// ignored).
// ---------------------------------------------------------------------------
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>

#include "vfs/file.hpp"

#include "chip/chip_link.hpp"
#include "chip/storage/ata/drive_mechanics.hpp"

namespace chip {
inline namespace storage {


// ===================== ATA Task-File Register Offsets ======================
// Port-relative offsets (0-8).  Port 1 reads ERROR and writes FEATURES
// (AtaDevice::features); port 7 reads STATUS and writes COMMAND.

namespace ata::tf {
static constexpr uint32_t DATA       = 0;   // 16-bit PIO data port
static constexpr uint32_t ERR_FEAT   = 1;   // read: error; write: features
static constexpr uint32_t SECT_COUNT = 2;
static constexpr uint32_t LBA_LOW    = 3;
static constexpr uint32_t LBA_MID    = 4;
static constexpr uint32_t LBA_HIGH   = 5;
static constexpr uint32_t DEVICE     = 6;
static constexpr uint32_t STAT_CMD   = 7;   // read: status; write: command dispatch
static constexpr uint32_t ALT_CTL    = 8;   // alternate status / device control
} // namespace ata::tf

// ===================== ATA Status Register Bits ============================
namespace ata::status {
static constexpr uint8_t ERR   = 0x01;  // error occurred
static constexpr uint8_t DRQ   = 0x08;  // data request
static constexpr uint8_t DSC   = 0x10;  // device seek complete
static constexpr uint8_t DF    = 0x20;  // device fault
static constexpr uint8_t DRDY  = 0x40;  // device ready
static constexpr uint8_t BSY   = 0x80;  // busy
// Common composites
static constexpr uint8_t DRDY_DSC      = DRDY | DSC;         // 0x50
static constexpr uint8_t DRDY_DSC_DRQ  = DRDY | DSC | DRQ;   // 0x58
static constexpr uint8_t DRDY_DSC_ERR  = DRDY | DSC | ERR;   // 0x51
} // namespace ata::status

// ===================== ATA Error Register Bits =============================
namespace ata::err {
static constexpr uint8_t AMNF  = 0x01;  // address mark not found
static constexpr uint8_t ABRT  = 0x04;  // aborted command
static constexpr uint8_t IDNF  = 0x10;  // ID not found (address out of range)
static constexpr uint8_t UNC   = 0x40;  // uncorrectable data error
} // namespace ata::err

// ===================== ATA Command Codes ===================================
namespace ata::cmd {
static constexpr uint8_t DEVICE_RESET      = 0x08;  // PACKET devices only
static constexpr uint8_t RECALIBRATE       = 0x10;
static constexpr uint8_t READ_SECTORS      = 0x20;
static constexpr uint8_t READ_SECTORS_NR   = 0x21;  // without retries
static constexpr uint8_t WRITE_SECTORS     = 0x30;
static constexpr uint8_t WRITE_SECTORS_NR  = 0x31;
static constexpr uint8_t READ_VERIFY       = 0x40;
static constexpr uint8_t READ_VERIFY_NR    = 0x41;
static constexpr uint8_t SEEK_CMD          = 0x70;
static constexpr uint8_t EXEC_DIAGNOSTIC   = 0x90;
static constexpr uint8_t INIT_DEV_PARAMS   = 0x91;
static constexpr uint8_t PACKET            = 0xA0;  // ATAPI packet command
static constexpr uint8_t IDENTIFY_PACKET   = 0xA1;  // IDENTIFY PACKET DEVICE
static constexpr uint8_t READ_MULTIPLE     = 0xC4;
static constexpr uint8_t WRITE_MULTIPLE    = 0xC5;
static constexpr uint8_t SET_MULTIPLE      = 0xC6;
static constexpr uint8_t READ_DMA          = 0xC8;
static constexpr uint8_t READ_DMA_NR       = 0xC9;
static constexpr uint8_t WRITE_DMA         = 0xCA;
static constexpr uint8_t WRITE_DMA_NR      = 0xCB;
static constexpr uint8_t STANDBY_IMMEDIATE = 0xE0;
static constexpr uint8_t IDLE_IMMEDIATE    = 0xE1;
static constexpr uint8_t STANDBY_CMD       = 0xE2;
static constexpr uint8_t IDLE_CMD          = 0xE3;
static constexpr uint8_t CHECK_POWER_MODE  = 0xE5;
static constexpr uint8_t SLEEP_CMD         = 0xE6;
static constexpr uint8_t FLUSH_CACHE       = 0xE7;
static constexpr uint8_t IDENTIFY_DEVICE   = 0xEC;
static constexpr uint8_t SET_FEATURES      = 0xEF;
} // namespace ata::cmd

// SET FEATURES subcommands (features register).
namespace ata::feat {
static constexpr uint8_t SET_TRANSFER_MODE = 0x03;  // mode in the sector count
} // namespace ata::feat

// ===================== ATA Device Control / Device Bits ====================
namespace ata::ctl {
static constexpr uint8_t NIEN = 0x02;  // disable interrupts
static constexpr uint8_t SRST = 0x04;  // software reset
} // namespace ata::ctl

namespace ata::dev {
static constexpr uint8_t DEV = 0x10;   // device 1 selected
static constexpr uint8_t LBA = 0x40;   // LBA addressing
} // namespace ata::dev

// ===================== ATAPI ===============================================
namespace ata::atapi {
static constexpr uint8_t SIGNATURE_MID  = 0x14;  // LBA_MID after reset
static constexpr uint8_t SIGNATURE_HIGH = 0xEB;  // LBA_HIGH after reset
// Interrupt reason (the sector count register during a PACKET command).
static constexpr uint8_t IR_COD = 0x01;          // 1: command packet / status
static constexpr uint8_t IR_IO  = 0x02;          // 1: to the host
// Features register bits of the PACKET command.
static constexpr uint8_t FEAT_DMA = 0x01;
static constexpr uint32_t PACKET_SIZE = 12;
} // namespace ata::atapi

// ===================== SCSI Command Codes ==================================
namespace ata::scsi {
static constexpr uint8_t TEST_UNIT_READY = 0x00;
static constexpr uint8_t REQUEST_SENSE   = 0x03;
static constexpr uint8_t INQUIRY         = 0x12;
static constexpr uint8_t START_STOP_UNIT = 0x1B;
static constexpr uint8_t PREVENT_ALLOW   = 0x1E;   // PREVENT ALLOW MEDIUM REMOVAL
static constexpr uint8_t READ_CAPACITY   = 0x25;
static constexpr uint8_t READ_10         = 0x28;
static constexpr uint8_t SEEK_10         = 0x2B;
static constexpr uint8_t MODE_SELECT_10  = 0x55;
static constexpr uint8_t MODE_SENSE_10   = 0x5A;
static constexpr uint8_t READ_12         = 0xA8;
static constexpr uint8_t READ_DVD_STRUCTURE = 0xAD;
// INQUIRY response device types
static constexpr uint8_t INQ_TYPE_CDROM  = 0x05;
static constexpr uint8_t INQ_REMOVABLE   = 0x80;
// Sense keys (X_: windows.h-safe names).
static constexpr uint8_t X_SENSE_NONE            = 0x00;
static constexpr uint8_t X_SENSE_NOT_READY       = 0x02;
static constexpr uint8_t X_SENSE_ILLEGAL_REQUEST = 0x05;
static constexpr uint8_t X_SENSE_UNIT_ATTENTION  = 0x06;
// Additional sense codes.
static constexpr uint8_t ASC_INVALID_OPCODE       = 0x20;
static constexpr uint8_t ASC_LBA_OUT_OF_RANGE     = 0x21;
static constexpr uint8_t ASC_INVALID_FIELD        = 0x24;   // in the command packet
static constexpr uint8_t ASC_SAVING_NOT_SUPPORTED = 0x39;
static constexpr uint8_t ASC_MEDIUM_NOT_PRESENT   = 0x3A;
static constexpr uint8_t ASC_MEDIUM_CHANGED       = 0x28;   // not ready to ready change, medium may have changed
// Mode pages.
static constexpr uint8_t PAGE_ERROR_RECOVERY = 0x01;
static constexpr uint8_t PAGE_CAPABILITIES   = 0x2A;
static constexpr uint8_t PAGE_XBOX_SECURITY  = 0x3E;   // DVDX2 authentication page
static constexpr uint8_t PAGE_ALL            = 0x3F;
} // namespace ata::scsi

// ===================== Bus Master DMA Offsets ==============================
// PCI BAR4 offsets for primary (0x00-0x07) and secondary (0x08-0x0F) channels.
// Each channel has 3 regs at offsets +0, +2, +4 (command, status, PRDT addr).

namespace ata::bm {
static constexpr uint32_t CMD        = 0x00; // Bus Master command (bit 0 = start/stop, bit 3 = write)
static constexpr uint32_t STATUS     = 0x02; // Bus Master status (W1C bits 1,2; bit 0=active)
static constexpr uint32_t PRDT_ADDR  = 0x04; // Physical Region Descriptor Table base (32-bit)

// Command bits
static constexpr uint8_t  CMD_START  = 0x01; // start DMA transfer
static constexpr uint8_t  CMD_WRITE  = 0x08; // direction: 1=device→memory

// Status bits
static constexpr uint8_t  STAT_ACTIVE   = 0x01; // DMA transfer active
static constexpr uint8_t  STAT_ERROR    = 0x02; // DMA error (W1C)
static constexpr uint8_t  STAT_IRQ      = 0x04; // interrupt (W1C)
static constexpr uint8_t  STAT_DMA0_CAP = 0x20; // drive 0 DMA capable
static constexpr uint8_t  STAT_DMA1_CAP = 0x40; // drive 1 DMA capable

// Physical region descriptor: dword 0 = buffer address, dword 1 = byte
// count (bits 15:0, 0 = 64 KB) and end of table (bit 31).
static constexpr uint32_t PRD_EOT    = 0x80000000u;
} // namespace ata::bm

// =========================== IDE Bus =======================================
// What the two devices of a channel share: the selected device (the DEV bit
// every device latches from the device register), INTRQ, and the bus master.

struct AtaDevice;

struct AtaBus {
    AtaDevice* dev[2] = {nullptr, nullptr};
    uint8_t  sel = 0;              // selected device (device register DEV bit)

    // Guest RAM, for bus-master DMA.
    GuestMemory mem;

    // INTRQ: set on every change of the line.
    IrqLine  irq;
    bool     irq_level = false;

    // Bytes the drives move, for the host's activity display (null: not
    // counted).
    enum class Io : uint8_t { HddRead, HddWrite, DvdRead };
    void   (*activity)(void* user, Io what, uint32_t bytes) = nullptr;
    void*    activity_user = nullptr;
    void count(Io what, uint32_t bytes) const { if (activity) activity(activity_user, what, bytes); }

    // DMA bus time: a transfer completes (status, INTRQ, bus master ACTIVE)
    // dma_ticks() device ticks after it starts, on the device clock.  Without
    // a clock it completes at once.
    const uint64_t* clock = nullptr;
    uint64_t (*dma_ticks)(void* user, int device, uint8_t xfer_mode, uint32_t bytes) = nullptr;
    void*    dma_user = nullptr;
    // Before a DMA write lands in guest RAM [pa, pa + size) (a read command's
    // data): pending GPU work that reads those pages runs first, so that the
    // DMA does not overwrite what a queued draw has yet to read
    // (Executor::gpu_flush_before_store).  Runs on the CPU thread, where the
    // controller does.
    void (*gpu_flush)(void* user, uint32_t pa, uint32_t size) = nullptr;
    void*    gpu_flush_user = nullptr;

    // Bus Master DMA state
    uint8_t  bm_cmd     = 0;     // command register
    // Status: the DMA-capable bits (5, 6) are software's and start clear; a
    // console's title reads 00h after the kernel's transfers (Emusyne
    // hardware research, sy_hdd).
    uint8_t  bm_status  = 0;
    uint32_t bm_prdt    = 0;     // PRDT base address

    AtaBus() = default;
    AtaBus(const AtaBus&) = delete;
    AtaBus& operator=(const AtaBus&) = delete;

    inline bool any_present() const;
    inline void update_irq();      // INTRQ from the selected device
};

// =========================== IDE Device ====================================

struct AtaDevice {
    // Task-file register array (indexed by port offset 0-8).
    static constexpr uint32_t REG_COUNT = 9;
    static constexpr uint32_t SECTOR_SIZE = 512;
    static constexpr uint32_t MAX_MULTIPLE = 16;          // IDENTIFY word 47
    // 16383 cylinders x 16 heads x 63 sectors (~8.4 GB): covers the retail
    // partition layout whatever the size of the image behind it.
    static constexpr uint32_t DEFAULT_CAPACITY = 16383u * 16u * 63u;

    uint8_t regs[REG_COUNT] = {
        0x00,   // DATA (not stored here; PIO transfers use a dedicated helper)
        0x01,   // ERROR
        0x01,   // SECT_COUNT
        0x01,   // LBA_LOW
        0x00,   // LBA_MID
        0x00,   // LBA_HIGH
        0x00,   // DEVICE
        ata::status::DRDY_DSC,  // STATUS
        0x00,   // CONTROL
    };
    uint8_t  features   = 0;      // features register (write side of port 1)
    AtaBus*  bus        = nullptr;
    uint8_t  index      = 0;      // 0: master, 1: slave
    bool     present    = false;
    bool     is_atapi   = false;
    alignas(2) uint8_t identify[512] = {};  // accessed as 16-bit ATA words

    // Backing disk image (raw sector image, no header).
    vfs::BlockDisk* disk = nullptr;
    uint8_t* image_data = nullptr;
    uint64_t image_size = 0;
    uint32_t capacity   = DEFAULT_CAPACITY;   // sectors IDENTIFY reports

    // ATAPI disc: image_data / image_size, or a vfs::File (read only) of
    // image_size bytes.  LBA 0 is at image_offset (a full dump's game
    // partition).  xbox_disc: XDVDFS found there.
    static constexpr uint32_t DVD_SECTOR_SIZE = 2048;
    static constexpr uint64_t DUMP_GAME_OFFSET = 0x18300000;   // full disc dumps (video partition first)
    vfs::FilePtr image_file;
    uint64_t   image_offset = 0;
    bool       xbox_disc    = false;

    bool     irq_pending = false;  // this device's interrupt (drives INTRQ when selected)

    // ---- Command / data transfer state ----
    enum class Xfer : uint8_t {
        None,
        AtaRead,     // READ SECTORS / MULTIPLE / DMA
        AtaWrite,    // WRITE SECTORS / MULTIPLE / DMA
        Identify,    // IDENTIFY (PACKET) DEVICE
        Packet,      // ATAPI: receiving the command packet
        AtapiIn,     // ATAPI: data to the host
        AtapiOut,    // ATAPI: data from the host (MODE SELECT)
    };
    Xfer     xfer = Xfer::None;
    bool     dma  = false;        // the data phase goes through the bus master
    alignas(4) uint8_t buf[2048] = {};   // the chunk in flight (a sector, a reply)
    uint32_t buf_pos  = 0;
    uint32_t buf_len  = 0;
    uint64_t total_left = 0;      // bytes of the command's data still to move
    uint32_t drq_left   = 0;      // PIO: bytes left in the current DRQ block
    uint32_t cur_lba    = 0;      // ATA: the sector in buf
    uint32_t sectors_left  = 0;   // ATA: sectors not yet transferred
    uint32_t block_sectors = 1;   // ATA PIO: sectors per DRQ block
    uint8_t  multi_count   = 0;   // SET MULTIPLE MODE (0 = disabled)
    uint8_t  xfer_mode     = 0;   // SET FEATURES transfer mode (0 = default PIO)

    // ATAPI packet command state.
    uint8_t  packet[ata::atapi::PACKET_SIZE] = {};
    uint16_t byte_limit = 0;      // byte count limit given with PACKET
    bool     packet_dma = false;  // PACKET issued with the DMA feature bit
    uint32_t disc_lba     = 0;    // READ: the next disc sector to load
    uint32_t disc_sectors_left = 0;
    uint8_t  sense_key = 0, sense_asc = 0, sense_ascq = 0;   // REQUEST SENSE

    // ---- Helpers ----
    bool selected() const { return bus->sel == index; }

    uint32_t lba28() const {
        return (uint32_t)regs[ata::tf::LBA_LOW] |
               ((uint32_t)regs[ata::tf::LBA_MID]  << 8) |
               ((uint32_t)regs[ata::tf::LBA_HIGH] << 16) |
               ((uint32_t)(regs[ata::tf::DEVICE] & 0x0Fu) << 24);
    }

    void set_lba28(uint32_t lba) {
        regs[ata::tf::LBA_LOW]  = (uint8_t)(lba & 0xFF);
        regs[ata::tf::LBA_MID]  = (uint8_t)((lba >> 8) & 0xFF);
        regs[ata::tf::LBA_HIGH] = (uint8_t)((lba >> 16) & 0xFF);
        regs[ata::tf::DEVICE]   = (regs[ata::tf::DEVICE] & 0xF0) |
                                 (uint8_t)((lba >> 24) & 0x0F);
    }

    void set_status(uint8_t s) { regs[ata::tf::STAT_CMD] = s; }

    // The power-on / reset signature.
    void set_signature() {
        regs[ata::tf::SECT_COUNT] = 0x01;
        regs[ata::tf::LBA_LOW]    = 0x01;
        regs[ata::tf::LBA_MID]    = is_atapi ? ata::atapi::SIGNATURE_MID : 0x00;
        regs[ata::tf::LBA_HIGH]   = is_atapi ? ata::atapi::SIGNATURE_HIGH : 0x00;
        regs[ata::tf::DEVICE]    &= ata::dev::DEV;    // the selection stays
    }

    // ---- Interrupts ----
    bool drives_irq() const { return present && irq_pending && !(regs[ata::tf::ALT_CTL] & ata::ctl::NIEN); }
    void raise_irq() {
        irq_pending = true;
        if (selected() && !(regs[ata::tf::ALT_CTL] & ata::ctl::NIEN))
            bus->bm_status |= ata::bm::STAT_IRQ;
        bus->update_irq();
    }
    void clear_irq() {
        irq_pending = false;
        bus->update_irq();
    }

    // ---- Command completion ----
    void end_transfer() {
        xfer = Xfer::None;
        dma = false;
        buf_pos = buf_len = 0;
        total_left = 0;
        drq_left = 0;
        sectors_left = 0;
    }
    void abort_cmd(uint8_t err = ata::err::ABRT) {
        end_transfer();
        regs[ata::tf::ERR_FEAT] = err;
        set_status(ata::status::DRDY_DSC_ERR);
        raise_irq();
    }
    void complete_nodata() {
        end_transfer();
        regs[ata::tf::ERR_FEAT] = 0;
        set_status(ata::status::DRDY_DSC);
        raise_irq();
    }

    // ---- Backing store ----
    bool media_read(uint64_t off, void* dst, uint32_t n) const {
        if (off > image_size || n > image_size - off) return false;
        if (disk) return disk->read_exact(off, dst, n);
        if (image_data) {
            memcpy(dst, image_data + off, n);
            return true;
        }
        if (image_file) return image_file->read_exact(off, dst, n);
        return false;
    }

    // ---- ATAPI disc ----
    // A disc the drive can read: one inserted and the tray closed.
    bool disc_inserted() const { return image_data || image_file != nullptr; }
    bool media_present() const { return disc_inserted() && !tray_open; }
    // The tray (the SMC moves it): open, no medium; closed again with a
    // disc, the next command that needs the medium reports the change
    // once (UNIT ATTENTION, medium may have changed).
    bool tray_open = false;
    bool medium_changed = false;
    void set_tray(bool open) {
        if (open == tray_open) return;
        tray_open = open;
        if (!open && disc_inserted()) {
            medium_changed = true;
            dvd_mech.disc_changed(xbox_disc);   // it spins up before the first read
        }
    }
    uint32_t disc_sectors() const {
        if (!media_present() || image_size <= image_offset) return 0;
        const uint64_t n = (image_size - image_offset) / DVD_SECTOR_SIZE;
        return n > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)n;
    }
    // XDVDFS volume descriptor ("MICROSOFT*XBOX*MEDIA") at sector 32 of the
    // partition at `base`.
    bool has_xdvdfs(uint64_t base) const {
        char magic[20];
        const uint64_t at = base + 32ull * DVD_SECTOR_SIZE;
        if (!media_read(at, magic, sizeof magic)) return false;
        return memcmp(magic, "MICROSOFT*XBOX*MEDIA", sizeof magic) == 0;
    }
    void detect_disc() {
        image_offset = 0;
        if (!has_xdvdfs(0) && has_xdvdfs(DUMP_GAME_OFFSET)) image_offset = DUMP_GAME_OFFSET;
        xbox_disc = has_xdvdfs(image_offset);
        dvd_mech.xbox_disc = xbox_disc;
    }
    // Insert a disc image held in memory (not owned).
    void attach_disc(uint8_t* data, uint64_t size) {
        close_disc();
        image_data = data;
        image_size = size;
        detect_disc();
    }
    // Insert a disc image.
    void insert_disc(vfs::FilePtr image) {
        close_disc();
        if (!image) return;
        image_size = image->size();
        image_file = std::move(image);
        detect_disc();
    }
    // Eject: no disc.
    void close_disc() {
        image_file.reset();
        image_data = nullptr;
        image_size = 0;
        image_offset = 0;
        xbox_disc = false;
    }
    void media_write(uint64_t off, const void* src, uint32_t n) {
        if (disk) disk->write(off, src, n);
        else if (image_data && off <= image_size && n <= image_size - off)
            memcpy(image_data + off, src, n);
    }

    // ATA sectors.  False: beyond the reported capacity (IDNF).
    bool ata_load(uint32_t lba) {
        if (lba >= capacity) return false;
        if (!media_read((uint64_t)lba * SECTOR_SIZE, buf, SECTOR_SIZE))
            memset(buf, 0, SECTOR_SIZE);
        bus->count(AtaBus::Io::HddRead, SECTOR_SIZE);
        buf_pos = 0;
        buf_len = SECTOR_SIZE;
        return true;
    }
    bool ata_store(uint32_t lba) {
        if (lba >= capacity) return false;
        media_write((uint64_t)lba * SECTOR_SIZE, buf, SECTOR_SIZE);
        bus->count(AtaBus::Io::HddWrite, SECTOR_SIZE);
        return true;
    }

    // ---- ATA data commands ----
    uint32_t sector_count() const {
        return regs[ata::tf::SECT_COUNT] ? regs[ata::tf::SECT_COUNT] : 256u;
    }

    // The next PIO DRQ block of an ATA transfer.
    void ata_begin_block() {
        const uint32_t n = sectors_left < block_sectors ? sectors_left : block_sectors;
        drq_left = n * SECTOR_SIZE;
        set_status(ata::status::DRDY_DSC_DRQ);
    }

    // ---- Mechanics (accurate IDE timing; drive_mechanics.hpp) ----
    // When `mech_model` is set a read takes the drive's positioning and
    // media time: the hard disk's (HddMechanics) or the DVD drive's
    // (DvdMechanics), the same models the HLE kernel's file I/O uses.
    bool     mech_model = false;
    uint64_t mech_ready_at = 0;              // device time the read's data is in
    HddMechanics hdd_mech;
    DvdMechanics dvd_mech;
    bool     pio_pending = false;            // a PIO read's first block waits for the media
    uint64_t pio_due = 0;

    void ata_start_read(uint32_t block, bool use_dma) {
        const uint32_t count = sector_count();
        cur_lba = lba28();
        if (!ata_load(cur_lba)) { abort_cmd(ata::err::IDNF); return; }
        xfer = Xfer::AtaRead;
        dma = use_dma;
        sectors_left = count;
        block_sectors = block;
        total_left = (uint64_t)count * SECTOR_SIZE;
        regs[ata::tf::ERR_FEAT] = 0;
        const bool mech = mech_model && bus->clock;
        if (dma) {
            mech_ready_at = mech ? *bus->clock + hdd_mech.read_ticks(cur_lba, count, capacity) : 0;
            set_status(ata::status::DRDY_DSC_DRQ);
            try_dma();
        } else if (mech) {
            // The first block's DRQ when its sectors are in; the rest of the
            // read streams into the buffer meanwhile.
            const uint64_t all = hdd_mech.read_ticks(cur_lba, count, capacity);
            const uint64_t media_rest = hdd_mech.media_ticks(count > block ? count - block : 0);
            pio_due = *bus->clock + (all > media_rest ? all - media_rest : 1);
            pio_pending = true;
            set_status(ata::status::BSY);
        } else {
            ata_begin_block();
            raise_irq();                   // data-in: INTRQ with each block's DRQ
        }
    }

    void ata_start_write(uint32_t block, bool use_dma) {
        const uint32_t count = sector_count();
        cur_lba = lba28();
        if (cur_lba >= capacity) { abort_cmd(ata::err::IDNF); return; }
        xfer = Xfer::AtaWrite;
        dma = use_dma;
        if (mech_model) hdd_mech.wrote(cur_lba, count);   // into the write cache
        sectors_left = count;
        block_sectors = block;
        total_left = (uint64_t)count * SECTOR_SIZE;
        buf_pos = 0;
        buf_len = SECTOR_SIZE;
        regs[ata::tf::ERR_FEAT] = 0;
        if (dma) {
            set_status(ata::status::DRDY_DSC_DRQ);
            try_dma();
        } else {
            ata_begin_block();             // data-out: no INTRQ for the first block
        }
    }

    void start_identify() {
        memcpy(buf, identify, SECTOR_SIZE);
        xfer = Xfer::Identify;
        buf_pos = 0;
        buf_len = SECTOR_SIZE;
        total_left = SECTOR_SIZE;
        drq_left = SECTOR_SIZE;
        regs[ata::tf::ERR_FEAT] = 0;
        set_status(ata::status::DRDY_DSC_DRQ);
        raise_irq();
    }

    // IDENTIFY words that follow SET MULTIPLE MODE / SET FEATURES.
    void refresh_identify() {
        auto* w = reinterpret_cast<uint16_t*>(identify);
        if (is_atapi) {   // Ultra DMA 0-2, multiword DMA 0-2 (init_dvd_identify)
            w[63] = (uint16_t)(0x0007 | ((xfer_mode & 0xF8) == 0x20 ? (0x0100 << (xfer_mode & 7)) : 0));
            w[88] = (uint16_t)(0x0007 | ((xfer_mode & 0xF8) == 0x40 ? (0x0100 << (xfer_mode & 7)) : 0));
            return;
        }
        w[57] = (uint16_t)(capacity & 0xFFFF);
        w[58] = (uint16_t)(capacity >> 16);
        w[59] = multi_count ? (uint16_t)(0x0100 | multi_count) : 0;
        w[60] = (uint16_t)(capacity & 0xFFFF);
        w[61] = (uint16_t)(capacity >> 16);
        w[63] = (uint16_t)(0x0007 | ((xfer_mode & 0xF8) == 0x20 ? (0x0100 << (xfer_mode & 7)) : 0));
        w[88] = (uint16_t)(0x003F | ((xfer_mode & 0xF8) == 0x40 ? (0x0100 << (xfer_mode & 7)) : 0));
    }

    // A chunk (buf) was consumed by the host (data-in).  False: the command
    // ended with an error.
    bool chunk_done_in() {
        switch (xfer) {
        case Xfer::AtaRead:
            --sectors_left;
            --regs[ata::tf::SECT_COUNT];
            if (sectors_left) {
                set_lba28(++cur_lba);
                if (!ata_load(cur_lba)) { abort_cmd(ata::err::IDNF); return false; }
            }
            return true;
        case Xfer::AtapiIn:
            if (total_left && disc_sectors_left) atapi_load_sector();
            return true;
        default:
            return true;
        }
    }

    // A chunk (buf) was filled by the host (data-out).
    bool chunk_done_out() {
        switch (xfer) {
        case Xfer::AtaWrite:
            if (!ata_store(cur_lba)) { abort_cmd(ata::err::IDNF); return false; }
            --sectors_left;
            --regs[ata::tf::SECT_COUNT];
            if (sectors_left) {
                if (cur_lba + 1 >= capacity) { abort_cmd(ata::err::IDNF); return false; }
                set_lba28(++cur_lba);
                buf_pos = 0;
            }
            return true;
        case Xfer::AtapiOut:
            buf_pos = 0;                   // a parameter list beyond buf: dropped
            return true;
        default:
            return true;
        }
    }

    // A PIO DRQ block ended.
    void block_done_in() {
        switch (xfer) {
        case Xfer::AtaRead:
            if (sectors_left) { ata_begin_block(); raise_irq(); }
            else { end_transfer(); set_status(ata::status::DRDY_DSC); }   // no INTRQ after the last block
            break;
        case Xfer::AtapiIn:
            if (total_left) atapi_begin_block(true);
            else atapi_complete();
            break;
        default:
            end_transfer();
            set_status(ata::status::DRDY_DSC);
            break;
        }
    }
    void block_done_out() {
        switch (xfer) {
        case Xfer::AtaWrite:
            if (sectors_left) { ata_begin_block(); raise_irq(); }
            else { end_transfer(); set_status(ata::status::DRDY_DSC); raise_irq(); }
            break;
        case Xfer::Packet:
            atapi_execute();
            break;
        case Xfer::AtapiOut:
            if (total_left) atapi_begin_block(false);
            else atapi_complete();         // MODE SELECT parameters: taken, not used
            break;
        default:
            end_transfer();
            set_status(ata::status::DRDY_DSC);
            break;
        }
    }

    bool xfer_in() const { return xfer == Xfer::AtaRead || xfer == Xfer::Identify || xfer == Xfer::AtapiIn; }
    bool xfer_out() const { return xfer == Xfer::AtaWrite || xfer == Xfer::Packet || xfer == Xfer::AtapiOut; }

    // ---- PIO data port ----
    uint16_t data_read16() {
        if (!xfer_in() || dma || drq_left == 0) return 0;
        uint16_t w = 0;
        if (buf_pos < buf_len) w = buf[buf_pos];
        if (buf_pos + 1 < buf_len) w |= (uint16_t)(buf[buf_pos + 1] << 8);
        buf_pos += 2;
        total_left -= total_left < 2 ? total_left : 2;
        drq_left -= drq_left < 2 ? drq_left : 2;
        if (buf_pos >= buf_len && !chunk_done_in()) return w;
        if (drq_left == 0) block_done_in();
        return w;
    }

    void data_write16(uint16_t w) {
        if (!xfer_out() || dma || drq_left == 0) return;
        if (buf_pos + 1 < sizeof buf) {
            buf[buf_pos]     = (uint8_t)(w & 0xFF);
            buf[buf_pos + 1] = (uint8_t)(w >> 8);
        }
        buf_pos += 2;
        total_left -= total_left < 2 ? total_left : 2;
        drq_left -= drq_left < 2 ? drq_left : 2;
        if (buf_pos >= buf_len && !chunk_done_out()) return;
        if (drq_left == 0) block_done_out();
    }

    // ---- Bus-master DMA ----
    // A transfer moved its data and waits for its bus time (AtaBus::dma_ticks).
    bool     dma_busy = false;
    uint64_t dma_due = 0;
    bool     dma_clear_active = false;

    void try_dma() {
        if (dma && !dma_busy && xfer != Xfer::None && (bus->bm_cmd & ata::bm::CMD_START)) run_dma();
    }

    // The device clock reached `now`: a transfer whose bus time is up ends.
    void dma_tick(uint64_t now) {
        if (dma_busy && now >= dma_due) {
            dma_busy = false;
            finish_dma(dma_clear_active);
        }
        if (pio_pending && now >= pio_due) {            // a PIO read's data is in
            pio_pending = false;
            if (xfer == Xfer::AtapiIn) {
                atapi_begin_block(true);                // raises INTRQ
            } else {
                ata_begin_block();
                raise_irq();
            }
        }
    }

    void finish_dma(bool clear_active) {
        if (clear_active) bus->bm_status &= (uint8_t)~ata::bm::STAT_ACTIVE;
        if (xfer == Xfer::AtapiIn || xfer == Xfer::AtapiOut) {
            atapi_complete();
        } else {
            end_transfer();
            regs[ata::tf::ERR_FEAT] = 0;
            set_status(ata::status::DRDY_DSC);
            raise_irq();
        }
    }

    void run_dma() {
        const bool in = xfer_in();
        uint8_t* const ram = bus->mem.base;
        const uint32_t ram_size = bus->mem.size;
        uint8_t& bm_status = bus->bm_status;
        bm_status |= ata::bm::STAT_ACTIVE;
        uint32_t prd = bus->bm_prdt;
        bool eot = false, fault = false;
        uint32_t cnt = 0;                  // bytes left in the current region
        uint32_t moved = 0;                // bytes transferred
        while (!eot && xfer != Xfer::None && total_left) {
            if (!ram || ram_size < 8 || prd > ram_size - 8) { fault = true; break; }
            uint32_t addr, ctl;
            memcpy(&addr, ram + prd, 4);
            memcpy(&ctl, ram + prd + 4, 4);
            prd += 8;
            addr &= ~1u;
            cnt = (ctl & 0xFFFF) ? (ctl & 0xFFFE) : 0x10000;
            eot = (ctl & ata::bm::PRD_EOT) != 0;
            while (cnt && total_left && xfer != Xfer::None) {
                uint32_t n = buf_len - buf_pos;
                if (n > cnt) n = cnt;
                if (n > total_left) n = (uint32_t)total_left;
                if (addr >= ram_size || n > ram_size - addr) { fault = true; break; }
                if (in) {
                    // (a read command: the data lands in guest RAM now)
                    if (bus->gpu_flush) bus->gpu_flush(bus->gpu_flush_user, addr, n);
                    memcpy(ram + addr, buf + buf_pos, n);
                } else    memcpy(buf + buf_pos, ram + addr, n);
                addr += n; cnt -= n; buf_pos += n; total_left -= n; moved += n;
                if (buf_pos >= buf_len && !(in ? chunk_done_in() : chunk_done_out())) break;
            }
            if (fault) break;
        }
        if (fault) {
            bm_status = (uint8_t)((bm_status | ata::bm::STAT_ERROR) & ~ata::bm::STAT_ACTIVE);
            abort_cmd(ata::err::ABRT);
            return;
        }
        if (xfer == Xfer::None) {          // the device ended it with an error
            bm_status &= (uint8_t)~ata::bm::STAT_ACTIVE;
            return;
        }
        if (total_left) {                  // the table ran out first: stalled
            bm_status &= (uint8_t)~ata::bm::STAT_ACTIVE;
            return;
        }
        // Done.  ACTIVE stays set when the table describes more than was
        // transferred (Intel PIIX semantics: interrupt with active).  The
        // data is in place; the drive stays busy for the bus time.
        const bool clear_active = eot && cnt == 0;
        if (bus->clock && bus->dma_ticks) {
            const uint64_t t = bus->dma_ticks(bus->dma_user, index, xfer_mode, moved);
            dma_busy = true;
            dma_due = *bus->clock + (t ? t : 1);
            if (mech_ready_at > dma_due) dma_due = mech_ready_at;   // a read: the media's pace
            mech_ready_at = 0;
            dma_clear_active = clear_active;
            set_status(ata::status::BSY);
            return;
        }
        finish_dma(clear_active);
    }

    // ---- ATAPI ----
    // Interrupt reason and byte count of the next PIO DRQ block.
    void atapi_begin_block(bool in) {
        uint32_t limit = byte_limit;
        if (limit == 0 || limit == 0xFFFF) limit = 0xFFFE;
        limit &= ~1u;
        const uint32_t n = total_left < limit ? (uint32_t)total_left : limit;
        regs[ata::tf::LBA_MID]  = (uint8_t)(n & 0xFF);
        regs[ata::tf::LBA_HIGH] = (uint8_t)(n >> 8);
        regs[ata::tf::SECT_COUNT] = in ? ata::atapi::IR_IO : 0;
        drq_left = (n + 1) & ~1u;
        set_status(ata::status::DRDY_DSC_DRQ);
        raise_irq();
    }

    void atapi_complete() {
        end_transfer();
        sense_key = sense_asc = sense_ascq = 0;
        regs[ata::tf::ERR_FEAT] = 0;
        regs[ata::tf::SECT_COUNT] = ata::atapi::IR_IO | ata::atapi::IR_COD;
        set_status(ata::status::DRDY_DSC);
        raise_irq();
    }

    // CHECK CONDITION: the sense key in the error register, the details
    // for REQUEST SENSE.
    void atapi_check_condition(uint8_t key, uint8_t asc, uint8_t ascq = 0) {
        end_transfer();
        sense_key = key;
        sense_asc = asc;
        sense_ascq = ascq;
        regs[ata::tf::ERR_FEAT] = (uint8_t)(key << 4);
        regs[ata::tf::SECT_COUNT] = ata::atapi::IR_IO | ata::atapi::IR_COD;
        set_status(ata::status::DRDY_DSC_ERR);
        raise_irq();
    }

    // The data phase of the current packet command: total_left bytes, the
    // first chunk in buf (data in).
    void atapi_start_data(bool in) {
        dma = packet_dma;
        if (dma) {
            regs[ata::tf::SECT_COUNT] = in ? ata::atapi::IR_IO : 0;
            set_status(ata::status::DRDY_DSC_DRQ);
            try_dma();
        } else {
            atapi_begin_block(in);
        }
    }

    // Start the data-in phase of a reply in buf[0, len), cut to `alloc`.
    void atapi_reply(uint32_t len, uint32_t alloc) {
        const uint32_t n = len < alloc ? len : alloc;
        if (n == 0) { atapi_complete(); return; }
        xfer = Xfer::AtapiIn;
        buf_pos = 0;
        buf_len = n;
        total_left = n;
        disc_sectors_left = 0;
        atapi_start_data(true);
    }

    void atapi_load_sector() {
        if (!media_read(image_offset + (uint64_t)disc_lba * DVD_SECTOR_SIZE, buf, DVD_SECTOR_SIZE))
            memset(buf, 0, DVD_SECTOR_SIZE);
        bus->count(AtaBus::Io::DvdRead, DVD_SECTOR_SIZE);
        ++disc_lba;
        --disc_sectors_left;
        buf_pos = 0;
        buf_len = DVD_SECTOR_SIZE;
    }

    bool atapi_need_media() {
        if (!media_present()) {
            // Tray open: ASCQ 2 (MMC "medium not present - tray open").
            atapi_check_condition(ata::scsi::X_SENSE_NOT_READY, ata::scsi::ASC_MEDIUM_NOT_PRESENT, tray_open ? 0x02 : 0x01);
            return false;
        }
        if (medium_changed) {
            medium_changed = false;
            atapi_check_condition(ata::scsi::X_SENSE_UNIT_ATTENTION, ata::scsi::ASC_MEDIUM_CHANGED);
            return false;
        }
        return true;
    }

    void atapi_read(uint32_t lba, uint32_t count) {
        if (!atapi_need_media()) return;
        if (lba > disc_sectors() || count > disc_sectors() - lba) {
            atapi_check_condition(ata::scsi::X_SENSE_ILLEGAL_REQUEST, ata::scsi::ASC_LBA_OUT_OF_RANGE);
            return;
        }
        if (count == 0) { atapi_complete(); return; }
        xfer = Xfer::AtapiIn;
        disc_lba = lba;
        disc_sectors_left = count;
        total_left = (uint64_t)count * DVD_SECTOR_SIZE;
        atapi_load_sector();
        if (mech_model && bus->clock) {
            // The drive's positioning and media time (DvdMechanics): a DMA
            // read ends no sooner (run_dma); a PIO read's first DRQ block
            // waits for the whole read (the drive's buffer filling while
            // the host takes blocks is not modelled).
            mech_ready_at = dvd_mech.read(lba, count, *bus->clock);
            if (!packet_dma) {
                dma = false;
                pio_due = mech_ready_at;
                mech_ready_at = 0;
                pio_pending = true;
                regs[ata::tf::SECT_COUNT] = ata::atapi::IR_IO;
                set_status(ata::status::BSY);
                return;
            }
        }
        atapi_start_data(true);
    }

    // A mode page at dst; its length, 0 if not supported.  `changeable`:
    // the mask of changeable parameters (none).
    uint32_t mode_page(uint8_t code, uint8_t* dst, bool changeable) const {
        uint32_t len = 0;
        switch (code) {
        case ata::scsi::PAGE_ERROR_RECOVERY:
            len = 12;
            memset(dst, 0, len);
            if (!changeable) dst[3] = 5;                 // read retry count
            break;
        case ata::scsi::PAGE_CAPABILITIES:
            len = 22;
            memset(dst, 0, len);
            if (!changeable) {
                dst[2] = 0x08 | 0x01;                    // reads DVD-ROM, CD-R
                dst[4] = 0x01;                           // audio play
                dst[6] = (1 << 5) | (1 << 3) | 0x01;     // tray, eject, lock
                dst[8] = 0x02; dst[9] = 0xC0;            // max speed (KB/s)
                dst[12] = 0x02; dst[13] = 0x00;          // buffer (KB)
                dst[14] = 0x02; dst[15] = 0xC0;          // current speed
            }
            break;
        case ata::scsi::PAGE_XBOX_SECURITY:
            // DVDX2 authentication page: partition area, CDF valid and
            // authenticated, as the drive reports after authenticating an
            // Xbox game disc.  Not an Xbox disc: no CDF.
            len = 20;
            memset(dst, 0, len);
            if (!changeable && xbox_disc) dst[2] = dst[3] = dst[4] = 1;
            break;
        default:
            return 0;
        }
        dst[0] = code;
        dst[1] = (uint8_t)(len - 2);
        return len;
    }

    void atapi_mode_sense() {
        const uint8_t pc   = packet[2] >> 6;
        const uint8_t code = packet[2] & 0x3F;
        const uint32_t alloc = (uint32_t)(packet[7] << 8 | packet[8]);
        if (pc == 3) {
            atapi_check_condition(ata::scsi::X_SENSE_ILLEGAL_REQUEST, ata::scsi::ASC_SAVING_NOT_SUPPORTED);
            return;
        }
        memset(buf, 0, 8);                       // mode parameter header (10)
        uint32_t len = 8;
        if (code == ata::scsi::PAGE_ALL) {
            for (uint8_t c : {ata::scsi::PAGE_ERROR_RECOVERY, ata::scsi::PAGE_CAPABILITIES, ata::scsi::PAGE_XBOX_SECURITY})
                len += mode_page(c, buf + len, pc == 1);
        } else {
            const uint32_t n = mode_page(code, buf + len, pc == 1);
            if (!n) {
                atapi_check_condition(ata::scsi::X_SENSE_ILLEGAL_REQUEST, ata::scsi::ASC_INVALID_FIELD);
                return;
            }
            len += n;
        }
        buf[0] = (uint8_t)((len - 2) >> 8);
        buf[1] = (uint8_t)(len - 2);
        atapi_reply(len, alloc);
    }

    void start_packet() {
        byte_limit = (uint16_t)(regs[ata::tf::LBA_MID] | (regs[ata::tf::LBA_HIGH] << 8));
        packet_dma = (features & ata::atapi::FEAT_DMA) != 0;
        memset(packet, 0, sizeof packet);
        xfer = Xfer::Packet;
        buf_pos = 0;
        buf_len = ata::atapi::PACKET_SIZE;
        total_left = ata::atapi::PACKET_SIZE;
        drq_left = ata::atapi::PACKET_SIZE;
        regs[ata::tf::ERR_FEAT] = 0;
        regs[ata::tf::SECT_COUNT] = ata::atapi::IR_COD;
        set_status(ata::status::DRDY_DSC_DRQ);   // no INTRQ: IDENTIFY word 0 DRQ type 00
    }

    static uint32_t be32(const uint8_t* p) {
        return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
    }

    void atapi_execute() {
        memcpy(packet, buf, sizeof packet);
        end_transfer();
        switch (packet[0]) {
        case ata::scsi::TEST_UNIT_READY:
            if (atapi_need_media()) atapi_complete();
            break;
        case ata::scsi::REQUEST_SENSE:
            memset(buf, 0, 18);
            buf[0]  = 0x70;                      // current error, fixed format
            buf[2]  = sense_key;
            buf[7]  = 10;                        // additional length
            buf[12] = sense_asc;
            buf[13] = sense_ascq;
            sense_key = sense_asc = sense_ascq = 0;
            atapi_reply(18, packet[4]);
            break;
        case ata::scsi::INQUIRY: {
            memset(buf, 0, 36);
            buf[0] = ata::scsi::INQ_TYPE_CDROM;
            buf[1] = ata::scsi::INQ_REMOVABLE;
            buf[2] = 0x00;  // version
            buf[3] = 0x21;  // ATAPI version 2, response format 1
            buf[4] = 31;    // additional length
            memcpy(buf + 8,  "XBOX    ", 8);  // vendor
            memcpy(buf + 16, "DVD             ", 16); // product
            memcpy(buf + 32, "1.00", 4);     // revision
            atapi_reply(36, packet[4]);
            break;
        }
        case ata::scsi::START_STOP_UNIT:
        case ata::scsi::PREVENT_ALLOW:
            atapi_complete();
            break;
        case ata::scsi::READ_CAPACITY: {
            if (!atapi_need_media()) break;
            const uint32_t n = disc_sectors();
            const uint32_t last = n ? n - 1 : 0;
            const uint8_t reply[8] = {(uint8_t)(last >> 24), (uint8_t)(last >> 16), (uint8_t)(last >> 8), (uint8_t)last,
                                      0, 0, (uint8_t)(DVD_SECTOR_SIZE >> 8), 0};
            memcpy(buf, reply, sizeof reply);
            atapi_reply(8, 8);
            break;
        }
        case ata::scsi::READ_10:
            atapi_read(be32(packet + 2), (uint32_t)(packet[7] << 8 | packet[8]));
            break;
        case ata::scsi::READ_12:
            atapi_read(be32(packet + 2), be32(packet + 6));
            break;
        case ata::scsi::SEEK_10:
            if (!atapi_need_media()) break;
            if (be32(packet + 2) >= disc_sectors()) {
                atapi_check_condition(ata::scsi::X_SENSE_ILLEGAL_REQUEST, ata::scsi::ASC_LBA_OUT_OF_RANGE);
                break;
            }
            atapi_complete();
            break;
        case ata::scsi::MODE_SENSE_10:
            atapi_mode_sense();
            break;
        case ata::scsi::READ_DVD_STRUCTURE:
            // An MMC command of every DVD drive.  Its structures (physical
            // format information, the disc's security sector) are per-disc
            // data that the disc images do not carry, so each format is
            // refused as a field the drive cannot answer.
            if (atapi_need_media())
                atapi_check_condition(ata::scsi::X_SENSE_ILLEGAL_REQUEST, ata::scsi::ASC_INVALID_FIELD);
            break;
        case ata::scsi::MODE_SELECT_10: {
            const uint32_t n = (uint32_t)(packet[7] << 8 | packet[8]);
            if (n == 0) { atapi_complete(); break; }
            xfer = Xfer::AtapiOut;
            buf_pos = 0;
            buf_len = n < sizeof buf ? (n + 1) & ~1u : (uint32_t)sizeof buf;
            total_left = n;
            atapi_start_data(false);
            break;
        }
        default:
            atapi_check_condition(ata::scsi::X_SENSE_ILLEGAL_REQUEST, ata::scsi::ASC_INVALID_OPCODE);
            break;
        }
    }

    // ---- Command register ----
    // A command for this (selected) device; EXECUTE DEVICE DIAGNOSTIC is
    // AtaBus-wide (ide_diagnostic).
    void command(uint8_t cmd) {
        clear_irq();
        if (is_atapi) { atapi_command(cmd); return; }
        using namespace ata::cmd;
        switch (cmd) {
        case READ_SECTORS: case READ_SECTORS_NR:
            ata_start_read(1, false);
            break;
        case WRITE_SECTORS: case WRITE_SECTORS_NR:
            ata_start_write(1, false);
            break;
        case READ_MULTIPLE:
            if (!multi_count) { abort_cmd(); break; }
            ata_start_read(multi_count, false);
            break;
        case WRITE_MULTIPLE:
            if (!multi_count) { abort_cmd(); break; }
            ata_start_write(multi_count, false);
            break;
        case READ_DMA: case READ_DMA_NR:
            ata_start_read(1, true);
            break;
        case WRITE_DMA: case WRITE_DMA_NR:
            ata_start_write(1, true);
            break;
        case SET_MULTIPLE: {
            const uint8_t n = regs[ata::tf::SECT_COUNT];
            if (n > MAX_MULTIPLE || (n & (n - 1))) { abort_cmd(); break; }
            multi_count = n;
            refresh_identify();
            complete_nodata();
            break;
        }
        case READ_VERIFY: case READ_VERIFY_NR: {
            const uint32_t count = sector_count();
            const uint32_t lba = lba28();
            if (lba >= capacity || count > capacity - lba) {
                set_lba28(lba < capacity ? capacity - 1 : lba);
                abort_cmd(ata::err::IDNF);
                break;
            }
            set_lba28(lba + count - 1);
            regs[ata::tf::SECT_COUNT] = 0;
            complete_nodata();
            break;
        }
        case SEEK_CMD:
            if (lba28() >= capacity) { abort_cmd(ata::err::IDNF); break; }
            complete_nodata();
            break;
        case IDENTIFY_DEVICE:
            start_identify();
            break;
        case SET_FEATURES:
            if (features == ata::feat::SET_TRANSFER_MODE) {
                xfer_mode = regs[ata::tf::SECT_COUNT];
                refresh_identify();
            }
            complete_nodata();
            break;
        case CHECK_POWER_MODE:
            regs[ata::tf::SECT_COUNT] = 0xFF;   // active or idle
            complete_nodata();
            break;
        case FLUSH_CACHE:
            if (disk) disk->flush();
            complete_nodata();
            break;
        case RECALIBRATE: case INIT_DEV_PARAMS:
        case STANDBY_IMMEDIATE: case IDLE_IMMEDIATE: case STANDBY_CMD: case IDLE_CMD: case SLEEP_CMD:
            complete_nodata();
            break;
        default:
            abort_cmd();
            break;
        }
    }

    void atapi_command(uint8_t cmd) {
        using namespace ata::cmd;
        switch (cmd) {
        case PACKET:
            start_packet();
            break;
        case IDENTIFY_PACKET:
            start_identify();
            break;
        case DEVICE_RESET:
            end_transfer();
            set_signature();
            regs[ata::tf::ERR_FEAT] = 0x01;
            set_status(ata::status::DRDY_DSC);  // no INTRQ
            break;
        case SET_FEATURES: case CHECK_POWER_MODE: case IDLE_IMMEDIATE: case STANDBY_IMMEDIATE: case SLEEP_CMD:
            if (cmd == CHECK_POWER_MODE) regs[ata::tf::SECT_COUNT] = 0xFF;
            // The transfer mode (as the hard disk; IDENTIFY PACKET shows it).
            if (cmd == SET_FEATURES && features == ata::feat::SET_TRANSFER_MODE) {
                xfer_mode = regs[ata::tf::SECT_COUNT];
                refresh_identify();
            }
            complete_nodata();
            break;
        default:
            // ATA commands a PACKET device does not take: the signature
            // tells the host what it is talking to.
            set_signature();
            abort_cmd();
            break;
        }
    }

    // EXECUTE DEVICE DIAGNOSTIC / the end of a reset: the signature, the
    // diagnostic code (01h: passed; device 0 also reports device 1, which
    // passes when present) and device 0 selected.
    void diagnostic_done() {
        end_transfer();
        set_signature();
        regs[ata::tf::DEVICE] &= uint8_t(~ata::dev::DEV);
        regs[ata::tf::ERR_FEAT] = 0x01;
        set_status(ata::status::DRDY_DSC);
    }

    // ---- Device control (both devices latch it) ----
    void control(uint8_t v) {
        const uint8_t old = regs[ata::tf::ALT_CTL];
        regs[ata::tf::ALT_CTL] = v;
        if ((v & ata::ctl::SRST) && !(old & ata::ctl::SRST)) {
            // Reset asserted: busy until SRST is cleared.
            dma_busy = false;
            pio_pending = false;
            end_transfer();
            set_status(ata::status::BSY);
            irq_pending = false;
        } else if (!(v & ata::ctl::SRST) && (old & ata::ctl::SRST)) {
            diagnostic_done();
        }
    }
};

// Save states: the task file, the command in flight (its data phase, the
// chunk in the buffer, the bus master's part), the tray, the drive's
// mechanics.  The disk image is the machine's (the key names it): a load
// checks that the device is the same kind.
template<class Ar> void state(Ar& ar, AtaDevice& d) {
    bool present = d.present, atapi = d.is_atapi;
    uint64_t size = d.image_size;
    ar.local(present, atapi, size);
    ar.check(present == d.present && atapi == d.is_atapi && size == d.image_size,
             "an IDE device differs from the state's (present, ATAPI, image size)");
    ar(d.regs, d.features, d.irq_pending, d.xfer, d.dma, d.buf, d.buf_pos, d.buf_len, d.total_left, d.drq_left,
       d.cur_lba, d.sectors_left, d.block_sectors, d.multi_count, d.xfer_mode, d.packet, d.byte_limit, d.packet_dma,
       d.disc_lba, d.disc_sectors_left, d.sense_key, d.sense_asc, d.sense_ascq, d.tray_open, d.medium_changed,
       d.mech_ready_at, d.hdd_mech, d.dvd_mech, d.pio_pending, d.pio_due, d.dma_busy, d.dma_due, d.dma_clear_active);
}

inline bool AtaBus::any_present() const {
    return (dev[0] && dev[0]->present) || (dev[1] && dev[1]->present);
}

inline void AtaBus::update_irq() {
    const AtaDevice* d = dev[sel];
    const bool level = d && d->drives_irq();
    if (level == irq_level) return;
    irq_level = level;
    irq.set(level);
}

} // namespace storage
} // namespace chip
