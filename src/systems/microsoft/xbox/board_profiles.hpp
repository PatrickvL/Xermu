#pragma once
// ---------------------------------------------------------------------------
// board_profiles.hpp — the retail console boards (1.0 to 1.6b) as one table
// of the values the machine shows the guest: the MCPX revision (PCI 0:1.0),
// the SMC's PIC version string, the video encoder, the NV2A revision
// (PMC_BOOT_0's low byte), the internal USB hub, the MCPX boot ROM
// generation, and the kernels the board shipped with.  One board is chosen
// at setup (resolve_board) and applied once (xbox_apply_board): the reads
// stay plain config-space, SMBus and register reads.
//
// Sources: xboxdevwiki "Xboxen Info" (console records: SMC version, MCP PCI
// revision, NV_PMC_BOOT_0 per board) and "Hardware Revisions" (encoder,
// MCPX version and kernel builds per board; 1.5 doubtful: every sighting so
// far was a 1.4).  `verified` marks the fields a console record backs; the
// rest follow the summaries and are unverified.  Retail kernel 5530 comes
// from the known BIOS images (known_images.hpp), not from those pages.
// ---------------------------------------------------------------------------
#include "chip/video/tv_encoder/tv_encoder_traits.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace systems::inline microsoft::xbox {

using chip::VideoEncoder;

enum class Board : uint8_t { Auto, R1_0, R1_1, R1_2, R1_3, R1_4, R1_5, R1_6, R1_6b };

// BoardProfile::verified bits.
enum : uint8_t { BOARD_MCPX = 1, BOARD_SMC = 2, BOARD_GPU = 4 };

// A PCI config dword on bus 0 as a console of the board reads it.
struct PciDword {
    uint8_t dev, fn, off;
    uint32_t value;
};

// Config dwords a board reads differently from the default layout (pci.hpp
// init_xbox_devices; the MCPX's own revision, 0:1.0: mcpx_revision).  The
// retail 1.6 (RadWolfie's dump, kernel 5838) and a 1.2/1.3-class console
// (Emusyne hardware research, raddad772) differ in two registers of unknown
// meaning; the 1.0's MCPX functions take a Chihiro's revisions (B1 where its
// LPC bridge reads the 1.0's B2): a hint, not read on a 1.0.
inline constexpr PciDword PCI_1_0[] = {
    {1, 1, 0x08, 0x0C0500B1},   // SMBus
    {2, 0, 0x08, 0x0C0310B1},   // USB 0
    {3, 0, 0x08, 0x0C0310B1},   // USB 1
    {4, 0, 0x08, 0x020000B1},   // NIC
    {5, 0, 0x08, 0x040100B1},   // APU
    {6, 0, 0x08, 0x040100B1},   // AC'97
    {6, 1, 0x08, 0x070300B1},   // AC'97 modem
    {8, 0, 0x08, 0x060400B1},   // PCI bridge
    {9, 0, 0x08, 0x01018AB1},   // IDE
};
inline constexpr PciDword PCI_1_2[] = {
    {0, 3, 0x44, 0x00C00000},   // memory controller
    {0, 3, 0x5C, 0x04070000},
    {0, 3, 0x64, 0x00E08001},
    {1, 0, 0xBC, 0x01008001},   // LPC bridge
};
inline constexpr PciDword PCI_1_6[] = {
    {0, 3, 0x64, 0x00A08001},   // memory controller
    {1, 0, 0xBC, 0x00E08001},   // LPC bridge
};

struct BoardProfile {
    Board board;
    const char* key;            // setting value and --board: "1.0" ... "1.6b"
    uint8_t mcpx_revision;      // PCI 0:1.0 revision
    char smc_version[4];        // the PIC version string
    VideoEncoder encoder;
    uint8_t gpu_revision;       // NV_PMC_BOOT_0 bits 0-7
    bool internal_usb_hub;      // the MCPX 1.0's USB daughterboard
    uint8_t boot_rom;           // MCPX boot ROM generation: 10 (1.0) or 11 (1.1)
    uint16_t first_kernel, last_kernel;   // the retail kernel builds it shipped with
    uint8_t verified;           // BOARD_* fields backed by a console record
    const char* missing;        // what Xermu lacks for it; nullptr: nothing
    std::span<const PciDword> pci = {};   // measured config dwords; none: the default layout
};

inline constexpr const char* MISSING_FOCUS =
    "output filter read raw (the retail kernel's flicker values are not public)";
inline constexpr const char* MISSING_XCALIBUR = "output filter not decoded (no public register meanings)";

inline constexpr BoardProfile BOARD_PROFILES[] = {
    {Board::R1_0, "1.0", 0xB2, "P01", VideoEncoder::Conexant, 0xA3, true, 10, 3944, 4627,
     BOARD_MCPX | BOARD_SMC | BOARD_GPU, nullptr, PCI_1_0},
    {Board::R1_1, "1.1", 0xD4, "P05", VideoEncoder::Conexant, 0xA3, false, 11, 4817, 4972,
     BOARD_MCPX | BOARD_SMC | BOARD_GPU, nullptr},
    {Board::R1_2, "1.2", 0xD4, "P11", VideoEncoder::Conexant, 0xA3, false, 11, 5101, 5713,
     BOARD_MCPX | BOARD_SMC | BOARD_GPU, nullptr, PCI_1_2},
    {Board::R1_3, "1.3", 0xD4, "P11", VideoEncoder::Conexant, 0xA3, false, 11, 5101, 5713,
     BOARD_MCPX | BOARD_SMC | BOARD_GPU, nullptr, PCI_1_2},
    {Board::R1_4, "1.4", 0xD4, "P11", VideoEncoder::Focus, 0xA3, false, 11, 5101, 5713,
     BOARD_MCPX | BOARD_SMC | BOARD_GPU, MISSING_FOCUS},
    {Board::R1_5, "1.5", 0xD4, "P11", VideoEncoder::Focus, 0xA3, false, 11, 5101, 5713, 0, MISSING_FOCUS},
    {Board::R1_6, "1.6", 0xD5, "P2L", VideoEncoder::Xcalibur, 0xD3, false, 11, 5838, 5838,
     BOARD_MCPX | BOARD_SMC | BOARD_GPU, MISSING_XCALIBUR, PCI_1_6},
    {Board::R1_6b, "1.6b", 0xD5, "P2L", VideoEncoder::Xcalibur, 0xD3, false, 11, 5838, 5838, 0, MISSING_XCALIBUR},
};

// The board the machine gets without any other hint: a 1.1.
inline constexpr Board DEFAULT_BOARD = Board::R1_1;

constexpr const BoardProfile& board_profile(Board b) {
    for (const BoardProfile& p : BOARD_PROFILES)
        if (p.board == b) return p;
    return board_profile(DEFAULT_BOARD);
}

// "auto", "1.0" ... "1.6b"; false for anything else.
inline bool parse_board(const char* s, Board& out) {
    auto same = [](const char* a, const char* b) {
        while (*a && *a == *b) ++a, ++b;
        return *a == *b;
    };
    if (same(s, "auto")) { out = Board::Auto; return true; }
    for (const BoardProfile& p : BOARD_PROFILES)
        if (same(s, p.key)) { out = p.board; return true; }
    return false;
}
constexpr const char* board_key(Board b) { return b == Board::Auto ? "auto" : board_profile(b).key; }

// The retail kernel builds (xboxdevwiki Hardware Revisions; 5530: a known
// BIOS image), oldest first.
inline constexpr uint16_t RETAIL_KERNELS[] = {3944, 4034, 4036, 4627, 4817, 4972, 5101, 5530, 5713, 5838};

// The newest retail kernel at or below `xdk` (a title's XBOXKRNL library
// build); the oldest for an older one, 0 for none (0).
constexpr uint16_t kernel_of_xdk(uint16_t xdk) {
    if (!xdk) return 0;
    uint16_t k = RETAIL_KERNELS[0];
    for (uint16_t r : RETAIL_KERNELS)
        if (r <= xdk) k = r;
    return k;
}

// The board a kernel build shipped on: the first board whose kernels start
// at or below it, of the newest such start (5101 to 5713: a 1.2).
constexpr Board board_of_kernel(uint16_t build) {
    Board b = BOARD_PROFILES[0].board;
    uint16_t start = 0;
    for (const BoardProfile& p : BOARD_PROFILES)
        if (p.first_kernel <= build && p.first_kernel > start) { b = p.board; start = p.first_kernel; }
    return b;
}

// A title's XDK: the build of the XBOXKRNL library it was linked with (the
// XBE header's kernel library version, 0x168: a VA in the headers, whose
// entry is an 8-byte name, then major, minor, build and flags as 16-bit
// words); 0 when the header has none or is not an XBE.  `n` bytes of the
// file from its start: the headers are enough.
inline uint16_t xbe_kernel_build(const uint8_t* d, size_t n) {
    auto u32 = [&](size_t off) { uint32_t v = 0; if (off + 4 <= n) memcpy(&v, d + off, 4); return v; };
    if (n < 0x178 || memcmp(d, "XBEH", 4) != 0) return 0;
    const uint32_t base = u32(0x104), headers = u32(0x108), lib = u32(0x168);
    if (lib < base || lib - base + 16 > headers || lib - base + 16 > n) return 0;
    uint16_t build = 0;
    memcpy(&build, d + (lib - base) + 12, 2);
    return build;
}

// Where Auto's board comes from (BoardChoice::source).
enum class BoardSource : uint8_t { Manual, Bios, BootRom, Title, Kernel, Default };

struct BoardChoice {
    Board board = DEFAULT_BOARD;
    uint16_t kernel_build = 0;      // the kernel version the HLE kernel / oxkrnl report; 0: their own
    BoardSource source = BoardSource::Default;
};

// The board for `setting` (Auto or a manual board), in this order: a manual
// board; the real BIOS's kernel build (`bios_kernel`); under the HLE kernel
// or oxkrnl the title's XDK (`xdk`: its XBOXKRNL library build), which also
// sets the kernel version they report; the kernel's own build (`own_kernel`);
// the default.  A known MCPX boot ROM (`boot_rom`: 10 or 11, 0 none) then
// holds Auto to the boards of its generation: the 1.0 ROM a 1.0 board, the
// 1.1 ROM a later one.
constexpr BoardChoice resolve_board(Board setting, uint16_t bios_kernel, uint16_t xdk, uint16_t own_kernel,
                                    uint8_t boot_rom = 0) {
    BoardChoice c;
    if (setting != Board::Auto) {
        c.board = setting;
        c.source = BoardSource::Manual;
        return c;
    }
    if (bios_kernel) {
        c.board = board_of_kernel(bios_kernel);
        c.source = BoardSource::Bios;
    } else if (const uint16_t k = kernel_of_xdk(xdk)) {
        c.board = board_of_kernel(k);
        c.kernel_build = k;
        c.source = BoardSource::Title;
    } else if (own_kernel) {
        c.board = board_of_kernel(own_kernel);
        c.source = BoardSource::Kernel;
    } else {
        c.board = DEFAULT_BOARD;
    }
    if (boot_rom && board_profile(c.board).boot_rom != boot_rom) {
        c.board = boot_rom == 10 ? Board::R1_0 : Board::R1_1;
        c.source = BoardSource::BootRom;
    }
    return c;
}

}  // namespace systems::xbox
