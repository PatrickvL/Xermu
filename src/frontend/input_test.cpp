// ---------------------------------------------------------------------------
// input_test.cpp — `xermu --input-test <script> <title.xbe>`: scripted host
// input through the frontend's input path (HostKbm → bindings → PadMapper →
// XboxHardware::pads), with the title running in HLE on this thread and no
// window or GPU (the CPU consumes the push buffer).  Checks the pad state and
// that the guest received it: the 18-byte XINPUT_GAMEPAD image (the XID
// input report after its 2-byte header) must turn up in guest RAM, in the
// OHCI transfer buffer and in XAPI's / the title's copies.
//
//   xermu --input-test default|<file> [--config FILE] [--step-size N] <xbe>
//
// Script, one command per line (# comments):
//   run N                  N scheduler steps (one input update per step)
//   key <name> down|up     SDL scancode name, e.g. "key Left Shift down"
//   mouse <button> down|up Left, Middle, Right, X1, X2
//   motion DX DY           relative mouse motion before the next step
//   wheel N                wheel before the next step (+ = up)
//   expect <field> <value> pad state: a b x y black white lt rt lx ly rx ry buttons
//   wait-guest MAX [MIN]   run until the pad state is in guest RAM at least
//                          MIN (default 2) times, at most MAX steps
// Prints "[input-test] RESULT pass|fail"; exit status 0 on pass.
// ---------------------------------------------------------------------------

#include "frontend/input_map.hpp"
#include "frontend/settings.hpp"
#include "systems/microsoft/xbox/hle/bootstrap.hpp"
#include "cpu/log.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

const char* kDefaultScript = R"(
# Left stick up, A and the right trigger from W, Space and the left mouse button.
key W down
key Space down
mouse Left down
expect ly 32767
expect a 255
expect rt 255
wait-guest 3000 3
# Released, then Start and left stick right.
key W up
key Space up
mouse Left up
key Return down
key D down
expect buttons 0x10
expect lx 32767
expect a 0
wait-guest 600 3
key Return up
key D up
# Mouse motion deflects the right stick for one step (12 px in 1/60 s).
motion 12 0
expect rx 23592
run 1
expect rx 0
expect buttons 0
expect lx 0
)";

// Occurrences of `pat` in guest RAM; `where` lists them, "report" marking
// those after an XID report header (00 14: the OHCI transfer buffer).
int count_in_ram(const uint8_t* ram, uint32_t size, const uint8_t* pat, size_t n, std::string* where = nullptr) {
    int count = 0;
    for (uint32_t i = 0; i + n <= size; ++i)
        if (ram[i] == pat[0] && memcmp(ram + i, pat, n) == 0) {
            ++count;
            if (where && count <= 6) {
                char buf[48];
                const bool report = i >= 2 && ram[i - 2] == 0 && ram[i - 1] == 20;
                snprintf(buf, sizeof buf, "%s0x%08X%s", where->empty() ? "" : ", ", i, report ? " (report)" : "");
                *where += buf;
            }
        }
    return count;
}

void gamepad_image(const device::usb::XboxPadInput& p, uint8_t out[18]) {
    out[0] = uint8_t(p.buttons);
    out[1] = uint8_t(p.buttons >> 8);
    memcpy(out + 2, p.analog, 8);
    for (int i = 0; i < 4; ++i) {
        out[10 + 2 * i] = uint8_t(p.thumb[i]);
        out[11 + 2 * i] = uint8_t(uint16_t(p.thumb[i]) >> 8);
    }
}

bool field_value(const device::usb::XboxPadInput& p, const std::string& f, long& v) {
    static const char* analog[] = {"a", "b", "x", "y", "black", "white", "lt", "rt"};
    for (int i = 0; i < 8; ++i)
        if (f == analog[i]) { v = p.analog[i]; return true; }
    static const char* thumbs[] = {"lx", "ly", "rx", "ry"};
    for (int i = 0; i < 4; ++i)
        if (f == thumbs[i]) { v = p.thumb[i]; return true; }
    if (f == "buttons") { v = p.buttons; return true; }
    return false;
}

} // namespace

int input_test_main(int argc, char** argv) {
    std::string script_arg, config, xbe;
    uint32_t step_size = 1'000'000;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--input-test" && i + 1 < argc) script_arg = argv[++i];
        else if (a == "--config" && i + 1 < argc) config = argv[++i];
        else if (a == "--step-size" && i + 1 < argc) step_size = uint32_t(strtoul(argv[++i], nullptr, 10));
        else if (!a.empty() && a[0] != '-') xbe = a;
    }
    if (script_arg.empty() || xbe.empty()) {
        xlog::print(xlog::Level::error, "usage: xermu --input-test default|<script> [--config FILE] [--step-size N] <xbe>\n");
        return 2;
    }
    std::string script = kDefaultScript;
    if (script_arg != "default") {
        std::ifstream f(script_arg, std::ios::binary);
        if (!f) { xlog::print(xlog::Level::error, "[input-test] cannot read %s\n", script_arg.c_str()); return 2; }
        std::stringstream ss;
        ss << f.rdbuf();
        script = ss.str();
    }
    frontend::Settings settings;   // default bindings unless --config
    if (!config.empty() && !frontend::settings_load(config, settings))
        xlog::print(xlog::Level::warning, "[input-test] no settings at %s, using defaults\n", config.c_str());

    systems::xbox::XboxSystem sys;
    systems::xbox::BootConfig cfg;
    cfg.xbe_path = xbe;
    if (!systems::xbox::boot_hle(sys, cfg)) {
        xlog::console("[input-test] RESULT fail (boot failed)\n");
        return 1;
    }

    frontend::HostKbm kbm;
    frontend::PadMapper mapper;
    device::usb::XboxPadInput& pad = sys.hw->pads[0];
    const frontend::PortRoute route = frontend::route_port(settings.ports[0], 0, 0);
    if (!route.connected || !route.kbm) {
        xlog::console("[input-test] RESULT fail (port 1 is not routed to the keyboard: %s)\n", settings.ports[0].c_str());
        return 1;
    }
    constexpr float kDt = 1.0f / 60.0f;
    uint32_t step = 0;
    bool alive = true;
    auto update = [&] {
        mapper.update(settings.bindings, settings.tuning, &kbm, nullptr, kDt, pad);
    };
    auto run = [&](uint32_t n) {
        for (uint32_t i = 0; i < n && alive; ++i) {
            update();
            kbm.end_frame();
            alive = systems::xbox::run_step(sys, step_size);
            ++step;
        }
    };

    int failures = 0, line_no = 0;
    std::istringstream lines(script);
    std::string line;
    while (std::getline(lines, line)) {
        ++line_no;
        if (auto h = line.find('#'); h != std::string::npos) line.resize(h);
        std::istringstream ls(line);
        std::string cmd;
        if (!(ls >> cmd)) continue;
        auto fail = [&](const char* what) {
            xlog::console("[input-test] FAIL line %d (%s): %s\n", line_no, line.c_str(), what);
            ++failures;
        };
        if (cmd == "run") {
            uint32_t n = 0;
            ls >> n;
            run(n);
        } else if (cmd == "key" || cmd == "mouse") {
            // Names may contain spaces: the last word is down / up.
            std::string rest, word;
            std::vector<std::string> words;
            while (ls >> word) words.push_back(word);
            if (words.size() < 2 || (words.back() != "down" && words.back() != "up")) { fail("expected <name> down|up"); continue; }
            const bool down = words.back() == "down";
            for (size_t i = 0; i + 1 < words.size(); ++i) rest += (i ? " " : "") + words[i];
            if (cmd == "key") kbm.key(rest, down);
            else {
                frontend::InputSource s;
                if (!frontend::parse_source("Mouse:" + rest, s) || s.kind != frontend::SourceKind::MouseButton) { fail("unknown mouse button"); continue; }
                kbm.button(s.index, down);
            }
        } else if (cmd == "motion") {
            float dx = 0, dy = 0;
            ls >> dx >> dy;
            kbm.mouse_dx += dx;
            kbm.mouse_dy += dy;
        } else if (cmd == "wheel") {
            float w = 0;
            ls >> w;
            kbm.wheel += w;
        } else if (cmd == "expect") {
            std::string field, value;
            ls >> field >> value;
            // Checks what the next step hands the guest (motion included).
            device::usb::XboxPadInput probe = pad;
            frontend::PadMapper m2 = mapper;
            m2.update(settings.bindings, settings.tuning, &kbm, nullptr, kDt, probe);
            long got = 0, want = strtol(value.c_str(), nullptr, 0);
            if (!field_value(probe, field, got)) { fail("unknown field"); continue; }
            if (got != want) {
                char msg[96];
                snprintf(msg, sizeof msg, "%s = %ld, expected %ld", field.c_str(), got, want);
                fail(msg);
            } else {
                xlog::console("[input-test] ok   %s = %ld\n", field.c_str(), got);
            }
        } else if (cmd == "wait-guest") {
            uint32_t max_steps = 0;
            int min_count = 2;
            ls >> max_steps;
            if (!(ls >> min_count)) min_count = 2;
            // The first step applies pending input; the image is then fixed
            // (motion is per step, so judge the state of that first step).
            run(1);
            uint8_t img[18];
            gamepad_image(pad, img);
            int count = 0;
            uint32_t waited = 1;
            while (alive) {
                count = count_in_ram(sys.exec->phys, sys.exec->ram_size, img, sizeof img);
                if (count >= min_count || waited >= max_steps) break;
                run(1);
                ++waited;
            }
            char hex[64] = {};
            for (int i = 0; i < 18; ++i) snprintf(hex + 3 * i, 4, "%02X ", img[i]);
            if (count >= min_count) {
                std::string where;
                count_in_ram(sys.exec->phys, sys.exec->ram_size, img, sizeof img, &where);
                xlog::console("[input-test] ok   guest has the pad state %d times after %u steps (step %u): %s at %s\n",
                              count, waited, step, hex, where.c_str());
            }
            else {
                char msg[160];
                snprintf(msg, sizeof msg, "pad state %sin guest RAM %d times after %u steps%s",
                         hex, count, waited, alive ? "" : " (title halted)");
                fail(msg);
            }
        } else {
            fail("unknown command");
        }
    }
    xlog::console("[input-test] RESULT %s steps=%u eip=0x%08X failures=%d\n", failures ? "fail" : "pass", step,
                  sys.exec->ctx.eip, failures);
    sys.shutdown();
    return failures ? 1 : 0;
}
