// test_hle_smbus.cpp — HalReadSMBusValue/HalWriteSMBusValue under the HLE
// (hle_smbus_transact in src/systems/microsoft/xbox/hle/hle_kernel.hpp) reach the SMBus device
// model: the SMC's version and scratch register, EEPROM bytes, the video
// encoder's registers by byte and word, and no acknowledge from an encoder
// that is not on the board.  The SMC's DVD tray and events as the HLE
// kernel takes them, the AV capabilities and saved user settings.
#include "systems/microsoft/xbox/xbox.hpp"
#include "systems/microsoft/xbox/hle/hle_kernel.hpp"
#include "gpu/guest_display_filter.hpp"

#include <cstdio>
#include <memory>

using namespace xbe;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

int main() {
    constexpr uint32_t OK = 0, NO_DEVICE = 0xC0000185u;
    systems::xbox::SmbusState s;
    s.encoder.part = systems::xbox::VideoEncoder::Conexant;
    s.eeprom.data[0x58] = 0x42;
    uint32_t v = 0;

    // SMC (0x20/0x21): the PIC version string ("P05") a character per read
    // after its index is reset, scratch register written then read.
    v = 0;
    CHECK(hle_smbus_transact(&s, 0x20, chip::pic16lc_smc::SMC_VERSION, false, true, &v) == OK);
    for (int i = 0; i < 4; ++i) {
        CHECK(hle_smbus_transact(&s, 0x21, chip::pic16lc_smc::SMC_VERSION, false, false, &v) == OK);
        CHECK(v == uint32_t("P05P"[i]));
    }
    v = 0x5A;
    CHECK(hle_smbus_transact(&s, 0x20, chip::pic16lc_smc::SCRATCH, false, true, &v) == OK);
    CHECK(s.smc.scratch == 0x5A);
    v = 0;
    CHECK(hle_smbus_transact(&s, 0x21, chip::pic16lc_smc::SCRATCH, false, false, &v) == OK && v == 0x5A);

    // EEPROM (0xA8/0xA9): a byte; a word read is a sequential read of the
    // two bytes from 0x58 (0x59: the built-in NTSC-M value's 0x01).
    v = 0xFFFFFFFF;
    CHECK(hle_smbus_transact(&s, 0xA9, 0x58, false, false, &v) == OK && v == 0x42);
    v = 0xFFFFFFFF;
    CHECK(hle_smbus_transact(&s, 0xA9, 0x58, true, false, &v) == OK && v == 0x0142);

    // Conexant (0x8A): a word written to registers 0x10/0x11 reads back.
    v = 0xBEEF;
    CHECK(hle_smbus_transact(&s, 0x8A, 0x10, true, true, &v) == OK);
    CHECK(s.encoder.regs[0x10] == 0xEF && s.encoder.regs[0x11] == 0xBE);
    v = 0;
    CHECK(hle_smbus_transact(&s, 0x8B, 0x11, false, false, &v) == OK && v == 0xBE);

    // The Focus encoder (0xD4) is not on this board: no acknowledge.
    v = 0x1234;
    CHECK(hle_smbus_transact(&s, 0xD5, 0x00, false, false, &v) == NO_DEVICE && v == 0x1234);
    // The Focus (0xD4) at power-on: the FS453/4 datasheet's ID, FE05h at 0x32.
    {
        systems::xbox::SmbusState f;
        f.encoder.power_on(systems::xbox::VideoEncoder::Focus);
        v = 0;
        CHECK(hle_smbus_transact(&f, 0xD5, 0x32, true, false, &v) == OK && v == 0xFE05);
        const auto filt = systems::xbox::decode_focus_display_filter(f.encoder.regs);
        CHECK(filt.focus && !filt.valid && filt.flk == 0 && filt.shp == 0);
    }
    // The Xcalibur (0xE0): 32-bit registers moved by 4-byte block cycles
    // (Cromwell's WriteToSMBus: the bytes to the FIFO, the count to DATA).
    {
        namespace m = chip::mcpx_smbus;
        systems::xbox::SmbusState x;
        x.encoder.power_on(systems::xbox::VideoEncoder::Xcalibur);
        auto io_w = [&](uint32_t r, uint32_t val) { systems::xbox::SmbusState::io_write(uint16_t(0xC000 + r), val, 1, &x); };
        auto io_r = [&](uint32_t r) { return systems::xbox::SmbusState::io_read(uint16_t(0xC000 + r), 1, &x); };
        io_w(m::ADDRESS, 0xE0);
        io_w(m::COMMAND, 0x05);
        for (uint32_t b : {0x21u, 0x8Au, 0xE5u, 0x0Bu}) io_w(m::FIFO, b);
        io_w(m::DATA, 4);
        io_w(m::CONTROL, m::GE_HOST_STC | m::GE_RW_BLOCK);
        CHECK((io_r(m::STATUS) & m::STAT_DONE) && x.encoder.regs[0x14] == 0x21 && x.encoder.regs[0x17] == 0x0B);
        io_w(m::STATUS, 0xFF);
        io_w(m::ADDRESS, 0xE1);
        io_w(m::DATA, 4);
        io_w(m::CONTROL, m::GE_HOST_STC | m::GE_RW_BLOCK);
        uint32_t got = 0;
        for (int i = 0; i < 4; ++i) got |= io_r(m::FIFO) << 8 * i;
        CHECK(got == 0x0BE58A21);
        v = 0;   // a byte cycle reaches the register's low byte; past 0x8F nothing
        CHECK(hle_smbus_transact(&x, 0xE1, 0x05, false, false, &v) == OK && v == 0x21);
        v = 7;
        CHECK(hle_smbus_transact(&x, 0xE1, 0x90, false, false, &v) == OK && v == 0);
    }
    // Without a device model every transaction fails.
    CHECK(hle_smbus_transact(nullptr, 0x21, 0x01, false, false, &v) == NO_DEVICE);
    // The controller is idle afterwards (status cleared).
    CHECK(s.regs[chip::mcpx_smbus::STATUS] == 0);

    // AvSendTVEncoderOption's flicker / luma filters on the Conexant
    // (hle_av_encoder_option), as nboxkrnl's AvpSetFlickerFilter /
    // AvpSetLumaFilter.
    {
        systems::xbox::SmbusState e;
        e.encoder.part = systems::xbox::VideoEncoder::Conexant;
        e.encoder.regs[0xC8] = 0x80 | 0x3F;                                    // DIS_YLPF + old levels
        hle_av_encoder_option(&e, 11, 0);
        CHECK(e.encoder.regs[0xC8] == 0xFF);                                  // DIS_FFILT set, rest kept
        e.encoder.regs[0x34] = 0x11;
        hle_av_encoder_option(&e, 11, 2);
        CHECK(e.encoder.regs[0xC8] == (0x80 | 2 | (2 << 3)) && e.encoder.regs[0x34] == 0x00);
        hle_av_encoder_option(&e, 11, 4);
        CHECK(e.encoder.regs[0xC8] == 0x80 && e.encoder.regs[0x34] == 0x00);   // level 0 (lv 5)
        hle_av_encoder_option(&e, 11, 5);
        CHECK(e.encoder.regs[0xC8] == 0x80 && e.encoder.regs[0x34] == 0x80);   // adaptive on
        hle_av_encoder_option(&e, 11, 1);
        CHECK(e.encoder.regs[0xC8] == (0x80 | 1 | (1 << 3)) && e.encoder.regs[0x34] == 0x00);
        e.encoder.regs[0x96] = 0xEA;
        hle_av_encoder_option(&e, 14, 1);
        CHECK(e.encoder.regs[0x96] == 0x1A);                                  // chroma bypass, LPF1
        hle_av_encoder_option(&e, 14, 0);
        CHECK(e.encoder.regs[0x96] == 0x0A);
        systems::xbox::SmbusState f;                                                   // Focus: nothing written
        f.encoder.part = systems::xbox::VideoEncoder::Focus;
        f.encoder.regs[0xC8] = 0x12;
        hle_av_encoder_option(&f, 11, 0);
        CHECK(f.encoder.regs[0xC8] == 0x12);
    }

    // The DVD tray (HalReadSMCTrayState's hle_smc_tray_state): open 0x10,
    // closed without a disc 0x40, closed with one 0x60.
    {
        systems::xbox::SmbusState t;
        bool disc = true;
        t.smc.disc_present = [](void* u) { return *static_cast<bool*>(u); };
        t.smc.tray_user = &disc;
        uint32_t st = 0;
        CHECK(hle_smc_tray_state(&t, &st) == OK && st == 0x60);
        disc = false;
        CHECK(hle_smc_tray_state(&t, &st) == OK && st == 0x40);
        t.smc.tray_open = true;
        CHECK(hle_smc_tray_state(&t, &st) == OK && st == 0x10);
        CHECK(hle_smc_tray_state(nullptr, &st) == NO_DEVICE);

        // The kernel answers the eject button (hle_smc_event): a closed tray
        // opens, an open one closes; each event counts as a tray change and
        // drops the kept state.
        t.smc.tray_open = false;
        disc = true;
        t.smc.irq_enabled = true;
        XbeHeap heap;
        heap.smbus_ptr = &t;
        hle_smc_event(heap, chip::pic16lc_smc::REASON_TRAY_EJECT);
        CHECK(t.smc.tray_open);
        CHECK(heap.tray_changes == 1 && heap.tray_state == 0x20);              // unloading
        CHECK(t.smc.irq_reason == chip::pic16lc_smc::REASON_TRAY_OPENED);              // the answer's event
        uint32_t reason = 0;
        CHECK(hle_smbus_transact(&t, 0x21, chip::pic16lc_smc::INTERRUPT_REASON, false, false, &reason) == OK);
        hle_smc_event(heap, reason);
        CHECK(heap.tray_changes == 2 && heap.tray_state == XbeHeap::TRAY_UNKNOWN);
        hle_smc_event(heap, chip::pic16lc_smc::REASON_TRAY_EJECT);
        CHECK(!t.smc.tray_open && t.smc.irq_reason == chip::pic16lc_smc::REASON_TRAY_DETECTED);
        CHECK(!heap.shutdown_requested);
        hle_smc_event(heap, chip::pic16lc_smc::REASON_SHUTDOWN);
        CHECK(heap.shutdown_requested);

        // AV_QUERY_AV_CAPABILITIES: the pack of the SMC's video mode (1 HDTV
        // -> AV_PACK_HDTV 4, 6 standard -> 1, 7 none -> 0), the factory
        // region (NTSC-M, 60 Hz) and the user's VideoFlags (720p here).
        CHECK(hle_av_capabilities(heap, 1) == (4u | 0x00400100u));
        CHECK(hle_av_capabilities(heap, 6) == (1u | 0x00400100u));
        CHECK(hle_av_capabilities(heap, 7) == 0x00400100u);
        CHECK(hle_av_capabilities(heap, 0) == (3u | 0x00400100u));             // SCART on a retail console
        // ExSaveNonVolatileSetting(XC_VIDEO): kept, and in the SMBus EEPROM
        // with the user section's checksum.
        hle_save_user_setting(heap, 0x34, 0x00020000u | 0x0000FFFFu);          // 720p, junk in the pack/standard bits
        CHECK(hle_av_capabilities(heap, 1) == (4u | 0x00400100u | 0x00020000u | 0xF000u));
        uint32_t vf = 0, sum = 0;
        memcpy(&vf, t.eeprom.data + systems::xbox::XboxEeprom::USER + 0x34, 4);
        memcpy(&sum, t.eeprom.data + systems::xbox::XboxEeprom::USER, 4);
        CHECK(vf == 0x0002FFFFu && sum == systems::xbox::XboxEeprom::checksum(t.eeprom.data + systems::xbox::XboxEeprom::USER + 4, 0x5C));
        // AvSetDisplayMode: 720p / 1080i only on the HDTV or VGA pack
        // (pitch / bytes per pixel >= 1280), as oxkrnl.
        CHECK(!hle_av_mode_refused(heap, 1, 0x12, 1280 * 4));                 // HDTV pack, 720p 32-bit
        CHECK(!hle_av_mode_refused(heap, 2, 0x12, 1920 * 4));                 // VGA, 1080i
        CHECK(hle_av_mode_refused(heap, 6, 0x12, 1280 * 4));                  // composite: refused
        CHECK(hle_av_mode_refused(heap, 0, 0x11, 1920 * 2));                  // SCART, 16-bit 1080i
        CHECK(!hle_av_mode_refused(heap, 6, 0x12, 640 * 4));                  // composite, 480i
        CHECK(!hle_av_mode_refused(heap, 6, 0x11, 1280 * 2 / 2));             // 640 wide at 2 bytes
        // A mode sets the scan-out; mode 0 (AV_MODE_OFF, Dead or Alive 3's
        // D3D) keeps it and moves only the frame buffer.
        auto nv = std::make_unique<systems::xbox::Nv2aState>();
        heap.nv2a_ptr = nv.get();
        hle_av_set_display_mode(heap, 1, 0x0802020Eu, 0x12, 640 * 4, 0x02E54000u);
        hle_av_set_display_mode(heap, 1, 0, 0, 0, 0x02F00000u);
        CHECK(nv->av_mode == 0x0802020Eu && nv->av_format == 0x12 && nv->av_pitch == 640 * 4);
        CHECK(nv->pcrtc_regs[systems::xbox::pcrtc::START / 4] == 0x02F00000u);
        heap.nv2a_ptr = nullptr;
        uint8_t user[0x60];
        hle_user_settings(heap, user);
        memcpy(&vf, user + 0x34, 4);
        CHECK(vf == 0x0002FFFFu);
    }

    printf("test_hle_smbus: %s\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
