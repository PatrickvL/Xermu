#pragma once
// lpc_flash.hpp — an LPC flash ROM (the part: lpc_flash_traits.hpp): on
// the Xbox it holds the BIOS image (2BL + kernel init + certificate chain).
// The machine maps it (on the Xbox mirrored over 0xFF000000-0xFFFFFFFF);
// the chip decodes the low bits of the address in a 1 MB window.  256 KB
// images are mirrored 4x within it.

#include "chip/chip_link.hpp"
#include "chip/memory/lpc_flash/lpc_flash_traits.hpp"
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace chip {
inline namespace memory {


// ====================== Flash Command Interface ============================
// SST49LF040-compatible CFI (Common Flash Interface) command sequences.
// The Xbox BIOS flash uses command writes to special addresses for
// chip identification, sector erase, and byte program operations.

namespace lpc_flash::cmd {
static constexpr uint8_t READ_ARRAY  = 0xFF; // return to normal read mode
static constexpr uint8_t READ_ID     = 0x90; // enter ID read mode
static constexpr uint8_t READ_STATUS = 0x70; // read status register
static constexpr uint8_t CLEAR_STATUS= 0x50; // clear status register
static constexpr uint8_t BYTE_PROGRAM= 0x40; // byte program
static constexpr uint8_t ERASE_SETUP = 0x20; // block erase setup
static constexpr uint8_t ERASE_CONFIRM=0xD0; // block erase confirm

// Status register bits
static constexpr uint8_t SR_READY    = 0x80; // device ready (1=ready)
static constexpr uint8_t SR_ERASE_ERR= 0x20; // erase error
static constexpr uint8_t SR_PROG_ERR = 0x10; // program error
} // namespace lpc_flash::cmd

template<class Part>
struct LpcFlash {
    static constexpr ChipInfo INFO = Part::INFO;
    static constexpr uint32_t SIZE = 0x00100000u;   // 1 MB
    uint8_t data[SIZE];

    // Flash command state machine
    uint8_t  mode       = 0;    // 0=read array, 1=ID, 2=status, 3=program, 4=erase
    uint8_t  status_reg = lpc_flash::cmd::SR_READY;  // power-on: ready

    LpcFlash() {
        memset(data, 0xFF, SIZE);
    }

    // Load a BIOS image from a file into the flash region.
    // Supports 256 KB (mirrored 4×) or 1 MB images.
    // Returns true on success.
    bool load_bios(const char* path) {
        FILE* f = fopen(path, "rb");
        if (!f) return false;
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        fseek(f, 0, SEEK_SET);

        if (size == 256 * 1024) {
            // 256 KB image: mirror 4× to fill 1 MB
            if (fread(data, 1, (size_t)size, f) != (size_t)size)
                { fclose(f); return false; }
            memcpy(data + 0x40000, data, 0x40000);
            memcpy(data + 0x80000, data, 0x40000);
            memcpy(data + 0xC0000, data, 0x40000);
        } else if (size == (long)SIZE) {
            // 1 MB image: load directly
            if (fread(data, 1, SIZE, f) != SIZE)
                { fclose(f); return false; }
        } else {
            fclose(f);
            return false;  // unsupported size
        }
        fclose(f);
        return true;
    }

    static uint32_t read(uint32_t pa, unsigned size, void* user) {
        auto* f = static_cast<LpcFlash*>(user);

        // Flash command interface modes
        if (f->mode == 2) {
            // Status register read
            return f->status_reg;
        }
        if (f->mode == 1) {
            // ID mode: manufacturer/device at offsets 0,1
            uint32_t off = pa & (SIZE - 1);
            if ((off & 0xFFFF) == 0) return Part::MFG_ID;
            if ((off & 0xFFFF) == 1) return Part::DEV_ID;
            return 0;
        }

        uint32_t off = pa & (SIZE - 1);
        uint32_t val = 0;
        memcpy(&val, f->data + off, size);
        return val;
    }

    static void write(uint32_t pa, uint32_t val, unsigned /*size*/, void* user) {
        auto* f = static_cast<LpcFlash*>(user);
        uint8_t cmd = (uint8_t)val;

        // If in program mode, the next write is the data byte
        if (f->mode == 3) {
            uint32_t off = pa & (SIZE - 1);
            if (off < SIZE)
                f->data[off] &= cmd;  // flash can only clear bits
            f->status_reg = lpc_flash::cmd::SR_READY;
            f->mode = 0;
            return;
        }

        // If in erase-setup mode, expect confirm
        if (f->mode == 4) {
            if (cmd == lpc_flash::cmd::ERASE_CONFIRM) {
                uint32_t off = pa & (SIZE - 1);
                uint32_t sector_base = off & ~0xFFFu;
                uint32_t sector_end = sector_base + 0x1000;
                if (sector_end <= SIZE)
                    memset(f->data + sector_base, 0xFF, 0x1000);
                f->status_reg = lpc_flash::cmd::SR_READY;
            }
            f->mode = 0;
            return;
        }

        // Command dispatch (mode 0, 1, or 2)
        switch (cmd) {
        case lpc_flash::cmd::READ_ARRAY:   f->mode = 0; return;
        case lpc_flash::cmd::READ_ID:      f->mode = 1; return;
        case lpc_flash::cmd::READ_STATUS:  f->mode = 2; return;
        case lpc_flash::cmd::CLEAR_STATUS:
            f->status_reg = lpc_flash::cmd::SR_READY;
            f->mode = 0;
            return;
        case lpc_flash::cmd::BYTE_PROGRAM: f->mode = 3; return;
        case lpc_flash::cmd::ERASE_SETUP:  f->mode = 4; return;
        default: return;
        }
    }
};

// Save states: the command state machine (the array is the section's: the
// machine's image, or the whole array once written).
template<class Ar, class Part> void state(Ar& ar, LpcFlash<Part>& f) { ar(f.mode, f.status_reg); }

} // namespace memory
} // namespace chip
