// Optional: boot Xbox Linux through Cromwell and check the driver self-tests.
//
// Needs two external images (skipped when either variable is unset):
//   XERMU_TEST_CROMWELL    Cromwell flash image (cromwell.bin)
//   XERMU_TEST_LINUX_ISO   ISO 9660 disc with /linuxboo.cfg and a kernel
//                          that prints "XERMU-SELFTEST PASS|FAIL|INFO
//                          <name> ..." lines and "XERMU-SELFTEST END ..."
//                          to the serial console, then powers off.
// Optional:
//   XERMU_TEST_LINUX_GUEST_S   guest-time budget in seconds (default 120)
//   XERMU_TEST_LINUX_EXPECT    comma-separated test names that must PASS
//                              (default: every reported test must pass)
//   XERMU_TEST_LINUX_VERBOSE   1: echo every serial line
//   XERMU_TEST_LINUX_FB        write Cromwell's 4 MB framebuffer (RAM 0x03C00000,
//                              32 bpp, mode-dependent width) raw to this file
//
// Cromwell's menu has the DVD drive first and boots it after its countdown;
// button A is pressed now and then until the kernel prints its banner on the
// serial port, so the countdown is skipped.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#include "systems/microsoft/xbox/hle/bootstrap.hpp"

using namespace systems::xbox;

namespace {

struct Serial {
    std::string line;
    std::vector<std::string> lines;
    bool verbose = false;
    bool kernel = false;   // the kernel has printed its banner
    bool ended = false;
};

void serial_sink(char c, void* user) {
    auto* s = static_cast<Serial*>(user);
    if (c == '\r') return;
    if (c != '\n') { if (s->line.size() < 4096) s->line += c; return; }
    if (s->verbose) printf("  | %s\n", s->line.c_str());
    if (s->line.find("XERMU-SELFTEST END") != std::string::npos) s->ended = true;
    if (s->line.find("Linux version") != std::string::npos) s->kernel = true;
    s->lines.push_back(std::move(s->line));
    s->line.clear();
}

double env_double(const char* name, double dflt) {
    const char* v = getenv(name);
    return v && *v ? atof(v) : dflt;
}

} // namespace

int main() {
    const char* bios = getenv("XERMU_TEST_CROMWELL");
    const char* iso = getenv("XERMU_TEST_LINUX_ISO");
    if (!bios || !*bios || !iso || !*iso) {
        printf("SKIP: set XERMU_TEST_CROMWELL and XERMU_TEST_LINUX_ISO\n");
        return 0;
    }
    const double guest_budget = env_double("XERMU_TEST_LINUX_GUEST_S", 120);
    Serial serial;
    serial.verbose = env_double("XERMU_TEST_LINUX_VERBOSE", 0) != 0;

    XboxSystem sys;
    BootConfig cfg;
    cfg.bios_path = bios;
    cfg.dvd_path = iso;
    cfg.options.network = NetworkMode::Nat;   // a cable: the NIC test ARPs for the NAT gateway
    std::string log;
    if (!boot_lle(sys, cfg, [&](const char* m) { log += m; log += '\n'; })) {
        printf("%sFAIL: boot_lle\n", log.c_str());
        return 1;
    }
    sys.hw->uart.sink = serial_sink;
    sys.hw->uart.sink_user = &serial;

    uint32_t eip = sys.entry_eip;
    double guest = 0, kernel_at = -1;
    while (!serial.ended && guest < guest_budget) {
        // Button A for 0.1 s of every second until the kernel banner.
        XboxPadInput& pad = sys.hw->pads[0];
        const double phase = guest - double(long(guest));
        pad.buttons = 0;
        pad.analog[0] = (!serial.kernel && guest > 2.0 && phase < 0.1) ? 0xFF : 0;
        sys.exec->ctx.halted = false;
        // Short slices: the button windows are timed per slice, and a slice
        // of polling port I/O covers far more guest time than its steps
        // (each access ~1 us of bus time, Executor::io_cost).
        sys.exec->run(eip, 100'000);
        eip = sys.exec->ctx.eip;
        guest = double(sys.hw->device_time) / DEVICE_TICKS_PER_SECOND;
        if (serial.kernel && kernel_at < 0) kernel_at = guest;
        if (sys.exec->ctx.halted && !sys.exec->ctx.virtual_if) break;   // halted with interrupts off
    }
    if (!serial.line.empty()) serial_sink('\n', &serial);
    if (const char* fb = getenv("XERMU_TEST_LINUX_FB"); fb && *fb) {
        if (FILE* f = fopen(fb, "wb")) {
            fwrite(sys.exec->ram + 0x03C00000, 1, 0x00400000, f);
            fclose(f);
        }
    }
    printf("  guest %.2f s (kernel banner at %.2f s), EIP 0x%08X, %zu serial lines%s\n", guest, kernel_at, eip,
           serial.lines.size(), serial.ended ? "" : " (no END line)");

    int pass = 0, fail = 0;
    std::set<std::string> passed;
    for (const std::string& l : serial.lines) {
        const size_t at = l.find("XERMU-SELFTEST ");
        if (at == std::string::npos) continue;
        printf("  %s\n", l.c_str() + at);
        std::istringstream is(l.substr(at + 15));
        std::string kind, name;
        is >> kind >> name;
        if (kind == "PASS") { ++pass; passed.insert(name); }
        else if (kind == "FAIL") ++fail;
    }
    bool ok = serial.ended;
    if (const char* expect = getenv("XERMU_TEST_LINUX_EXPECT"); expect && *expect) {
        std::stringstream ss(expect);
        for (std::string name; std::getline(ss, name, ',');) {
            if (!passed.count(name)) { printf("  missing PASS %s\n", name.c_str()); ok = false; }
        }
    } else if (fail) {
        ok = false;
    }
    if (!serial.ended && !serial.verbose) {   // show where it got to
        const size_t from = serial.lines.size() > 40 ? serial.lines.size() - 40 : 0;
        for (size_t i = from; i < serial.lines.size(); ++i) printf("  | %s\n", serial.lines[i].c_str());
    }
    printf("  self-tests: %d pass, %d fail\n%s\n", pass, fail, ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
