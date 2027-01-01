#pragma once
// smbus.hpp — the Xbox's SMBus: the MCPX host controller (mcpx_smbus.hpp)
// with the board's devices behind it: the SMC (0x10), the EEPROM (0x54),
// the ADM1032 temperature sensor (0x4C) and the board's video encoder (one
// of three parts, tv_encoder_traits.hpp).  Any other address (the two
// absent encoders included) does not acknowledge.  The second host
// controller (I/O BAR2 of the SMBus function, 0xC200; the X-codes enable
// it) has no devices (empty_bus).
#include "eeprom.hpp"
#include "xbox_parts.hpp"
#include <cstdint>

namespace systems::inline microsoft::xbox {

// The devices on the Xbox's SMBus (the controller's Bus policy).
struct XboxSmbusDevices {
    // The board's SMBus addresses (7-bit).
    static constexpr uint8_t DEV_SMC       = Pic16lcSmc::ADDRESS;
    static constexpr uint8_t DEV_EEPROM    = 0x54;   // 256-byte configuration EEPROM
    static constexpr uint8_t DEV_CONEXANT  = Cx25871::ADDRESS;
    static constexpr uint8_t DEV_TEMP_SENS = Adm1032::ADDRESS;
    static constexpr uint8_t DEV_FOCUS     = Fs454::ADDRESS;
    static constexpr uint8_t DEV_XCALIBUR  = Xcalibur::ADDRESS;

    Pic16lcSmc smc;
    At24c02    eeprom;   // the Xbox layout: eeprom.hpp
    Adm1032    temp;
    TvEncoder  encoder;

    // Called before an EEPROM read while set, and cleared first: the machine
    // may complete the built-in image then (a guest kernel's EEPROM key,
    // bootstrap.hpp), or set it again to wait for a later read.
    void (*eeprom_before_read)(void* user) = nullptr;
    void*  eeprom_user = nullptr;

    XboxSmbusDevices() { XboxEeprom::init_default(eeprom.data); }

    bool ack(uint8_t addr) const {
        return addr == encoder.address() || addr == DEV_SMC ||
               (addr == DEV_EEPROM && !eeprom.busy()) || addr == DEV_TEMP_SENS;
    }

    int transact(SmbusCycle& c) {
        using namespace chip::mcpx_smbus;
        const bool word = c.proto == GE_RW_WORD;
        if (c.addr == DEV_TEMP_SENS) {
            if (c.proto == GE_SEND_RECV) {               // receive: the register last addressed
                if (c.read) c.lo = temp.receive();
                else temp.send(c.cmd);
            } else if (c.proto == GE_RW_BYTE || word) {
                if (c.read) { c.lo = temp.read(c.cmd); c.hi = 0; }
                else temp.write(c.cmd, c.lo);
            }
        } else if (c.addr == encoder.address()) {
            if (c.proto == GE_SEND_RECV) {               // receive: the next register; send: set it
                if (c.read) c.lo = encoder.receive();
                else encoder.send(c.cmd);
            } else if (word) {
                if (c.read) encoder.read_word(c.cmd, c.lo, c.hi);
                else encoder.write_word(c.cmd, c.lo, c.hi);
            } else if (c.proto == GE_RW_BLOCK) {
                if (c.read) return read_block(encoder, c);
                encoder.write_block(c.cmd, c.block, c.lo > 32 ? 32 : c.lo);
            } else if (c.proto == GE_RW_BYTE) {
                if (c.read) c.lo = encoder.read(c.cmd);
                else encoder.write(c.cmd, c.lo);
            }
        } else if (c.addr == DEV_EEPROM) {
            if (c.read && eeprom_before_read) {
                void (*f)(void*) = eeprom_before_read;
                eeprom_before_read = nullptr;
                f(eeprom_user);
            }
            if (c.proto == GE_RW_BLOCK) {
                if (c.read) return read_block(eeprom, c);     // block writes: not used
            } else if (c.read) {
                c.lo = eeprom.data[c.cmd];
                if (word) c.hi = eeprom.data[uint8_t(c.cmd + 1)];
            } else if (word) {
                eeprom.write_word(c.cmd, c.lo, c.hi);
            } else {
                eeprom.write(c.cmd, c.lo);
            }
        } else if (c.addr == DEV_SMC) {
            if (c.read) c.lo = smc.read(c.cmd);
            else smc.write(c.cmd, c.lo);
        }
        return -1;
    }

    // A block read: the data register holds the length (up to 32).
    template<class Dev> static int read_block(const Dev& d, SmbusCycle& c) {
        const int n = c.lo > 32 ? 32 : c.lo;
        d.read_block(c.cmd, c.block, n);
        return n;
    }
};

template<class Ar> void state(Ar& ar, XboxSmbusDevices& d) { ar(d.smc, d.eeprom, d.temp, d.encoder); }

using SmbusState = McpxSmbus<XboxSmbusDevices>;

} // namespace systems::xbox
