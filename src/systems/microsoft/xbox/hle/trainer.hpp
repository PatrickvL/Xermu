#pragma once
// ---------------------------------------------------------------------------
// trainer.hpp — ETM trainers: small x86 programs that patch a game's code
// before its entry point runs (infinite lives, ...), with options the user
// turns on or off.
//
// An .etm file is position-independent code with a header (little-endian,
// offsets from the file's start):
//   0x00 u32  the trainer's length
//   0x04 u16  format version (1)
//   0x06 u32  where the code starts
//   0x0A u32  the option bytes: one per option, nonzero = on
//   0x0E u32  the text table: u32 offsets of 0-terminated strings, ended by
//             0: the trainer's name, its credits, then one label per option
//   0x12 u32  the title IDs it is for: up to three u32, ended by 0
//   0x16 u32  the entry point
// The loader copies it to memory and calls the entry once, before the
// title's entry point, with EBP and EDX holding the trainer's address; the
// trainer reads its option bytes through EBP, patches the game's code (or
// hooks it, keeping its own code in that memory for good) and returns.
//
// The files come from the Internet, unreviewed: every offset is checked
// against the file before use.  What the loader runs is the trainer's own
// code, in the guest, as on a console.
// ---------------------------------------------------------------------------
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace xbe::patches {

struct Trainer {
    std::vector<uint8_t> image;        // the trainer (its declared length)
    std::string name, credits;
    std::vector<std::string> labels;   // one per option
    std::vector<uint32_t> title_ids;   // the titles it is for
    uint32_t options = 0;              // offset of the option bytes
    uint32_t entry = 0;                // offset of the entry point
    bool made_for(uint32_t tid) const {
        for (uint32_t t : title_ids)
            if (t == tid) return true;
        return false;
    }
};

namespace detail {
inline constexpr uint32_t kTrainerHeader = 0x1A;        // through the entry point field
inline constexpr uint32_t kTrainerMax = 64u << 10;      // the known ones are at most 2 KB
inline constexpr uint32_t kTrainerStrings = 64;
inline constexpr size_t kTrainerLabelMax = 120;

inline uint32_t rd32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}
// The 0-terminated string at `off` (inside `n` bytes), printable ASCII only.
inline bool trainer_string(const uint8_t* d, uint32_t n, uint32_t off, std::string& out) {
    out.clear();
    for (uint32_t i = off; i < n; ++i) {
        if (!d[i]) return true;
        if (out.size() < kTrainerLabelMax) out += d[i] >= 0x20 && d[i] < 0x7F ? char(d[i]) : d[i] == '\t' ? ' ' : '?';
    }
    return false;
}
} // namespace detail

// Parses an .etm file.  False with `err` when it is not one or any offset
// points outside it.
inline bool parse_trainer(const uint8_t* d, size_t size, Trainer& t, std::string& err) {
    using namespace detail;
    t = Trainer{};
    if (size < kTrainerHeader) { err = "too short for a trainer"; return false; }
    const uint32_t n = rd32(d);
    if (n < kTrainerHeader || n > size || n > kTrainerMax) { err = "bad trainer length"; return false; }
    if (d[4] != 1 || d[5] != 0) { err = "unknown trainer version"; return false; }
    t.options = rd32(d + 0x0A);
    const uint32_t texts = rd32(d + 0x0E), ids = rd32(d + 0x12);
    t.entry = rd32(d + 0x16);
    if (t.options >= n || texts >= n || ids >= n || t.entry < kTrainerHeader || t.entry >= n) {
        err = "trainer offset outside the file";
        return false;
    }
    std::vector<std::string> strings;
    for (uint32_t at = texts;; at += 4) {
        if (at > n - 4 || strings.size() > kTrainerStrings) { err = "trainer text table unterminated"; return false; }
        const uint32_t off = rd32(d + at);
        if (!off) break;
        std::string s;
        if (off >= n || !trainer_string(d, n, off, s)) { err = "trainer text outside the file"; return false; }
        strings.push_back(std::move(s));
    }
    if (strings.empty()) { err = "trainer has no name"; return false; }
    t.name = strings[0];
    if (strings.size() > 1) t.credits = strings[1];
    if (strings.size() > 2) t.labels.assign(strings.begin() + 2, strings.end());
    if (uint64_t(t.options) + t.labels.size() > n) { err = "trainer options outside the file"; return false; }
    for (uint32_t at = ids; at <= n - 4 && t.title_ids.size() < 3; at += 4) {
        const uint32_t id = rd32(d + at);
        if (!id) break;
        t.title_ids.push_back(id);
    }
    if (t.title_ids.empty()) { err = "trainer names no title"; return false; }
    t.image.assign(d, d + n);
    return true;
}
inline bool parse_trainer(const std::vector<uint8_t>& d, Trainer& t, std::string& err) {
    return parse_trainer(d.data(), d.size(), t, err);
}

// The loader's start code, run in place of the title's entry point at
// the start of the blob (trainer_blob), position-independent:
//   pushad; pushfd; call $+5; pop ebp; add ebp, 25   ; EBP = the trainer
//   mov edx, ebp; lea eax, [ebp + entry]; cld; call eax
//   popfd; popad; push <title entry>; ret
// The title's entry then sees the registers, flags and stack it would
// have seen.
inline constexpr uint32_t kTrainerStub = 32;

// The blob a kernel places in executable, writable memory it keeps for
// good (the trainer's hooks stay there) and starts the title's main thread
// at: the start code, then the trainer with its option bytes set (`on`,
// per label; missing ones on).  `title_entry`: the XBE's entry point.
inline std::vector<uint8_t> trainer_blob(const Trainer& t, const std::vector<bool>& on, uint32_t title_entry) {
    std::vector<uint8_t> b = {
        0x60, 0x9C, 0xE8, 0, 0, 0, 0, 0x5D, 0x83, 0xC5, uint8_t(kTrainerStub - 7),
        0x89, 0xEA, 0x8D, 0x85, 0, 0, 0, 0, 0xFC, 0xFF, 0xD0,
        0x9D, 0x61, 0x68, 0, 0, 0, 0, 0xC3, 0xCC, 0xCC,
    };
    std::memcpy(b.data() + 15, &t.entry, 4);
    std::memcpy(b.data() + 25, &title_entry, 4);
    b.insert(b.end(), t.image.begin(), t.image.end());
    for (size_t i = 0; i < t.labels.size(); ++i) b[kTrainerStub + t.options + i] = i >= on.size() || on[i] ? 1 : 0;
    return b;
}

} // namespace xbe::patches
