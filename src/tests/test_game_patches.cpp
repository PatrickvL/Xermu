// test_game_patches.cpp — the .JMP parser and applier (src/xbox/hle/game_patches.hpp).
#include "xbox/hle/game_patches.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

using namespace xbe::patches;

// A minimal XBE: base 0x10000, certificate at file offset 0x180 with `tid`.
static std::vector<uint8_t> make_xbe(uint32_t tid) {
    std::vector<uint8_t> x(0x400, 0);
    std::memcpy(x.data(), "XBEH", 4);
    const uint32_t base = 0x10000, cert = base + 0x180;
    std::memcpy(x.data() + 0x104, &base, 4);
    std::memcpy(x.data() + 0x118, &cert, 4);
    std::memcpy(x.data() + 0x180 + 8, &tid, 4);
    for (int i = 0; i < 16; ++i) x[0x200 + i] = uint8_t(0xA0 + i);
    return x;
}

static const char* kJmp =
    "#Jay's Magic Patcher (www.jayxbox.com)\r\n"
    "system=Xbox\r\n"
    "game-title=Test Game\r\n"
    "region=NTSC\r\n"
    "version=4D530064 (MS-100)\r\n"
    "author=Someone\r\n"
    "notes=test\r\n"
    "#Global - Header Edit - Limit RAM 64MB [-]\r\n"
    "0x124:01\r\n"
    "#Default.xbe - 16:9\r\n"
    "0x200:9090\r\n"
    "0x204:CCCC\r\n"
    "#Default.xbe - Search\r\n"
    "A8A9AA\r\n"
    "B8B9BA\r\n"
    "#Driving.xbe - Other file\r\n"
    "0x300:FF\r\n"
    "#Appended\r\n"
    "APPEND:DEAD\r\n";

static void test_parse() {
    printf("=== parse ===\n");
    JmpFile f;
    std::string err;
    CHECK(parse_jmp(kJmp, f, err));
    CHECK(f.game_title == "Test Game" && f.author == "Someone" && f.region == "NTSC");
    CHECK(f.title_id && *f.title_id == 0x4D530064u);
    CHECK(!f.crc32);
    CHECK(f.records.size() == 5);
    CHECK(f.records[0].default_off && f.records[0].target_xbe.empty());
    CHECK(f.records[1].target_xbe == "default.xbe" && f.records[1].edits.size() == 2);
    CHECK(f.records[2].edits.size() == 1 && f.records[2].edits[0].kind == Record::Kind::Replace);
    CHECK(f.records[3].target_xbe == "driving.xbe");
    CHECK(f.records[4].edits[0].kind == Record::Kind::Append);

    CHECK(!parse_jmp("hello\n0x10:00\n", f, err));
    CHECK(!parse_jmp("#Jay's Magic Patcher\nsystem=Xbox\n#r\nAABB\n", f, err));    // find without replace
    CHECK(!parse_jmp("#Jay's Magic Patcher\nsystem=Xbox\n#r\n0x10:ABC\n", f, err)); // odd hex
    JmpFile g;
    CHECK(parse_jmp("#Jay's Magic Patcher\nversion=4D530064 (MS-100) {302E6C4F}\n#r\n0x0:00\n", g, err));
    CHECK(g.crc32 && *g.crc32 == 0x302E6C4Fu);
}

static void test_apply() {
    printf("=== apply ===\n");
    JmpFile f;
    std::string err;
    CHECK(parse_jmp(kJmp, f, err));
    std::vector<uint8_t> x = make_xbe(0x4D530064u);
    const size_t n = x.size();
    ApplyResult r = apply(x, "default.xbe", f);
    CHECK(r.applied && r.records == 3);       // 16:9, search, append; not [-], not driving.xbe
    CHECK(x[0x200] == 0x90 && x[0x201] == 0x90 && x[0x204] == 0xCC);
    CHECK(x[0x208] == 0xB8 && x[0x209] == 0xB9 && x[0x20A] == 0xBA);
    CHECK(x[0x124] == 0 && x[0x300] == 0);
    CHECK(x.size() == n + 2 && x[n] == 0xDE && x[n + 1] == 0xAD);

    // Selection: +/- by name.
    std::vector<uint8_t> y = make_xbe(0x4D530064u);
    r = apply(y, "DEFAULT.XBE", f, Selection{{"limit ram"}, {"16:9", "appended"}});
    CHECK(r.applied && r.records == 2);
    CHECK(y[0x124] == 1 && y[0x200] == 0xA0 && y.size() == n);

    // Another title: nothing changes.
    std::vector<uint8_t> z = make_xbe(0x41430002u);
    const std::vector<uint8_t> z0 = z;
    r = apply(z, "default.xbe", f);
    CHECK(!r.applied && z == z0 && r.message.find("4D530064") != std::string::npos);

    // All or nothing: a search that fails leaves the file as it was.
    std::vector<uint8_t> w = make_xbe(0x4D530064u);
    w[0x208] = 0;
    const std::vector<uint8_t> w0 = w;
    r = apply(w, "default.xbe", f);
    CHECK(!r.applied && w == w0);

    // CRC32 must match the original file when the patch gives one.
    std::vector<uint8_t> c = make_xbe(0x4D530064u);
    char text[256];
    snprintf(text, sizeof text, "#Jay's Magic Patcher\nversion=4D530064 {%08X}\n#r\n0x10:01\n", crc32(c.data(), c.size()));
    JmpFile fc;
    CHECK(parse_jmp(text, fc, err));
    CHECK(apply(c, "default.xbe", fc).applied && c[0x10] == 1);
    CHECK(!apply(c, "default.xbe", fc).applied);   // now modified: CRC differs
    CHECK(apply(c, "default.xbe", fc, {}, fc.crc32).applied);   // given the original's

    // An hard-disk / region-free copy: certificate media and region edited.
    std::vector<uint8_t> h = make_xbe(0x4D530064u);
    const uint32_t media0 = 0x00000002u, region0 = 1;
    std::memcpy(h.data() + 0x180 + 0x9C, &media0, 4);
    std::memcpy(h.data() + 0x180 + 0xA0, &region0, 4);
    snprintf(text, sizeof text, "#Jay's Magic Patcher\nversion=4D530064 {%08X}\n#r\n0x10:01\n", crc32(h.data(), h.size()));
    JmpFile fh;
    CHECK(parse_jmp(text, fh, err));
    const uint32_t media1 = 0x400001FFu, region1 = 7;
    std::memcpy(h.data() + 0x180 + 0x9C, &media1, 4);
    std::memcpy(h.data() + 0x180 + 0xA0, &region1, 4);
    auto o = original_cert_fields(h, crc32(h.data(), h.size()), *fh.crc32);
    CHECK(o && o->allowed_media == media0 && o->game_region == region0);
    std::vector<uint8_t> h2 = h;
    r = apply(h2, "default.xbe", fh);
    CHECK(r.applied && h2[0x10] == 1 && r.message.find("certificate edited") == 0);
    h[0x300] ^= 1;   // and one byte of code: refused
    CHECK(!apply(h, "default.xbe", fh).applied);

    // Past the end.
    JmpFile fe;
    CHECK(parse_jmp("#Jay's Magic Patcher\nversion=\n#r\n0xFFFFFF:01\n", fe, err));
    std::vector<uint8_t> e = make_xbe(1);
    CHECK(!apply(e, "default.xbe", fe).applied);
}

static void test_enabled() {
    printf("=== enabled.txt ===\n");
    auto v = parse_enabled("# comment\n\nsources/a/X {720p} (NTSC) [A].JMP | -Limit RAM | +Alt\n/abs/y.JMP\n");
    CHECK(v.size() == 2);
    CHECK(v[0].path == "sources/a/X {720p} (NTSC) [A].JMP");
    CHECK(v[0].sel.disable.size() == 1 && v[0].sel.disable[0] == "Limit RAM");
    CHECK(v[0].sel.enable.size() == 1 && v[0].sel.enable[0] == "Alt");
    CHECK(v[1].path == "/abs/y.JMP" && v[1].sel.enable.empty());
}

int main() {
    test_parse();
    test_apply();
    test_enabled();
    if (g_failures) { printf("%d failure(s)\n", g_failures); return 1; }
    printf("all passed\n");
    return 0;
}
