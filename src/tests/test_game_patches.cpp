// test_game_patches.cpp — the .JMP parser and applier (src/systems/microsoft/xbox/hle/game_patches.hpp),
// the rules of which patches a title gets (game_patch_rules.hpp) and trainers (trainer.hpp).
#include "cpu/executor.hpp"
#include "test_executor.hpp"
#include "systems/microsoft/xbox/hle/game_patches.hpp"
#include "systems/microsoft/xbox/hle/game_patch_boot.hpp"
#include "systems/microsoft/xbox/hle/game_patch_rules.hpp"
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
    const fs::path src = tmp / "patches" / "sources" / "t";
    fs::create_directories(src);
    const fs::path pj = src / "p {Widescreen}.jmp";   // Widescreen, set to automatic below
    std::vector<uint8_t> x = make_xbe(0x4D530064u);
    x.resize(0x3000, 0x11);
    { std::ofstream f(tmp / "disc" / "default.xbe", std::ios::binary); f.write(reinterpret_cast<const char*>(x.data()), std::streamsize(x.size())); }
    { std::ofstream f(tmp / "disc" / "other.bin", std::ios::binary); f << "data"; }
    { std::ofstream(tmp / "patches" / "patches.ini") << "[categories]\nwidescreen = auto\n"; }
    { std::ofstream(pj) << "#Jay's Magic Patcher\nversion=4D530064\n#Default.xbe - 16:9\n0x200:9090\n0x2FF0:CAFE\n"; }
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
    { std::ofstream(pj) << "#Jay's Magic Patcher\nversion=4D530064\n#Grow\nAPPEND:0102\n"; }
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
    { std::ofstream(pj) << "#Jay's Magic Patcher\nversion=41430002\n#r\n0x200:90\n"; }
    said.clear();
    CHECK(systems::xbox::patch_disc_image(disc.image, say) == disc.image && said.empty());
    CHECK(!Planner((tmp / "patches").string()).may_apply(0x4D530064u));
    CHECK(Planner((tmp / "patches").string()).may_apply(0x41430002u));

    // Online: a widescreen patch applies, a frame rate one does not (and says why).
    { std::ofstream(pj) << "#Jay's Magic Patcher\nversion=4D530064\n#r\n0x200:90\n"; }
    { std::ofstream(src / "f {60FPS}.jmp") << "#Jay's Magic Patcher\nversion=4D530064\n#r\n0x204:90\n"; }
    { std::ofstream(tmp / "patches" / "patches.ini") << "[categories]\nwidescreen = auto\nframerate = auto\n"; }
    {
        systems::xbox::OnlineSession net;
        net.begin();
        said.clear();
        vfs::FilePtr on = systems::xbox::patch_disc_image(disc.image, say);
        CHECK(on != disc.image);
        bool fps_off = false;
        for (const std::string& l : said) fps_off |= l.find("60FPS off in online play (fair play)") != std::string::npos;
        CHECK(fps_off);
        xbe::XisoImage iso3;
        xbe::XisoImage::Entry g;
        std::vector<uint8_t> rb(x.size());
        CHECK(iso3.open(on, "disc", err) && iso3.lookup("default.xbe", g) && iso3.read(g, 0, rb.data(), rb.size()) == rb.size());
        CHECK(rb[0x200] == 0x90 && rb[0x204] == x[0x204]);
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
    fs::create_directories(tmp / "sources" / "t");
    { std::ofstream(tmp / "sources" / "t" / "g {Widescreen}.jmp") << "#Jay's Magic Patcher\nversion=4D530064\n#r\n0x200:90\n"; }
    { std::ofstream(tmp / "sources" / "t" / "o {720p}.jmp") << "#Jay's Magic Patcher\nversion=41430002\n#r\n0x200:90\n"; }
    { std::ofstream(tmp / "patches.ini") << "[categories]\nwidescreen = auto\nhd = auto\n"; }
    std::vector<uint8_t> x = make_xbe(0x4D530064u);
    x.resize(0x1000, 0);
    int modes = 0;
    const Planner pl(tmp.string());
    auto quiet = [](const char*) {};
    CHECK(xbe::patches::apply_list(x, "default.xbe", tmp.string(), pl.plan(x, false, quiet), quiet, &modes) == 1);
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

// Which patches a title gets (game_patch_rules.hpp).
static void test_rules() {
    printf("=== rules ===\n");
    // Categories from kind, notes, folder, records.
    CHECK(categorize("Widescreen", "", "", {"Widescreen", "Center HUD Elements"}) == Category::Widescreen);
    CHECK(categorize("16-9 Widescreen Patch", "", "16-9 Widescreen Patches", {}) == Category::Widescreen);
    CHECK(categorize("720p", "", "", {}) == Category::Hd);
    CHECK(categorize("480i Fix", "480i Fix", "", {}) == Category::Hd);
    CHECK(categorize("480p Patch", "", "480p (Progressive Scan) Patches", {}) == Category::Hd);
    CHECK(categorize("Misc", "60 FPS", "", {}) == Category::FrameRate);
    CHECK(categorize("60 FPS Patch", "", "60 FPS Patches", {}) == Category::FrameRate);
    CHECK(categorize("21x9 & 60FPS", "", "", {}) == Category::FrameRate);
    CHECK(categorize("Misc", "Translation Mod.<br>Step 1. Patch the default.xbe<br>Step 2. Download the mod", "", {}) == Category::Translations);
    CHECK(categorize("Misc", "Cutscene Bars Fix", "", {}) == Category::BugFixes);
    CHECK(categorize("Misc", "Fixes crash when Xbox dashboard has 720p enabled", "", {}) == Category::BugFixes);
    CHECK(categorize("Misc", "HDD Fix", "", {}) == Category::Other);
    CHECK(categorize("Misc", "File Name Fix [FATX limitation].<br>download these patched files", "", {}) == Category::Other);
    CHECK(categorize("Misc", "Increases FOV a little bit.", "", {}) == Category::Other);
    CHECK(categorize("Widescreen", "", "", {"Widescreen", "FOV"}) == Category::Other);   // widens the view: an advantage
    CHECK(categorize("16-9 FOV Fix", "", "16-9 Widescreen Patches", {}) == Category::Other);
    CHECK(categorize("Reflux Face Fix", "", "Miscellaneous Patches", {}) == Category::BugFixes);
    CHECK(categorize("Fairy Council Windows Fix", "Rayman 3 - Hoodlum Havoc (Fairy Council Windows Fix) (Apply to intro_17.lvl).ips",
                     "Miscellaneous Patches", {}) == Category::Other);
    CHECK(categorize("16-9 Widescreen Patch", "Panzer Dragoon (16-9 Widescreen Patch) (Apply to PD1.xbe).ips", "16-9 Widescreen Patches", {}) ==
          Category::Widescreen);
    CHECK(categorize("Force High LOD Patch", "", "Miscellaneous Patches", {}) == Category::Other);
    CHECK(categorize("Infinite Health Trainer", "", "", {}) == Category::Cheats);

    // patches.ini round trip.
    Choices ch;
    CHECK(ch.mode_of(Category::Widescreen) == Mode::Pick && ch.mode_of(Category::BugFixes) == Mode::Auto);
    ch.mode[size_t(Category::Widescreen)] = Mode::Auto;
    CHECK(ch.mode_of(Category::Hd) == Mode::Pick && ch.mode_of(Category::FrameRate) == Mode::Pick);
    ch.mode[size_t(Category::Hd)] = Mode::Auto;
    ch.mode[size_t(Category::Cheats)] = Mode::Auto;   // never auto
    CHECK(ch.mode_of(Category::Cheats) == Mode::Pick);
    TitleChoices& t = ch.titles[0x4D530064u];
    t.cat[size_t(Category::FrameRate)] = Override::On;
    t.pick[size_t(Category::Widescreen)] = "sources/a/W 16-10.ips";
    t.patch["sources/a/Fix = 2.jmp"] = Override::Off;
    t.records["sources/a/W.jmp"].disable = {"Limit RAM"};
    ch.titles[0x12345678u];   // empty: not written
    const Choices back = parse_choices(format_choices(ch));
    CHECK(back.mode_of(Category::Hd) == Mode::Auto && back.mode_of(Category::Widescreen) == Mode::Auto);
    CHECK(back.titles.size() == 1);
    const TitleChoices& b = back.title(0x4D530064u);
    CHECK(b.cat[size_t(Category::FrameRate)] == Override::On && b.cat[size_t(Category::Widescreen)] == Override::Settings);
    CHECK(b.pick[size_t(Category::Widescreen)] == "sources/a/W 16-10.ips");
    CHECK(b.patch.size() == 1 && b.patch.at("sources/a/Fix = 2.jmp") == Override::Off);
    CHECK(b.records.size() == 1 && b.records.at("sources/a/W.jmp").disable == std::vector<std::string>{"Limit RAM"});

    // The decision: category setting x per-game choice x rival pick x online.
    const uint32_t tid = 0x4D530064u;
    const std::vector<Candidate> cands = {
        {"w169.jmp", Category::Widescreen, true}, {"w1610.jmp", Category::Widescreen, true},
        {"w.ips", Category::Widescreen, false},   {"fix1.jmp", Category::BugFixes, true},
        {"fix2.ips", Category::BugFixes, false},  {"fps.jmp", Category::FrameRate, true},
        {"cheat.jmp", Category::Cheats, true},
    };
    auto use = [&](const Choices& c, bool online) {
        std::string s;
        for (const Decision& d : resolve(cands, c, tid, online)) s += d.use == Use::On ? 'O' : d.use == Use::FirstFit ? 'F' : '-';
        return s;
    };
    CHECK(use(Choices(), false) == "---O---");   // defaults: only verified fixes automatic
    Choices d0;   // widescreen + fixes automatic, verified only
    d0.mode[size_t(Category::Widescreen)] = Mode::Auto;
    CHECK(use(d0, false) == "FF-O---");
    const auto r0 = resolve(cands, d0, tid, false);
    CHECK(r0[0].why == Why::Settings && r0[2].why == Why::Unverified && r0[5].why == Why::Settings);
    Choices d1 = d0;   // a rival picked: that one only, even an IPS
    d1.titles[tid].pick[size_t(Category::Widescreen)] = "w.ips";
    CHECK(use(d1, false) == "--OO---");
    CHECK(resolve(cands, d1, tid, false)[0].why == Why::NotPicked);
    Choices d2 = d0;   // widescreen never for this game, frame rate always, a fix off, the IPS fix on, a cheat on
    d2.titles[tid].cat[size_t(Category::Widescreen)] = Override::Off;
    d2.titles[tid].cat[size_t(Category::FrameRate)] = Override::On;
    d2.titles[tid].patch["fix1.jmp"] = Override::Off;
    d2.titles[tid].patch["fix2.ips"] = Override::On;
    d2.titles[tid].patch["cheat.jmp"] = Override::On;
    CHECK(use(d2, false) == "----OFO");
    CHECK(resolve(cands, d2, tid, false)[0].why == Why::ThisGame);
    Choices d3 = d0;   // "Only for games I pick" everywhere: nothing
    for (Mode& m : d3.mode) m = Mode::Pick;
    CHECK(use(d3, false) == "-------");
    Choices d4 = d3;   // a category always on for a game: still not its IPS (only when picked itself)
    d4.titles[tid].cat[size_t(Category::Widescreen)] = Override::On;
    CHECK(use(d4, false) == "FF-----" && resolve(cands, d4, tid, false)[2].why == Why::Unverified);
    // Online: widescreen and HD only.
    CHECK(use(d2, true) == "-------" && use(d0, true) == "FF-----");
    const auto ro = resolve(cands, d2, tid, true);
    CHECK(ro[3].why == Why::Online && ro[5].why == Why::Online && ro[6].why == Why::Online && ro[0].why == Why::ThisGame);
    // Another title's choices do not count.
    CHECK(use(d2, false) != std::string(resolve(cands, d2, tid + 1, false).size(), '-') && use(d0, false) == "FF-O---");

    // The summary.
    CHECK(summary({}) == "Patches: none");
    CHECK(summary({{"Widescreen", Why::Settings}, {"Fix", Why::Settings}}) == "Patches: Widescreen, Fix (from Settings)");
    CHECK(summary({{"Widescreen", Why::Settings}, {"60 FPS", Why::ThisGame}}, {Category::FrameRate}) ==
          "Patches: Widescreen (from Settings); 60 FPS (this game); Frame rate off in online play (fair play)");
    PatchEntry e;
    e.kind = "16-9 Widescreen Patch";
    e.cat = Category::Widescreen;
    CHECK(short_label(e) == "16:9 Widescreen");
    e.kind = "Misc";
    e.cat = Category::BugFixes;
    CHECK(short_label(e) == "Fix");

    // enabled.txt of earlier releases: each patch always on for its game.
    std::vector<PatchEntry> db(2);
    db[0].rel = "sources/a/W {Widescreen}.jmp"; db[0].cat = Category::Widescreen; db[0].title_id = tid;
    db[1].rel = "sources/a/F.ips"; db[1].cat = Category::BugFixes;
    Choices m;
    CHECK(migrate_enabled(parse_enabled("sources/a/W {Widescreen}.jmp | -Alt\nsources/a/F.ips | title=41430002\nsources/gone.jmp\n"), db, m));
    CHECK(m.title(tid).cat[size_t(Category::Widescreen)] == Override::On && m.title(tid).pick[size_t(Category::Widescreen)] == db[0].rel);
    CHECK(m.title(tid).records.at(db[0].rel).disable == std::vector<std::string>{"Alt"});
    CHECK(m.title(0x41430002u).patch.at(db[1].rel) == Override::On);
    CHECK(!migrate_enabled({}, db, m));

    // A patch directory: the planner finds, resolves and moves enabled.txt in.
    namespace fs = std::filesystem;
    const fs::path tmp = fs::temp_directory_path() / ("xermu_test_rules_" + std::to_string(::time(nullptr)) + "_" + std::to_string(rand()));
    fs::create_directories(tmp / "sources" / "t");
    { std::ofstream(tmp / "sources" / "t" / "A {Widescreen}.jmp") << "#Jay's Magic Patcher\nversion=4D530064\n#r\n0x200:01\n"; }
    { std::ofstream(tmp / "sources" / "t" / "B {Widescreen}.jmp") << "#Jay's Magic Patcher\nversion=4D530064\n#r\n0x200:02\n"; }
    { std::ofstream(tmp / "sources" / "t" / "C {720p}.jmp") << "#Jay's Magic Patcher\nversion=4D530064\n#r\n0x201:03\n"; }
    { std::ofstream(tmp / "enabled.txt") << "sources/t/C {720p}.jmp\n"; }
    { std::ofstream(tmp / "patches.ini") << "[categories]\nwidescreen = auto\n"; }
    std::vector<uint8_t> x = make_xbe(tid);
    auto quiet = [](const char*) {};
    {
        const Planner pl(tmp.string());
        CHECK(fs::exists(tmp / "enabled.txt.migrated") && !fs::exists(tmp / "enabled.txt") && fs::exists(tmp / "patches.ini"));
        CHECK(pl.db().size() == 3 && pl.db()[2].cat == Category::Hd);
        std::vector<uint8_t> y = x;
        CHECK(apply_list(y, "default.xbe", tmp.string(), pl.plan(y, false, quiet), quiet) == 2);   // A (first rival), C (migrated)
        CHECK(y[0x200] == 0x01 && y[0x201] == 0x03);
    }
    {   // A rival that does not fit: the next one applies.
        { std::ofstream(tmp / "sources" / "t" / "A {Widescreen}.jmp") << "#Jay's Magic Patcher\nversion=4D530064\n#r\n0x9000:01\n"; }
        const Planner pl(tmp.string());
        std::vector<uint8_t> y = x;
        CHECK(apply_list(y, "default.xbe", tmp.string(), pl.plan(y, false, quiet), quiet) == 2 && y[0x200] == 0x02);
    }
    std::error_code ec;
    fs::remove_all(tmp, ec);
}

// ------------------------------- Trainers ----------------------------------

// A synthetic .etm as the real ones are laid out: header, code at 0x23
// (the entry), title IDs, option bytes, text table, strings.
static std::vector<uint8_t> make_etm(const std::vector<uint8_t>& code, const std::vector<std::string>& texts,
                                     const std::vector<uint32_t>& tids) {
    std::vector<uint8_t> f(0x23, 0);
    auto put = [&](size_t at, uint32_t v) { std::memcpy(f.data() + at, &v, 4); };
    auto add32 = [&](uint32_t v) { f.insert(f.end(), {uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16), uint8_t(v >> 24)}); };
    f[4] = 1;
    put(0x06, 0x23);
    put(0x16, 0x23);
    f.insert(f.end(), code.begin(), code.end());
    put(0x12, uint32_t(f.size()));
    for (uint32_t t : tids) add32(t);
    add32(0);
    put(0x0A, uint32_t(f.size()));
    f.resize(f.size() + (texts.size() > 2 ? texts.size() - 2 : 0), 0);
    put(0x0E, uint32_t(f.size()));
    const size_t table = f.size();
    f.resize(f.size() + 4 * (texts.size() + 1), 0);
    for (size_t i = 0; i < texts.size(); ++i) {
        put(table + 4 * i, uint32_t(f.size()));
        f.insert(f.end(), texts[i].begin(), texts[i].end());
        f.push_back(0);
    }
    put(0, uint32_t(f.size()));
    return f;
}

static void test_trainer_parse() {
    printf("trainers: .etm header, labels, option bytes, title IDs; bad files\n");
    const std::vector<uint8_t> code = {0xC3};
    const std::vector<uint8_t> f = make_etm(code, {"Game +2", "Trainer By Someone", "Inf Lives", "Inf\x01" "Ammo"}, {0x4D530064u, 0x4D530065u});
    Trainer t;
    std::string err;
    CHECK(parse_trainer(f, t, err));
    CHECK(t.name == "Game +2" && t.credits == "Trainer By Someone");
    CHECK(t.labels == (std::vector<std::string>{"Inf Lives", "Inf?Ammo"}));
    CHECK(t.title_ids == (std::vector<uint32_t>{0x4D530064u, 0x4D530065u}) && t.made_for(0x4D530065u) && !t.made_for(1));
    CHECK(t.entry == 0x23 && t.options == 0x23 + 1 + 12 && t.image == f);
    // Trailing bytes past the declared length are not the trainer's.
    std::vector<uint8_t> g = f;
    g.push_back(0xEE);
    CHECK(parse_trainer(g, t, err) && t.image == f);
    // Bad files: each one rejected, none read out of bounds.
    auto bad = [&](std::vector<uint8_t> b, const char* why) {
        Trainer u;
        std::string e;
        const bool ok = parse_trainer(b, u, e);
        if (ok || e.empty()) printf("  (bad file accepted: %s)\n", why);
        CHECK(!ok && !e.empty());
    };
    auto set32 = [](std::vector<uint8_t> b, size_t at, uint32_t v) { std::memcpy(b.data() + at, &v, 4); return b; };
    bad({}, "empty");
    bad(std::vector<uint8_t>(f.begin(), f.begin() + 0x19), "truncated header");
    bad(std::vector<uint8_t>(f.begin(), f.end() - 1), "truncated body (length says more)");
    bad(set32(f, 0, 0x10), "length below the header");
    bad(set32(f, 4, 2), "version 2");
    bad(set32(f, 0x0A, uint32_t(f.size())), "options outside");
    bad(set32(f, 0x0E, uint32_t(f.size()) - 2), "text table at the end");
    bad(set32(f, 0x12, 0xFFFFFFF0u), "title IDs outside");
    bad(set32(f, 0x16, 0x10), "entry in the header");
    bad(set32(f, 0x16, uint32_t(f.size())), "entry outside");
    {   // A text offset outside, an unterminated string, an unterminated table.
        uint32_t table;
        std::memcpy(&table, f.data() + 0x0E, 4);
        bad(set32(f, table + 4, 0x7FFFFFFF), "text outside");
        std::vector<uint8_t> u = f;
        u.back() = 'x';
        bad(u, "string unterminated");
        std::vector<uint8_t> v(f.begin(), f.begin() + table + 8);
        v = set32(v, 0, uint32_t(v.size()));
        bad(v, "table unterminated");
    }
    bad(make_etm(code, {"No IDs"}, {}), "no title ID");
    bad(make_etm(code, {}, {1}), "no name");
    {   // More labels than the file has bytes for option bytes.
        std::vector<uint8_t> h = make_etm(code, {"N", "C", "a", "b"}, {1});
        bad(set32(h, 0x0A, uint32_t(h.size()) - 1), "option bytes past the end");
    }
    // Every truncation of a good file fails cleanly.
    for (size_t n = 0; n < f.size(); ++n) {
        Trainer u;
        std::string e;
        CHECK(!parse_trainer(f.data(), n, u, e));
    }
}

// The blob on the CPU: the stub calls the trainer with EBP = EDX = its
// address, the trainer patches code that already ran (the JIT must drop
// its translation), and the title's entry starts with the registers,
// flags and stack it had.
static void test_trainer_run() {
    printf("trainers: the start stub on the CPU; the trainer's patch of translated code takes effect\n");
#if !defined(__x86_64__) && !defined(_M_X64)
    // Runs guest code; hosts without the x86-64 backend (doc/design/arm64-host.md) cannot.
    printf("  [skip] no CPU backend on this host\n");
#else
    constexpr uint32_t F = 0x3000, MAIN = 0x1000, ENTRY = 0x1100, BLOB = 0x6000, STACK = 0x8'0000;
    // Trainer: mov [0x5000], edx; mov [0x5004], ebp; cmp byte [ebp+opt], 0; je +7; mov byte [F+1], 2; ret
    const std::vector<uint8_t> code0 = {0x89, 0x15, 0x00, 0x50, 0x00, 0x00, 0x89, 0x2D, 0x04, 0x50, 0x00, 0x00,
                                        0x80, 0x7D, 0x00, 0x00, 0x74, 0x07, 0xC6, 0x05, 0x01, 0x30, 0x00, 0x00, 0x02, 0xC3};
    const std::vector<uint8_t> probe = make_etm(code0, {"T", "C", "Patch F"}, {1});
    Trainer t;
    std::string err;
    CHECK(parse_trainer(probe, t, err));
    std::vector<uint8_t> code = code0;
    code[14] = uint8_t(t.options);   // cmp byte [ebp + options], 0
    CHECK(parse_trainer(make_etm(code, {"T", "C", "Patch F"}, {1}), t, err));
    for (bool on : {true, false}) {
        const std::vector<uint8_t> blob = trainer_blob(t, {on}, ENTRY);
        CHECK(blob.size() == kTrainerStub + t.image.size() && blob[kTrainerStub + t.options] == (on ? 1 : 0));
        MmioMap mmio;
        auto stub_read = [](uint32_t, unsigned, void*) -> uint32_t { return 0; };
        auto stub_write = [](uint32_t, uint32_t, unsigned, void*) {};
        mmio.add(GUEST_RAM_SIZE, ~0u - GUEST_RAM_SIZE, stub_read, stub_write);
        auto exec = make_test_executor();
        CHECK(exec->init(&mmio));
        const uint8_t f[] = {0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3};   // mov eax, 1; ret
        // call F; mov [0x4000], eax; mov ebx, 0x12345678; mov esi, 0x9ABCDEF0; std; jmp BLOB
        const uint8_t main_[] = {0xE8, 0xFB, 0x1F, 0x00, 0x00, 0xA3, 0x00, 0x40, 0x00, 0x00, 0xBB, 0x78, 0x56, 0x34, 0x12,
                                 0xBE, 0xF0, 0xDE, 0xBC, 0x9A, 0xFD, 0xE9, 0xE6, 0x4F, 0x00, 0x00};
        // ENTRY: pushfd; pop dword [0x400C]; mov [0x4008], ebx; mov [0x4010], esi; mov [0x4014], esp; cld; call F; mov [0x4004], eax; ret
        const uint8_t entry[] = {0x9C, 0x8F, 0x05, 0x0C, 0x40, 0x00, 0x00, 0x89, 0x1D, 0x08, 0x40, 0x00, 0x00, 0x89, 0x35,
                                 0x10, 0x40, 0x00, 0x00, 0x89, 0x25, 0x14, 0x40, 0x00, 0x00, 0xFC, 0xE8, 0xE1, 0x1E, 0x00,
                                 0x00, 0xA3, 0x04, 0x40, 0x00, 0x00, 0xC3};
        exec->load_guest(F, f, sizeof f);
        exec->load_guest(MAIN, main_, sizeof main_);
        exec->load_guest(ENTRY, entry, sizeof entry);
        exec->load_guest(BLOB, blob.data(), blob.size());
        exec->ctx.gp[GP_ESP] = STACK;
        const uint32_t sentinel = 0xFFFFFFFFu;
        std::memcpy(exec->ram + STACK, &sentinel, 4);
        exec->ctx.eflags = 0x202;
        exec->run(MAIN, 100'000);
        auto rd = [&](uint32_t a) { uint32_t v; std::memcpy(&v, exec->ram + a, 4); return v; };
        CHECK(rd(0x4000) == 1);                    // F before the trainer
        CHECK(rd(0x4004) == (on ? 2u : 1u));       // F after it: patched only with the option on
        CHECK(rd(0x5000) == BLOB + kTrainerStub && rd(0x5004) == BLOB + kTrainerStub);   // EDX = EBP = the trainer
        CHECK(rd(0x4008) == 0x12345678u && rd(0x4010) == 0x9ABCDEF0u);   // registers kept
        CHECK((rd(0x400C) & 0x400) != 0);          // DF as the title left it (the stub's cld undone)
        CHECK(rd(0x4014) == STACK);                // the stack as at the jump
        exec->destroy();
    }
#endif
}

// Trainers in the patch directory: matched by title ID, never automatic,
// one picked for the game gives its blob with the options chosen; off in
// online play; never an XBE patch.
static void test_trainer_rules() {
    printf("trainers: matched by title ID, picked per game, options, online off\n");
    namespace fs = std::filesystem;
    using namespace systems::xbox;
    const uint32_t tid = 0x4D530064u;
    const fs::path tmp = fs::temp_directory_path() / ("xermu_test_trainers_" + std::to_string(::time(nullptr)) + "_" + std::to_string(rand()));
    fs::create_directories(tmp / "sources" / "etm");
    auto write = [&](const char* name, const std::vector<uint8_t>& d) {
        std::ofstream(tmp / "sources" / "etm" / name, std::ios::binary).write(reinterpret_cast<const char*>(d.data()), std::streamsize(d.size()));
    };
    write("Game p2.etm", make_etm({0xC3}, {"Game +2", "Trainer By X", "Inf Lives", "Inf Ammo"}, {0x11110001u, tid}));
    write("Other p1.etm", make_etm({0xC3}, {"Other +1", "Trainer By Y", "Inf Gold"}, {0x22220002u}));
    write("Broken.etm", std::vector<uint8_t>(10, 0));
    const std::vector<uint8_t> x = make_xbe(tid);
    const std::string rel = "sources/etm/Game p2.etm";
    std::vector<std::string> said;
    auto say = [&](const char* m) { said.push_back(m); };
    {
        const Planner pl(tmp.string());
        CHECK(pl.db().size() == 2);   // the broken one is no entry
        const PatchEntry& e = pl.db()[0];
        CHECK(e.fmt == Format::Etm && e.cat == Category::Cheats && e.game == "Game +2" && e.author == "Trainer By X");
        CHECK(e.made_for(tid) && e.made_for(0x11110001u) && !e.made_for(0x22220002u));
        CHECK(e.records == (std::vector<std::string>{"Inf Lives", "Inf Ammo"}) && e.records_default == (std::vector<bool>{true, true}));
        CHECK(pl.may_apply(tid) && !pl.may_apply(0x33330003u));
        const std::vector<Candidate> c = pl.candidates(x);
        CHECK(c.size() == 1 && c[0].rel == rel && c[0].verified);
        CHECK(pl.plan(x, false, say, true).empty());                 // never automatic
        CHECK(game_trainer(pl, x, 0x11000, say).empty());
    }
    // Picked for the game, one option off.
    Choices ch;
    ch.titles[tid].patch[rel] = Override::On;
    ch.titles[tid].records[rel].disable = {"Inf Ammo"};
    std::string err;
    CHECK(save_choices(tmp.string(), ch, err));
    {
        const Planner pl(tmp.string());
        CHECK(pl.plan(x, false, say).empty());                       // not an XBE patch
        std::vector<uint8_t> y = x;
        CHECK(apply_list(y, "default.xbe", tmp.string(), pl.plan(y, false, say, true), say) == 0 && y == x);
        said.clear();
        const std::vector<uint8_t> blob = game_trainer(pl, x, 0x11000, say);
        Trainer t;
        CHECK(parse_trainer(std::vector<uint8_t>(blob.begin() + kTrainerStub, blob.end()), t, err));
        CHECK(blob.size() == kTrainerStub + t.image.size());
        CHECK(blob[kTrainerStub + t.options] == 1 && blob[kTrainerStub + t.options + 1] == 0);
        uint32_t entry;
        std::memcpy(&entry, blob.data() + 25, 4);
        CHECK(entry == 0x11000);
        CHECK(!said.empty() && said.back().find("1 of 2 options on") != std::string::npos);
        // Another title's XBE gets nothing.
        CHECK(game_trainer(pl, make_xbe(0x22220002u), 0x11000, say).empty());
        // Online play: off, and said so.
        OnlineSession online;
        online.begin();
        said.clear();
        CHECK(game_trainer(pl, x, 0x11000, say).empty());
        CHECK(!said.empty() && said[0].find(kOnlineOff) != std::string::npos);
        online.end();
    }
    std::error_code ec;
    fs::remove_all(tmp, ec);
}

int main() {
    test_parse();
    test_apply();
    test_enabled();
    test_ips_bps();
    test_disc_overlay();
    test_video_modes();
    test_targets();
    test_rules();
    test_trainer_parse();
    test_trainer_run();
    test_trainer_rules();
    if (g_failures) { printf("%d failure(s)\n", g_failures); return 1; }
    printf("all passed\n");
    return 0;
}
