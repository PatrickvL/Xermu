// test_hle_smbus.cpp — HalReadSMBusValue/HalWriteSMBusValue under the HLE
// (hle_smbus_transact in src/xbox/hle/hle_kernel.hpp) reach the SMBus device
// model: the SMC's version and scratch register, EEPROM bytes, the video
// encoder's registers by byte and word, and no acknowledge from an encoder
// that is not on the board.
#include "xbox/xbox.hpp"
#include "xbox/hle/hle_kernel.hpp"

#include <cstdio>

using namespace xbe;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

int main() {
    constexpr uint32_t OK = 0, NO_DEVICE = 0xC0000185u;
    xbox::SmbusState s;
    s.video_encoder = xbox::VideoEncoder::Conexant;
    s.eeprom[0x58] = 0x42;
    uint32_t v = 0;

    // SMC (0x20/0x21): the PIC version string ("P01") a character per read
    // after its index is reset, scratch register written then read.
    v = 0;
    CHECK(hle_smbus_transact(&s, 0x20, xbox::smc::SMC_VERSION, false, true, &v) == OK);
    for (int i = 0; i < 4; ++i) {
        CHECK(hle_smbus_transact(&s, 0x21, xbox::smc::SMC_VERSION, false, false, &v) == OK);
        CHECK(v == uint32_t("P01P"[i]));
    }
    v = 0x5A;
    CHECK(hle_smbus_transact(&s, 0x20, xbox::smc::SCRATCH, false, true, &v) == OK);
    CHECK(s.smc_scratch == 0x5A);
    v = 0;
    CHECK(hle_smbus_transact(&s, 0x21, xbox::smc::SCRATCH, false, false, &v) == OK && v == 0x5A);

    // EEPROM (0xA8/0xA9): a byte; a word read has no stale high byte.
    v = 0xFFFFFFFF;
    CHECK(hle_smbus_transact(&s, 0xA9, 0x58, false, false, &v) == OK && v == 0x42);
    v = 0xFFFFFFFF;
    CHECK(hle_smbus_transact(&s, 0xA9, 0x58, true, false, &v) == OK && v == 0x42);

    // Conexant (0x8A): a word written to registers 0x10/0x11 reads back.
    v = 0xBEEF;
    CHECK(hle_smbus_transact(&s, 0x8A, 0x10, true, true, &v) == OK);
    CHECK(s.encoder_regs[0x10] == 0xEF && s.encoder_regs[0x11] == 0xBE);
    v = 0;
    CHECK(hle_smbus_transact(&s, 0x8B, 0x11, false, false, &v) == OK && v == 0xBE);

    // The Focus encoder (0xD4) is not on this board: no acknowledge.
    v = 0x1234;
    CHECK(hle_smbus_transact(&s, 0xD5, 0x00, false, false, &v) == NO_DEVICE && v == 0x1234);
    // Without a device model every transaction fails.
    CHECK(hle_smbus_transact(nullptr, 0x21, 0x01, false, false, &v) == NO_DEVICE);
    // The controller is idle afterwards (status cleared).
    CHECK(s.regs[xbox::smbus::STATUS] == 0);

    printf("test_hle_smbus: %s\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
