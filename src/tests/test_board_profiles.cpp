// test_board_profiles.cpp — the board table and Auto's choice
// (board_profiles.hpp): XDK build -> retail kernel -> board, a real BIOS's
// kernel -> board, a boot ROM's generation, the XBE header's
// kernel library build.
#include "systems/microsoft/xbox/board_profiles.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

using namespace systems::xbox;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

int main() {
    // The table: every board once, in order, keys parse back.
    int n = 0;
    for (const BoardProfile& p : BOARD_PROFILES) {
        CHECK(int(p.board) == ++n);
        Board b;
        CHECK(parse_board(p.key, b) && b == p.board);
        CHECK(p.first_kernel <= p.last_kernel);
        CHECK(p.boot_rom == (p.board == Board::R1_0 ? 10 : 11));
    }
    Board b;
    CHECK(parse_board("auto", b) && b == Board::Auto);
    CHECK(!parse_board("1.7", b) && !parse_board("", b));
    // The console records (Xboxen Info).
    CHECK(board_profile(Board::R1_0).mcpx_revision == 0xB2 && !strcmp(board_profile(Board::R1_0).smc_version, "P01"));
    CHECK(board_profile(Board::R1_1).mcpx_revision == 0xD4 && !strcmp(board_profile(Board::R1_1).smc_version, "P05"));
    CHECK(board_profile(Board::R1_6).mcpx_revision == 0xD5 && board_profile(Board::R1_6).gpu_revision == 0xD3);
    // Board-specific PCI config dwords: the measured 1.2/1.3 and 1.6, the 1.0's hint.
    for (const BoardProfile& p : BOARD_PROFILES)
        CHECK(p.pci.empty() == (p.board != Board::R1_0 && p.board != Board::R1_2 && p.board != Board::R1_3 &&
                                p.board != Board::R1_6));

    // XDK -> the newest retail kernel at or below it.
    CHECK(kernel_of_xdk(0) == 0);
    CHECK(kernel_of_xdk(3911) == 3944);   // older than any retail kernel: the oldest
    CHECK(kernel_of_xdk(4361) == 4036);
    CHECK(kernel_of_xdk(4627) == 4627);
    CHECK(kernel_of_xdk(4721) == 4627);
    CHECK(kernel_of_xdk(5028) == 4972);
    CHECK(kernel_of_xdk(5344) == 5101);
    CHECK(kernel_of_xdk(5558) == 5530);
    CHECK(kernel_of_xdk(5788) == 5713);
    CHECK(kernel_of_xdk(5849) == 5838);
    // Kernel -> the board it shipped on.
    CHECK(board_of_kernel(3944) == Board::R1_0 && board_of_kernel(4627) == Board::R1_0);
    CHECK(board_of_kernel(4817) == Board::R1_1 && board_of_kernel(4972) == Board::R1_1);
    CHECK(board_of_kernel(5101) == Board::R1_2 && board_of_kernel(5713) == Board::R1_2);
    CHECK(board_of_kernel(5838) == Board::R1_6);

    // Auto under the HLE kernel / oxkrnl: the title's era, sets the kernel
    // version.
    BoardChoice c = resolve_board(Board::Auto, 0, 4361, 5838);
    CHECK(c.board == Board::R1_0 && c.kernel_build == 4036 && c.source == BoardSource::Title);
    c = resolve_board(Board::Auto, 0, 4831, 5838);
    CHECK(c.board == Board::R1_1 && c.kernel_build == 4817);
    c = resolve_board(Board::Auto, 0, 5558, 5838);
    CHECK(c.board == Board::R1_2 && c.kernel_build == 5530);
    c = resolve_board(Board::Auto, 0, 5849, 5838);
    CHECK(c.board == Board::R1_6 && c.kernel_build == 5838);
    c = resolve_board(Board::Auto, 0, 0, 5838);   // no XDK: the kernel's own
    CHECK(c.board == Board::R1_6 && c.kernel_build == 0 && c.source == BoardSource::Kernel);
    c = resolve_board(Board::Auto, 0, 0, 0);
    CHECK(c.board == DEFAULT_BOARD && c.source == BoardSource::Default);
    // Under a real BIOS: faithful; the XDK does not count.
    c = resolve_board(Board::Auto, 5838, 4627, 0);
    CHECK(c.board == Board::R1_6 && c.kernel_build == 0 && c.source == BoardSource::Bios);
    c = resolve_board(Board::Auto, 4034, 0, 0);
    CHECK(c.board == Board::R1_0);
    // A known MCPX ROM holds Auto to its generation (an unknown BIOS: the default 1.1).
    c = resolve_board(Board::Auto, 0, 0, 0, 10);
    CHECK(c.board == Board::R1_0 && c.source == BoardSource::BootRom);
    c = resolve_board(Board::Auto, 3944, 0, 0, 11);
    CHECK(c.board == Board::R1_1 && c.source == BoardSource::BootRom);
    c = resolve_board(Board::Auto, 3944, 0, 0, 10);
    CHECK(c.board == Board::R1_0 && c.source == BoardSource::Bios);
    // A manual board stays as set.
    c = resolve_board(Board::R1_0, 5838, 5849, 5838);
    CHECK(c.board == Board::R1_0 && c.source == BoardSource::Manual && c.kernel_build == 0);

    // The XBE header's kernel library build.
    std::vector<uint8_t> x(0x1000, 0);
    memcpy(x.data(), "XBEH", 4);
    const uint32_t base = 0x10000, headers = 0x1000, lib = base + 0x400;
    memcpy(&x[0x104], &base, 4);
    memcpy(&x[0x108], &headers, 4);
    memcpy(&x[0x168], &lib, 4);
    memcpy(&x[0x400], "XBOXKRNL", 8);
    const uint16_t ver[4] = {1, 0, 4627, 0x8000};
    memcpy(&x[0x408], ver, 8);
    CHECK(xbe_kernel_build(x.data(), x.size()) == 4627);
    CHECK(xbe_kernel_build(x.data(), 0x100) == 0);   // too short
    const uint32_t bad = base + 0x2000;
    memcpy(&x[0x168], &bad, 4);
    CHECK(xbe_kernel_build(x.data(), x.size()) == 0);   // outside the headers
    x[0] = 'Y';
    CHECK(xbe_kernel_build(x.data(), x.size()) == 0);

    if (g_fail) return 1;
    printf("board_profiles: all checks passed\n");
    return 0;
}
