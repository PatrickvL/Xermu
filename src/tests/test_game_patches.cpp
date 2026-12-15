// test_game_patches.cpp — the .JMP parser and applier (src/systems/microsoft/xbox/hle/game_patches.hpp).
#include "systems/microsoft/xbox/hle/game_patches.hpp"
#include "systems/microsoft/xbox/hle/game_patch_boot.hpp"
#include "systems/microsoft/xbox/media/disc.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>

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


// --- IPS / BPS ------------------------------------------------------------

static void bps_num(std::vector<uint8_t>& o, uint64_t v) {
    for (;;) {
        const uint8_t x = v & 0x7F;
        v >>= 7;
        if (!v) { o.push_back(0x80 | x); return; }
        o.push_back(x);
        --v;
    }
}
static void put32(std::vector<uint8_t>& o, uint32_t v) { for (int i = 0; i < 4; ++i) o.push_back(uint8_t(v >> (8 * i))); }

// A BPS from `src` to `dst` (same size): SourceRead runs, TargetRead for
// changed bytes, and one TargetCopy (RLE of the last byte written).
static std::vector<uint8_t> make_bps(const std::vector<uint8_t>& src, const std::vector<uint8_t>& dst) {
    std::vector<uint8_t> p = {'B', 'P', 'S', '1'};
    bps_num(p, src.size()); bps_num(p, dst.size()); bps_num(p, 0);
    size_t i = 0;
    int64_t tgt_rel = 0;
    while (i < dst.size()) {
        size_t j = i;
        if (src[i] == dst[i]) {
            while (j < dst.size() && src[j] == dst[j]) ++j;
            bps_num(p, ((j - i - 1) << 2) | 0);
        } else if (i > 0 && dst[i] == dst[i - 1] && i + 1 < dst.size() && dst[i + 1] == dst[i - 1] && src[i] != dst[i]) {
            while (j < dst.size() && dst[j] == dst[i - 1] && src[j] != dst[j]) ++j;
            bps_num(p, ((j - i - 1) << 2) | 3);
            const int64_t d = int64_t(i - 1) - tgt_rel;
            bps_num(p, uint64_t(d < 0 ? (-d << 1) | 1 : d << 1));
            tgt_rel = int64_t(i - 1) + int64_t(j - i);
        } else {
            while (j < dst.size() && src[j] != dst[j]) ++j;
            bps_num(p, ((j - i - 1) << 2) | 1);
            p.insert(p.end(), dst.begin() + long(i), dst.begin() + long(j));
        }
        i = j;
    }
    put32(p, crc32(src.data(), src.size()));
    put32(p, crc32(dst.data(), dst.size()));
    put32(p, crc32(p.data(), p.size()));
    return p;
}

static void test_ips_bps() {
    printf("=== ips / bps ===\n");
    std::vector<uint8_t> x = make_xbe(0x4D530064u);
    // IPS: a record, an RLE record, a record past the end, EOF.
    std::vector<uint8_t> ips = {'P', 'A', 'T', 'C', 'H', 0x00, 0x02, 0x00, 0x00, 0x02, 0x11, 0x22,
                                0x00, 0x02, 0x10, 0x00, 0x00, 0x00, 0x03, 0x77,
                                0x00, 0x04, 0x00, 0x00, 0x01, 0x99, 'E', 'O', 'F'};
    CHECK(is_ips(ips));
    std::vector<uint8_t> y = x;
    ApplyResult r = apply_ips(y, ips);
    CHECK(r.applied && r.records == 3);
    CHECK(y[0x200] == 0x11 && y[0x201] == 0x22 && y[0x210] == 0x77 && y[0x212] == 0x77 && y[0x213] == 0);
    CHECK(y.size() == 0x401 && y[0x400] == 0x99);
    std::vector<uint8_t> cut(ips.begin(), ips.end() - 3);   // no EOF: refused, untouched
    y = x;
    CHECK(!apply_ips(y, cut).applied && y == x);

    // BPS: source checked, target checked.
    std::vector<uint8_t> dst = x;
    dst[0x200] = 0x90; dst[0x201] = 0x90; dst[0x202] = 0x90; dst[0x203] = 0x90; dst[0x300] = 0x55;
    const std::vector<uint8_t> bps = make_bps(x, dst);
    BpsInfo b;
    CHECK(bps_info(bps, b) && b.source_size == x.size() && b.source_crc == crc32(x.data(), x.size()));
    y = x;
    r = apply_bps(y, bps);
    CHECK(r.applied && y == dst);
    CHECK(!apply_bps(y, bps).applied);                 // already patched: source CRC differs
    std::vector<uint8_t> bad = bps;
    bad[10] ^= 1;
    y = x;
    CHECK(!apply_bps(y, bad).applied && y == x);       // damaged patch

    // BPS on a copy whose certificate media / region were rewritten: the
    // patch applies and the copy's own field values stay.
    std::vector<uint8_t> h = x;
    const uint32_t media1 = 0x400001FFu, region1 = 7;
    std::memcpy(h.data() + 0x180 + 0x9C, &media1, 4);
    std::memcpy(h.data() + 0x180 + 0xA0, &region1, 4);
    r = apply_bps(h, bps);
    CHECK(r.applied && h[0x200] == 0x90 && h[0x300] == 0x55);
    uint32_t m = 0;
    std::memcpy(&m, h.data() + 0x180 + 0x9C, 4);
    CHECK(m == media1);

    // enabled.txt title binding round trip.
    Enabled e;
    e.path = "sources/a/b.ips";
    e.title_id = 0x4541005Eu;
    e.sel.disable = {"Limit RAM"};
    auto v = parse_enabled(format_enabled(e));
    CHECK(v.size() == 1 && v[0].path == e.path && v[0].title_id == e.title_id && v[0].sel.disable == e.sel.disable);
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

// Guest-kernel boots: the DVD image overlay (game_patch_boot.hpp).
static void test_disc_overlay() {
    printf("=== disc overlay ===\n");
    namespace fs = std::filesystem;
    // diff_runs / OverlayFile on their own.
    std::vector<uint8_t> a(64, 0), b = a;
    b[3] = 1; b[10] = 2; b[60] = 3;
    auto runs = systems::xbox::diff_runs(a, b, 8);
    CHECK(runs.size() == 2 && runs[0].first == 3 && runs[0].second.size() == 8 && runs[1].first == 60);
    std::map<uint64_t, std::vector<uint8_t>> m;
    for (auto& r : runs) m[100 + r.first] = r.second;
    std::vector<uint8_t> base(256, 0xEE);
    systems::xbox::OverlayFile o(std::make_shared<vfs::MemFile>(base), m);
    std::vector<uint8_t> got(20);
    CHECK(o.read(95, got.data(), got.size()) == 20);
    CHECK(got[0] == 0xEE && got[8] == 1 && got[9] == 0 && got[15] == 2 && got[16] == 0xEE);

    // A disc built from a folder holding the title, with a patch enabled.
    const fs::path tmp = fs::temp_directory_path() / ("xermu_test_patches_" + std::to_string(::time(nullptr)) + "_" + std::to_string(rand()));
    fs::create_directories(tmp / "disc");
    fs::create_directories(tmp / "patches");
    std::vector<uint8_t> x = make_xbe(0x4D530064u);
    x.resize(0x3000, 0x11);
    { std::ofstream f(tmp / "disc" / "default.xbe", std::ios::binary); f.write(reinterpret_cast<const char*>(x.data()), std::streamsize(x.size())); }
    { std::ofstream f(tmp / "disc" / "other.bin", std::ios::binary); f << "data"; }
    { std::ofstream(tmp / "patches" / "p.jmp") << "#Jay's Magic Patcher\nversion=4D530064\n#Default.xbe - 16:9\n0x200:9090\n0x2FF0:CAFE\n"; }
    { std::ofstream(tmp / "patches" / "enabled.txt") << "p.jmp\n"; }
#ifdef _WIN32
    _putenv_s("XERMU_PATCH_DIR", (tmp / "patches").string().c_str());
#else
    setenv("XERMU_PATCH_DIR", (tmp / "patches").string().c_str(), 1);
#endif
    systems::xbox::media::Disc disc;
    std::string err;
    CHECK(systems::xbox::media::open_disc((tmp / "disc").string(), disc, err));
    std::vector<std::string> said;
    auto say = [&](const char* s) { said.push_back(s); };
    vfs::FilePtr img = systems::xbox::patch_disc_image(disc.image, say);
    CHECK(img != disc.image && img->size() == disc.image->size());
    xbe::XisoImage iso;
    xbe::XisoImage::Entry e;
    CHECK(iso.open(img, "disc", err) && iso.lookup("default.xbe", e) && e.size == x.size());
    std::vector<uint8_t> back(e.size);
    CHECK(iso.read(e, 0, back.data(), back.size()) == back.size());
    std::vector<uint8_t> want = x;
    want[0x200] = 0x90; want[0x201] = 0x90; want[0x2FF0] = 0xCA; want[0x2FF1] = 0xFE;
    CHECK(back == want);
    CHECK(!said.empty() && said.back().find("serves 1 patched XBE") != std::string::npos);

    // A patch that grows the XBE: it moves past the image's end, also in a
    // subdirectory, and the directory entries point there.
    fs::create_directories(tmp / "disc" / "sub");
    std::vector<uint8_t> x2 = make_xbe(0x4D530064u);
    x2.resize(0x1234, 0x22);
    { std::ofstream f(tmp / "disc" / "sub" / "extra.xbe", std::ios::binary); f.write(reinterpret_cast<const char*>(x2.data()), std::streamsize(x2.size())); }
    { std::ofstream(tmp / "patches" / "p.jmp") << "#Jay's Magic Patcher\nversion=4D530064\n#Grow\nAPPEND:0102\n"; }
    systems::xbox::media::Disc disc2;
    CHECK(systems::xbox::media::open_disc((tmp / "disc").string(), disc2, err));
    said.clear();
    img = systems::xbox::patch_disc_image(disc2.image, say);
    CHECK(img != disc2.image && img->size() > disc2.image->size() && img->size() % 2048 == 0);
    CHECK(!said.empty() && said.back().find("serves 2 patched XBE") != std::string::npos &&
          said.back().find("past its end") != std::string::npos);
    xbe::XisoImage iso2;
    CHECK(iso2.open(img, "disc", err));
    for (auto [path, orig] : {std::pair<const char*, std::vector<uint8_t>*>{"default.xbe", &x}, {"sub/extra.xbe", &x2}}) {
        std::vector<uint8_t> w = *orig;
        w.push_back(0x01); w.push_back(0x02);
        xbe::XisoImage::Entry g;
        CHECK(iso2.lookup(path, g) && g.size == w.size());
        std::vector<uint8_t> rb(g.size);
        CHECK(iso2.read(g, 0, rb.data(), rb.size()) == rb.size() && rb == w);
    }
    {
        xbe::XisoImage::Entry g;
        char data[4] = {};
        CHECK(iso2.lookup("other.bin", g) && iso2.read(g, 0, data, 4) == 4 && memcmp(data, "data", 4) == 0);
    }
    CHECK(systems::xbox::disc_xbes(iso2).size() == 2 && systems::xbox::disc_xbes(iso2)[1].path == "sub/extra.xbe");

    // Another title's patch: the XBE is not even read whole.
    { std::ofstream(tmp / "patches" / "p.jmp") << "#Jay's Magic Patcher\nversion=41430002\n#r\n0x200:90\n"; }
    said.clear();
    CHECK(systems::xbox::patch_disc_image(disc.image, say) == disc.image && said.empty());
    CHECK(!xbe::patches::may_apply((tmp / "patches").string(), 0x4D530064u));
    CHECK(xbe::patches::may_apply((tmp / "patches").string(), 0x41430002u));

    // Online: nothing applies.
    { std::ofstream(tmp / "patches" / "p.jmp") << "#Jay's Magic Patcher\nversion=4D530064\n#r\n0x200:90\n"; }
    {
        systems::xbox::OnlineSession net;
        net.begin();
        said.clear();
        CHECK(systems::xbox::patch_disc_image(disc.image, say) == disc.image);
        CHECK(!said.empty() && said.back().find("off while the network is on") != std::string::npos);
    }
    std::error_code ec;
    fs::remove_all(tmp, ec);
}

static void test_video_modes() {
    printf("=== video modes ===\n");
    using xbe::patches::video_modes_of_patch;
    CHECK(video_modes_of_patch("a/Rayman - Arena {Widescreen} (NTSC) [icup321].JMP") == 0x01);
    CHECK(video_modes_of_patch("16-9 Widescreen Patches/Rayman Arena (16-9 Widescreen Patch).ips") == 0x01);
    CHECK(video_modes_of_patch("Zapper {720p} (NTSC) [SPPV].JMP") == 0x03);
    CHECK(video_modes_of_patch("x/Some Game (720p Patch) (16-9) (64 MB).ips") == 0x03);
    CHECK(video_modes_of_patch("Game {480p} (PAL).JMP") == 0x08);
    CHECK(video_modes_of_patch("Game {1080i}.JMP") == 0x05);
    CHECK(video_modes_of_patch("Halo - Combat Evolved (60 FPS Patch).ips") == 0);
    CHECK(video_modes_of_patch("Widescreen Patches/Halo {Misc}.JMP") == 0);    // the folder does not count

    // Only applied patches count.
    namespace fs = std::filesystem;
    const fs::path tmp = fs::temp_directory_path() / ("xermu_test_vmodes_" + std::to_string(::time(nullptr)) + "_" + std::to_string(rand()));
    fs::create_directories(tmp);
    { std::ofstream(tmp / "g {Widescreen}.jmp") << "#Jay's Magic Patcher\nversion=4D530064\n#r\n0x200:90\n"; }
    { std::ofstream(tmp / "o {720p}.jmp") << "#Jay's Magic Patcher\nversion=41430002\n#r\n0x200:90\n"; }
    { std::ofstream(tmp / "enabled.txt") << "g {Widescreen}.jmp\no {720p}.jmp\n"; }
    std::vector<uint8_t> x = make_xbe(0x4D530064u);
    x.resize(0x1000, 0);
    int modes = 0;
    CHECK(xbe::patches::apply_enabled(x, "default.xbe", tmp.string(), [](const char*) {}, &modes) == 1);
    CHECK(modes == 0x01);
    std::error_code ec;
    fs::remove_all(tmp, ec);
}

static void test_targets() {
    printf("=== targets ===\n");
    using namespace xbe::patches;
    std::vector<uint8_t> x = make_xbe(0x42530005u);
    x.resize(0x1000, 0);
    x[0x800] = 0xAA; x[0x801] = 0xBB;
    x[0x900] = 0x11; x[0x901] = 0x22;   // already the replacement of record 3
    const char* jmp = "#Jay's Magic Patcher\nversion=42530005\n"
                      "#Apply to Default.xbe | Header edit\nAABB\nCCDD\n"
                      "#Apply to morrowind.xbe\nAABB\nEEFF\n"
                      "#In place\n0102\n1122\n";
    JmpFile f;
    std::string err;
    CHECK(parse_jmp(jmp, f, err));
    CHECK(f.records.size() == 3 && f.records[0].target_xbe == "default.xbe" && f.records[1].target_xbe == "morrowind.xbe" &&
          f.records[2].target_xbe.empty());
    std::vector<uint8_t> d = x;
    ApplyResult r = apply(d, "Default.xbe", f);
    CHECK(r.applied && r.records == 2 && d[0x800] == 0xCC && d[0x801] == 0xDD && d[0x900] == 0x11);
    std::vector<uint8_t> m = x;
    r = apply(m, "Morrowind.xbe", f);
    CHECK(r.applied && r.records == 2 && m[0x800] == 0xEE && m[0x801] == 0xFF);

    // A file-wide target from the notes.
    JmpFile g;
    CHECK(parse_jmp("#Jay's Magic Patcher\nversion=42530005\nnotes=Must be applied to \"Morrowind.xbe\" (not Default.xbe)\n#r\nAABB\n0000\n",
                    g, err));
    CHECK(g.target_xbe == "morrowind.xbe");
    std::vector<uint8_t> d2 = x;
    CHECK(!apply(d2, "default.xbe", g).applied && d2 == x);
    std::vector<uint8_t> m2 = x;
    CHECK(apply(m2, "morrowind.xbe", g).applied && m2[0x800] == 0);

    // A certificate edit (allowed media +0x9C, region +0xA0) on a copy
    // whose fields are not the release's: the context around them decides.
    std::vector<uint8_t> h = make_xbe(0x42530005u);
    const uint32_t hd_media = 0x400001FF, hd_region = 7, after = 0xAA55AA55;   // bytes 55 AA 55 AA
    std::memcpy(h.data() + 0x180 + 0x9C, &hd_media, 4);
    std::memcpy(h.data() + 0x180 + 0xA0, &hd_region, 4);
    std::memcpy(h.data() + 0x180 + 0xA4, &after, 4);
    JmpFile c;
    CHECK(parse_jmp("#Jay's Magic Patcher\nversion=42530005\n#Header edit\n"
                    "020000000100000055AA55AA\nFF0100C00700000055AA55AA\n", c, err));
    r = apply(h, "default.xbe", c);
    uint32_t media = 0, region = 0;
    std::memcpy(&media, h.data() + 0x180 + 0x9C, 4);
    std::memcpy(&region, h.data() + 0x180 + 0xA0, 4);
    CHECK(r.applied && media == 0xC00001FF && region == 7);
    // The context must match: a record whose other bytes differ still fails.
    JmpFile c2;
    CHECK(parse_jmp("#Jay's Magic Patcher\nversion=42530005\n#Header edit\n"
                    "020000000100000012345678\nFF0100C00700000012345678\n", c2, err));
    std::vector<uint8_t> h2 = h;
    CHECK(!apply(h2, "default.xbe", c2).applied && h2 == h);
}

int main() {
    test_parse();
    test_apply();
    test_enabled();
    test_ips_bps();
    test_disc_overlay();
    test_video_modes();
    test_targets();
    if (g_failures) { printf("%d failure(s)\n", g_failures); return 1; }
    printf("all passed\n");
    return 0;
}
