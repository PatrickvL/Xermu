// test_nv2a_line — aliased line coverage (src/gpu/shaders/nv2a_line.glsl,
// compiled here as C++ on the GLSL prelude), against lines a console drew
// (Emusyne hardware research, raddad772: probe px_lines and px_r17).
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <set>
#include <utility>

#include "gpu/nv2a_glsl_cpp.hpp"

namespace systems::inline microsoft::xbox {
namespace glsl {
struct Line {
#include "gpu/shaders/nv2a_line.glsl"
};
} // namespace glsl
} // namespace systems::xbox

using Px = std::set<std::pair<int, int>>;
static int g_bad = 0;
// The pixels of the line (x0, y0) -> (x1, y1) (pixels, snapped to 1/16, ties down) of w eighths.
static Px cover(double x0, double y0, double x1, double y1, int w = 8) {
    systems::xbox::glsl::Line l;
    auto s = [](double v) { return int(std::ceil(v * 16.0 - 0.5)); };
    Px p;
    for (int y = 0; y < 80; ++y)
        for (int x = 0; x < 80; ++x)
            if (l.nv_line_covers(s(x0), s(y0), s(x1), s(y1), w, x, y)) p.insert({x, y});
    return p;
}
static void check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL %s\n", what); ++g_bad; }
}
static Px run(int x0, int y, int x1) { Px p; for (int x = x0; x <= x1; ++x) p.insert({x, y}); return p; }

int main() {
    // px_r17: a horizontal line from x 0.5 to 32.5 covers pixels 0-31.
    check(cover(0.5, 3.5, 32.5, 3.5) == run(0, 3, 31), "horizontal: start pixel in, end pixel out");
    check(cover(32.5, 3.5, 0.5, 3.5) == run(1, 3, 32), "horizontal leftwards: start pixel in, end pixel out");
    // px_lines: an end at x = 24.0 is in column 24, at y = 24.0 in row 23.
    check(cover(24.0, 24.0, 40.0, 24.0) == run(24, 23, 39), "x-major at an integer y: row 23");
    Px v; for (int y = 23; y <= 38; ++y) v.insert({24, y});
    check(cover(24.0, 24.0, 24.0, 40.0) == v, "y-major from an integer y: rows 23-38 in column 24");
    // 24 + 17/32 draws as 24.5 (1/16 grid, ties down).
    check(cover(24.53125, 24.53125, 40.53125, 32.53125) == cover(24.5, 24.5, 40.5, 32.5), "ends on the 1/16 grid");
    // Ties across: the side the line comes from.
    check(cover(24.5, 24.5, 40.5, 32.5).count({25, 24}) == 1, "(16,8): the centre on the line at column 25 takes row 24");
    check(cover(24.5, 24.5, 8.5, 29.5).count({16, 27}) == 1, "(-16,5): column 16 takes row 27");
    check(cover(24.5, 24.5, 8.5, 17.5).count({16, 20}) == 1, "(-16,-7): column 16 takes row 20");
    check(cover(24.5, 24.5, 32.5, 40.5).count({25, 25}) == 1, "(8,16): row 25 takes column 25");
    check(cover(24.5, 24.5, 16.5, 40.5).count({24, 25}) == 1, "(-8,16): row 25 takes column 24");
    check(cover(24.5, 24.5, 40.5, 40.5).size() == 16, "diagonal: one pixel per step");
    // Widths: 2 pixels across rows 7-8, down columns 8-9; 4/8 leaves gaps in a slanted line.
    Px a = run(8, 7, 19), b = run(8, 8, 19); a.insert(b.begin(), b.end());
    check(cover(8.5, 8.5, 20.5, 8.5, 16) == a, "width 16 eighths across: rows 7 and 8");
    Px d; for (int y = 8; y <= 19; ++y) { d.insert({8, y}); d.insert({9, y}); }
    check(cover(8.5, 8.5, 8.5, 20.5, 16) == d, "width 16 eighths down: columns 8 and 9");
    check(cover(8.5, 8.5, 20.5, 13.5, 4) == Px{{8, 8}, {10, 9}, {11, 9}, {13, 10}, {15, 11}, {18, 12}}, "width 4 eighths, (12,5): six pixels");
    check(cover(8.5, 8.5, 8.5, 8.5).empty(), "a zero-length line covers nothing");
    std::printf("test_nv2a_line: %s\n", g_bad ? "FAILED" : "ok");
    return g_bad ? 1 : 0;
}
