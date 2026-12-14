// test_smc_host.cpp — the SMC's host side on a whole machine (xbox_setup),
// what the frontend relies on:
//   - XboxOptions::av_pack sets what the SMC's AV_PACK register reads;
//   - a guest POWER write (SMC 0x02) is recorded in smc_power_request
//     (0x80 shutdown, 0x01 reset, 0x40 power cycle), and a shutdown ends
//     the CPU's run (request_exit);
//   - a disc swap: tray open, IdeDevice::open_disc(new image), tray closed
//     -> TRAY_STATE 0x60 and UNIT ATTENTION 28/00 once at the drive.
#include "xbox/setup.hpp"

#include <cstdio>
#include <filesystem>
#include <memory>

namespace {

int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

using namespace xbox;

struct Machine {
    std::unique_ptr<Executor> exec = std::make_unique<Executor>();
    std::unique_ptr<XboxHardware> hw;
    explicit Machine(uint8_t av_pack = smc::AVPACK_HDTV) {
        XboxOptions opts;
        opts.device_threads = false;
        opts.av_pack = av_pack;
        hw.reset(xbox_setup(*exec, opts));
    }
    ~Machine() {
        if (hw) hw->stop_device_threads();
        exec->destroy();
    }
    // One SMC byte transaction through the SMBus host's ports (0xC000).
    uint8_t smc(uint8_t cmd, bool read, uint8_t v = 0) {
        exec->io_write(0xC000 + smbus::STATUS, 0xFF, 1);
        exec->io_write(0xC000 + smbus::ADDRESS, uint8_t(smbus::DEV_SMC << 1 | (read ? 1 : 0)), 1);
        exec->io_write(0xC000 + smbus::COMMAND, cmd, 1);
        if (!read) exec->io_write(0xC000 + smbus::DATA, v, 1);
        exec->io_write(0xC000 + smbus::CONTROL, uint8_t(smbus::GE_RW_BYTE | smbus::GE_HOST_STC), 1);
        return uint8_t(exec->io_read(0xC000 + smbus::DATA, 1));
    }
};

void test_av_pack() {
    std::printf("XboxOptions::av_pack -> SMC AV_PACK\n");
    { Machine m; CHECK(m.smc(smc::AV_PACK, true) == smc::AVPACK_HDTV); }
    { Machine m(smc::AVPACK_COMPOSITE); CHECK(m.smc(smc::AV_PACK, true) == smc::AVPACK_COMPOSITE); }
    { Machine m(smc::AVPACK_NONE); CHECK(m.smc(smc::AV_PACK, true) == smc::AVPACK_NONE); }
    uint8_t p = 0;
    CHECK(smc::av_pack_from_name("svideo", p) && p == smc::AVPACK_SVIDEO);
    CHECK(!smc::av_pack_from_name("hdmi", p));
}

void test_power() {
    std::printf("SMC POWER writes -> smc_power_request; a shutdown ends the run\n");
    Machine m;
    CHECK(m.hw->smbus.smc.power_request.load() == 0);
    m.smc(smc::POWER_OFF, false, smc::POWER_RESET);
    CHECK(m.hw->smbus.smc.power_request.load() == smc::POWER_RESET);
    m.smc(smc::POWER_OFF, false, smc::POWER_CYCLE);
    CHECK(m.hw->smbus.smc.power_request.load() == smc::POWER_CYCLE);
    // Not a shutdown: the CPU runs on (a tight loop to the step limit).
    const uint8_t loop[] = { 0xEB, 0xFE };   // jmp $
    m.exec->load_guest(0x1000, loop, sizeof loop);
    CHECK(m.exec->run(0x1000, 1000) == RunExit::step_limit);
    m.smc(smc::POWER_OFF, false, smc::POWER_SHUTDOWN);
    CHECK(m.hw->smbus.smc.power_request.load() == smc::POWER_SHUTDOWN);
    CHECK(m.exec->run(0x1000, 1000) == RunExit::exit_requested);
}

void test_disc_swap() {
    std::printf("disc swap: tray open, open_disc, tray closed -> UNIT ATTENTION 28/00 once\n");
    Machine m;
    namespace fs = std::filesystem;
    const fs::path img = fs::temp_directory_path() / "xermu_test_smc_host_disc.iso";
    {
        std::FILE* f = std::fopen(img.string().c_str(), "wb");
        CHECK(f != nullptr);
        if (!f) return;
        static const uint8_t zeros[2048 * 32] = {};
        std::fwrite(zeros, 1, sizeof zeros, f);
        std::fclose(f);
    }
    IdeDevice& dvd = m.hw->ide.dvd;
    m.smc(smc::INTERRUPT_ENABLE, false, 1);
    CHECK(m.smc(smc::TRAY_STATE, true) == smc::TRAY_NO_MEDIA);
    // The kernel's answer to the eject button: TRAY_EJECT 0.
    m.smc(smc::TRAY_EJECT, false, smc::EJECT_OPEN);
    CHECK(m.smc(smc::TRAY_STATE, true) == smc::TRAY_OPEN);
    CHECK(dvd.open_disc(img.string().c_str()));
    CHECK(m.smc(smc::TRAY_STATE, true) == smc::TRAY_OPEN);
    CHECK(!dvd.atapi_need_media() && dvd.sense_key == scsi::X_SENSE_NOT_READY && dvd.sense_ascq == 0x02);
    // Host side close (HLE path: SmbusState::move_tray directly).
    m.hw->smbus.smc.move_tray(false);
    CHECK(m.smc(smc::TRAY_STATE, true) == smc::TRAY_MEDIA);
    CHECK(!dvd.atapi_need_media() && dvd.sense_key == scsi::X_SENSE_UNIT_ATTENTION &&
          dvd.sense_asc == scsi::ASC_MEDIUM_CHANGED);
    CHECK(dvd.atapi_need_media());
    CHECK(dvd.atapi_need_media());
    dvd.close_disc();
    std::error_code ec;
    fs::remove(img, ec);
}

} // namespace

int main() {
    test_av_pack();
    test_power();
    test_disc_swap();
    if (g_failures) { std::printf("%d failure(s)\n", g_failures); return 1; }
    std::printf("all passed\n");
    return 0;
}
