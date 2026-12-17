// test_online_session.cpp — the online-safe gate and real-time pacing
// (src/systems/microsoft/xbox/online_session.hpp), and the XBE integrity check that warns
// about modified titles (src/systems/microsoft/xbox/hle/xbe_integrity.hpp).
#include "systems/microsoft/xbox/online_session.hpp"
#include "systems/microsoft/xbox/hle/xbe_integrity.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

static void test_gate() {
    printf("=== gate ===\n");
    CHECK(!systems::xbox::online_session_active());
    std::string why;
    CHECK(systems::xbox::online_safe_allows("A frame-rate unlock", &why) && why.empty());
    {
        systems::xbox::OnlineSession a, b;
        a.begin();
        a.begin();   // once per session
        CHECK(systems::xbox::online_session_active());
        CHECK(!systems::xbox::online_safe_allows("A frame-rate unlock", &why));
        CHECK(why.find("A frame-rate unlock is off while the network is on") == 0);
        b.begin();
        a.end();
        CHECK(systems::xbox::online_session_active());   // b is still online
    }
    CHECK(!systems::xbox::online_session_active());     // ended with its machines
    CHECK(systems::xbox::online_safe_allows("Fast-forward"));
}

static void test_pacer() {
    printf("=== pacer ===\n");
    using namespace std::chrono;
    constexpr uint64_t HZ = 1'000'000;   // 1 tick = 1 us
    systems::xbox::RealtimePacer p(HZ);
    p.reset(0);
    // 30 ms of guest time at once: about 30 ms of sleep.
    const auto t0 = steady_clock::now();
    const auto slept = p.pace(30'000);
    const auto took = steady_clock::now() - t0;
    CHECK(slept >= milliseconds(20) && slept <= milliseconds(31));
    CHECK(took >= milliseconds(20));
    // Behind real time: no sleep.
    p.reset(0);
    std::this_thread::sleep_for(milliseconds(5));
    CHECK(p.pace(1'000) == nanoseconds(0));
    // Far behind (a pause): starts over instead of racing to catch up.
    p.reset(0);
    std::this_thread::sleep_for(milliseconds(300));
    CHECK(p.pace(10) == nanoseconds(0));
    CHECK(p.pace(20'000) >= milliseconds(10));   // paced from the new start
    // Never more than 100 ms at a time.
    p.reset(0);
    CHECK(p.pace(10 * HZ) <= milliseconds(101));
}

// A minimal XBE with one section and its digest.
static std::vector<uint8_t> make_xbe(const std::string& text) {
    std::vector<uint8_t> f(0x1000 + text.size(), 0);
    memcpy(f.data(), "XBEH", 4);
    const uint32_t base = 0x10000, headers = base + 0x200, count = 1, name = base + 0x300;
    memcpy(&f[0x104], &base, 4);
    memcpy(&f[0x11C], &count, 4);
    memcpy(&f[0x120], &headers, 4);
    const uint32_t raw = 0x1000, size = uint32_t(text.size());
    memcpy(&f[0x200 + 0x0C], &raw, 4);
    memcpy(&f[0x200 + 0x10], &size, 4);
    memcpy(&f[0x200 + 0x14], &name, 4);
    memcpy(&f[0x300], ".text", 6);
    memcpy(&f[raw], text.data(), size);
    using namespace sha1_detail;
    SHA1_CTX ctx;
    sha1_init(&ctx);
    sha1_update(&ctx, reinterpret_cast<const uint8_t*>(&size), 4);
    sha1_update(&ctx, f.data() + raw, size);
    sha1_final(&ctx, &f[0x200 + 0x24]);
    return f;
}

static void test_integrity(const std::filesystem::path& dir) {
    printf("=== XBE integrity ===\n");
    std::vector<uint8_t> xbe = make_xbe("original game code");
    const auto write = [&](const std::filesystem::path& p) {
        std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(xbe.data()), std::streamsize(xbe.size()));
    };
    write(dir / "retail.xbe");
    xbe::XbeIntegrity r = xbe::check_xbe_integrity((dir / "retail.xbe").string());
    CHECK(r.readable && !r.modified);
    xbe[0x1000 + 3] ^= 0x40;   // a one-byte patch
    write(dir / "patched.xbe");
    r = xbe::check_xbe_integrity((dir / "patched.xbe").string());
    CHECK(r.readable && r.modified && r.detail == "section .text does not match its digest");
    r = xbe::check_xbe_integrity((dir / "missing.xbe").string());
    CHECK(!r.readable && !r.modified);
    // The same check over the image in memory (the loader's copy).
    r = xbe::check_xbe_integrity(xbe.data(), xbe.size());
    CHECK(r.readable && r.modified && r.detail == "section .text does not match its digest");
    xbe[0x1000 + 3] ^= 0x40;
    r = xbe::check_xbe_integrity(xbe.data(), xbe.size());
    CHECK(r.readable && !r.modified);
    r = xbe::check_xbe_integrity(xbe.data(), 0x100);   // cut short: not an XBE
    CHECK(!r.readable && !r.modified);
}

int main() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("xermu_online_session_test_" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    test_gate();
    test_pacer();
    test_integrity(dir);
    std::error_code ec;
    fs::remove_all(dir, ec);
    printf(g_failures ? "FAILED (%d)\n" : "PASS\n", g_failures);
    return g_failures ? 1 : 0;
}
