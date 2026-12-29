// ---------------------------------------------------------------------------
// nv2a_line.glsl — which pixels an aliased line covers (LINES, LINE_LOOP,
// LINE_STRIP and the LINE polygon mode, with SET_SMOOTHING_CONTROL's
// multisample enable [3:0] clear and SET_LINE_SMOOTH_ENABLE off).  One
// source: the draw fragment shader and, as C++, test_nv2a_line.
//
// Hardware (Emusyne hardware research, raddad772: probe px_lines, 48 lines
// of 12 directions from 4 sub-pixel starts and 18 at widths 4-24 eighths;
// px_r17's eight lines; px_r19's polygon modes; pgraph 3D_primitive Lines /
// LineStrip / LineLoop, all drawn with the multisample enable clear):
// the ends are on the 1/16 pixel grid (nearest, ties down: 24 + 17/32
// draws as 24.5); a line steps one pixel per major-axis pixel,
// from the start's pixel to the end's, the end's left out (shared ends of a
// strip or loop drawn once); a pixel's cell is [x, x + 1) across and
// (y, y + 1] down (an end at y = 24.0 is in row 23, at x = 24.0 in column
// 24).  Across the major axis the line is w = SET_LINE_WIDTH / 8 pixels
// wide (no minimum: 4/8 leaves gaps in a slanted line), centred on it: an
// x-major line covers the pixel centres in [y - w/2, y + w/2) of its
// column, its y taken just left of the column's centre (a centre exactly
// on an edge goes to the side the line comes from); a y-major line the
// centres in (x - w/2, x + w/2] of its row, at the row's centre.
// With the multisample enable set, lines draw as nv2a_draw.vert.glsl's
// quad instead (pgraph Line_width, Edge_flag, ZPass_pixel_count: diagonals
// thicker than a pixel per step).
// ---------------------------------------------------------------------------

// Whether pixel (px, py) is covered by the line from (x0, y0) to (x1, y1)
// (1/16 pixels, snapped) of half width hw (1/16 pixels).  Exact while the
// ends are less than 1024 pixels apart on each axis and the pixel is near
// the line (the products stay within 31 bits).
bool nv_line_covers(int x0, int y0, int x1, int y1, int hw, int px, int py) {
    int dx = x1 - x0, dy = y1 - y0;
    bool xm = abs(dx) >= abs(dy);
    int dj = xm ? dx : dy, dm = xm ? dy : dx;   // major, minor extent
    if (dj == 0) return false;
    int a = xm ? px : py, s0 = xm ? x0 : y0, s1 = xm ? x1 : y1;
    // The ends' major-axis cells: x floor(v / 16), y ceil(v / 16) - 1.
    int c0 = xm ? s0 >> 4 : (s0 - 1) >> 4, c1 = xm ? s1 >> 4 : (s1 - 1) >> 4;
    if (dj > 0 ? (a < c0 || a >= c1) : (a > c0 || a <= c1)) return false;
    int sj = dj > 0 ? 1 : -1, adj = abs(dj);
    int n = ((16 * a + 8) - s0) * dm * sj;                 // the line's minor offset at the centre, times adj
    int c = 16 * (xm ? py : px) + 8 - (xm ? y0 : x0);      // the pixel centre's
    int lo = (c + hw) * adj - n, hi = (c - hw) * adj - n;
    if (!xm) return lo > 0 && hi <= 0;
    bool up = dm * sj >= 0;   // (just left of the centre the line is higher, or level)
    return (lo > 0 || (lo == 0 && up)) && (hi < 0 || (hi == 0 && !up));
}
