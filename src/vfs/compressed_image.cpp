// vfs/compressed_image.cpp — CCI and CSO disc images (compressed_image.hpp).
#include "vfs/compressed_image.hpp"

namespace vfs {

namespace {

constexpr uint32_t kCciMagic = 0x4D494343;   // "CCIM" on disk
constexpr uint32_t kCsoMagic = 0x4F534943;   // "CISO" on disk
constexpr uint32_t kBlock = 2048;
constexpr uint32_t kOffsetMask = 0x7FFFFFFF;
constexpr uint32_t kFlag = 0x80000000;
// A compressed block longer than this is damage, not data (LZ4's worst case
// for 2048 bytes is 2066, plus CCI's padding).
constexpr uint32_t kMaxStored = 4096;

uint32_t get32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
uint64_t get64(const uint8_t* p) { return uint64_t(get32(p)) | uint64_t(get32(p + 4)) << 32; }

enum class Kind { cci, cso };

struct Part {
    FilePtr               file;
    uint64_t              first = 0;   // its first block
    uint64_t              count = 0;   // blocks in it
    std::vector<uint32_t> index;       // count + 1 entries
};

bool read_index(const File& f, uint64_t off, uint64_t entries, std::vector<uint32_t>& out) {
    if (entries > (uint64_t(1) << 31) || off > f.size() || f.size() - off < entries * 4) return false;
    std::vector<uint8_t> raw(size_t(entries * 4));
    if (!f.read_exact(off, raw.data(), raw.size())) return false;
    out.resize(size_t(entries));
    for (size_t i = 0; i < out.size(); ++i) out[i] = get32(raw.data() + i * 4);
    return true;
}

class CompressedImage final : public File {
public:
    CompressedImage(Kind kind, uint32_t shift, std::vector<Part> parts, uint64_t blocks)
        : kind_(kind), shift_(shift), parts_(std::move(parts)), blocks_(blocks) {}

    uint64_t size() const override { return blocks_ * kBlock; }

    size_t read(uint64_t off, void* buf, size_t len) const override {
        if (off >= size()) return 0;
        len = size_t(std::min<uint64_t>(len, size() - off));
        uint8_t* out = static_cast<uint8_t*>(buf);
        size_t done = 0;
        while (done < len) {
            const uint64_t b = (off + done) / kBlock;
            const size_t in = size_t((off + done) % kBlock);
            const size_t n = std::min<size_t>(kBlock - in, len - done);
            if (in == 0 && n == kBlock) {
                if (!decode(b, out + done)) break;
            } else {
                std::lock_guard<std::mutex> lock(m_);
                if (cached_ != b) {
                    if (!decode(b, cache_)) { cached_ = ~uint64_t(0); break; }
                    cached_ = b;
                }
                std::memcpy(out + done, cache_ + in, n);
            }
            done += n;
        }
        return done;
    }

private:
    const Part* part_of(uint64_t b) const {
        // Few parts (one or two in practice): a linear search.
        for (const Part& p : parts_)
            if (b >= p.first && b < p.first + p.count) return &p;
        return nullptr;
    }

    bool decode(uint64_t b, uint8_t* out) const {
        const Part* p = part_of(b);
        if (!p) return false;
        const size_t j = size_t(b - p->first);
        const uint32_t e = p->index[j];
        const uint64_t at = uint64_t(e & kOffsetMask) << shift_;
        uint8_t tmp[kMaxStored];
        if (kind_ == Kind::cci) {
            // CCISectorDecoder (Team Resurgent): the length is the distance to
            // the next entry; anything but a plain 2048 bytes is compressed.
            const uint64_t end = uint64_t(p->index[j + 1] & kOffsetMask) << shift_;
            if (end < at || end - at > kMaxStored) return false;
            const size_t size = size_t(end - at);
            if (size == kBlock && !(e & kFlag)) return p->file->read_exact(at, out, kBlock);
            if (size < 2 || !p->file->read_exact(at, tmp, size)) return false;
            const size_t pad = tmp[0];
            if (pad + 1 >= size) return false;
            return lz4_decode_block(tmp + 1, size - 1 - pad, out, kBlock) == int(kBlock);
        }
        // CSO: a plain block, or an LZ4 frame block (u32 length, bit 31 =
        // stored) whose length says where it ends.
        if (!(e & kFlag)) return p->file->read_exact(at, out, kBlock);
        uint8_t hdr[4];
        if (!p->file->read_exact(at, hdr, 4)) return false;
        const uint32_t v = get32(hdr);
        const uint32_t n = v & kOffsetMask;
        if (v & kFlag) return n == kBlock && p->file->read_exact(at + 4, out, kBlock);
        if (n == 0 || n > kMaxStored || !p->file->read_exact(at + 4, tmp, n)) return false;
        return lz4_decode_block(tmp, n, out, kBlock) == int(kBlock);
    }

    Kind kind_;
    uint32_t shift_;
    std::vector<Part> parts_;
    uint64_t blocks_;
    mutable std::mutex m_;
    mutable uint64_t cached_ = ~uint64_t(0);
    mutable uint8_t cache_[kBlock] = {};
};

// One CCI file: its header and index.
bool parse_cci(FilePtr f, uint64_t first, Part& out, uint32_t& shift, std::string& err) {
    uint8_t h[32];
    if (!f->read_exact(0, h, sizeof h) || get32(h) != kCciMagic) { err = "not a CCI image"; return false; }
    if (get32(h + 4) != 32 || get32(h + 0x18) != kBlock || h[0x1C] != 1 || h[0x1D] > 16) {
        err = "unsupported CCI header";
        return false;
    }
    shift = h[0x1D];
    out.file = std::move(f);
    out.first = first;
    out.count = get64(h + 8) / kBlock;
    if (!read_index(*out.file, get64(h + 0x10), out.count + 1, out.index)) { err = "damaged CCI index"; return false; }
    return true;
}

} // namespace

float identify_cci(const uint8_t* head, size_t len, uint64_t, const char*) { return len >= 4 && get32(head) == kCciMagic ? 1.0f : 0.0f; }
float identify_cso(const uint8_t* head, size_t len, uint64_t, const char*) { return len >= 4 && get32(head) == kCsoMagic ? 1.0f : 0.0f; }

FilePtr open_cci(FilePtr first, const PartOpener& open_part, std::string& err) {
    std::vector<Part> parts(1);
    uint32_t shift = 0;
    if (!parse_cci(std::move(first), 0, parts[0], shift, err)) return nullptr;
    uint64_t blocks = parts[0].count;
    for (int n = 2; open_part; ++n) {
        FilePtr f = open_part(n);
        if (!f) break;
        Part p;
        uint32_t s = 0;
        if (!parse_cci(std::move(f), blocks, p, s, err)) { err += " (part " + std::to_string(n) + ")"; return nullptr; }
        if (s != shift) { err = "CCI parts differ in index shift"; return nullptr; }
        blocks += p.count;
        parts.push_back(std::move(p));
    }
    return std::make_shared<CompressedImage>(Kind::cci, shift, std::move(parts), blocks);
}

FilePtr open_cso(FilePtr first, const PartOpener& open_part, std::string& err) {
    uint8_t h[24];
    if (!first || !first->read_exact(0, h, sizeof h) || get32(h) != kCsoMagic) { err = "not a CSO image"; return nullptr; }
    const uint32_t hsize = get32(h + 4);
    if (hsize < 24 || get32(h + 0x10) != kBlock || h[0x14] != 2 || h[0x15] > 16) {
        err = "unsupported CSO header (only version 2, LZ4, is read)";
        return nullptr;
    }
    const uint32_t shift = h[0x15];
    const uint64_t blocks = get64(h + 8) / kBlock;
    std::vector<uint32_t> index;
    if (!read_index(*first, hsize, blocks + 1, index)) { err = "damaged CSO index"; return nullptr; }
    // The offsets restart at 0 in name.2.cso: the first drop marks it.
    uint64_t split = blocks;
    for (uint64_t b = 1; b < blocks; ++b)
        if ((index[b] & kOffsetMask) < (index[b - 1] & kOffsetMask)) { split = b; break; }
    std::vector<Part> parts;
    Part p1;
    p1.file = std::move(first);
    p1.count = split;
    p1.index.assign(index.begin(), index.begin() + ptrdiff_t(split + 1));
    parts.push_back(std::move(p1));
    if (split < blocks) {
        FilePtr f2 = open_part ? open_part(2) : nullptr;
        if (!f2) { err = "the CSO image's second part (.2.cso) is missing"; return nullptr; }
        Part p2;
        p2.file = std::move(f2);
        p2.first = split;
        p2.count = blocks - split;
        p2.index.assign(index.begin() + ptrdiff_t(split), index.end());
        parts.push_back(std::move(p2));
    }
    return std::make_shared<CompressedImage>(Kind::cso, shift, std::move(parts), blocks);
}

int lz4_decode_block(const uint8_t* src, size_t n, uint8_t* dst, size_t cap) {
    size_t ip = 0, op = 0;
    auto length = [&](size_t& len) {
        uint8_t b;
        do {
            if (ip >= n) return false;
            b = src[ip++];
            len += b;
        } while (b == 255);
        return true;
    };
    while (ip < n) {
        const uint8_t token = src[ip++];
        size_t lit = token >> 4;
        if (lit == 15 && !length(lit)) return -1;
        if (lit > n - ip || lit > cap - op) return -1;
        std::memcpy(dst + op, src + ip, lit);
        ip += lit;
        op += lit;
        if (ip == n) break;                     // the last sequence has no match
        if (n - ip < 2) return -1;
        const size_t offset = size_t(src[ip]) | size_t(src[ip + 1]) << 8;
        ip += 2;
        if (offset == 0 || offset > op) return -1;
        size_t match = token & 15;
        if (match == 15 && !length(match)) return -1;
        match += 4;
        if (match > cap - op) return -1;
        for (size_t i = 0; i < match; ++i, ++op) dst[op] = dst[op - offset];   // may overlap
    }
    return int(op);
}

size_t lz4_encode_block(const uint8_t* src, size_t n, uint8_t* dst, size_t cap) {
    constexpr size_t kMinMatch = 4, kLastLiterals = 5, kMatchStartLimit = 12;
    constexpr size_t kMaxOffset = 65535, kChainDepth = 32;
    constexpr int kHashBits = 12;
    if (n == 0) return 0;
    size_t op = 0;
    // A length's continuation bytes (after the token's 15).
    auto put_length = [&](size_t len) {
        for (; len >= 255; len -= 255) {
            if (op >= cap) return false;
            dst[op++] = 255;
        }
        if (op >= cap) return false;
        dst[op++] = uint8_t(len);
        return true;
    };
    // One sequence: literals, then a match (none for the last one).
    auto sequence = [&](const uint8_t* lit, size_t nlit, size_t offset, size_t match) {
        if (op >= cap) return false;
        const size_t ml = match ? match - kMinMatch : 0;
        dst[op++] = uint8_t((nlit < 15 ? nlit : 15) << 4 | (ml < 15 ? ml : 15));
        if (nlit >= 15 && !put_length(nlit - 15)) return false;
        if (nlit > cap - op) return false;
        std::memcpy(dst + op, lit, nlit);
        op += nlit;
        if (!match) return true;
        if (cap - op < 2) return false;
        dst[op++] = uint8_t(offset);
        dst[op++] = uint8_t(offset >> 8);
        return ml < 15 || put_length(ml - 15);
    };
    size_t anchor = 0;
    if (n > kMatchStartLimit) {
        auto read32 = [&](size_t p) { uint32_t v; std::memcpy(&v, src + p, 4); return v; };
        auto hash = [&](size_t p) { return size_t((read32(p) * 2654435761u) >> (32 - kHashBits)); };
        // The chains, per thread and reused: an entry holds base + position
        // + 1, so those of earlier calls (at most base) read as empty
        // without clearing the table each time.
        struct Chains {
            std::vector<uint32_t> head = std::vector<uint32_t>(size_t(1) << kHashBits, 0), prev;
            uint32_t base = 0;
        };
        thread_local Chains t;
        if (uint64_t(t.base) + 2 * n + 2 >= 0x80000000u) {
            std::fill(t.head.begin(), t.head.end(), 0u);
            t.base = 0;
        }
        if (t.prev.size() < n) t.prev.resize(n);
        const uint32_t base = t.base;
        t.base += uint32_t(n) + 1;
        auto pos_of = [&](uint32_t e) { return e > base ? int64_t(e - base - 1) : int64_t(-1); };
        auto insert = [&](size_t p) {
            const size_t h = hash(p);
            t.prev[p] = t.head[h];
            t.head[h] = base + uint32_t(p) + 1;
        };
        const size_t last_start = n - kMatchStartLimit;   // a match starts at or before this
        const size_t match_end = n - kLastLiterals;       // and ends at or before this
        size_t ip = 0;
        while (ip <= last_start) {
            size_t best = 0, best_off = 0;
            const uint32_t here = read32(ip);
            size_t depth = 0;
            for (int64_t c = pos_of(t.head[hash(ip)]); c >= 0 && depth < kChainDepth; c = pos_of(t.prev[size_t(c)]), ++depth) {
                const size_t cand = size_t(c);
                if (ip - cand > kMaxOffset) break;
                if (read32(cand) != here) continue;
                size_t len = kMinMatch;
                while (ip + len < match_end && src[cand + len] == src[ip + len]) ++len;
                if (len > best) { best = len; best_off = ip - cand; }
                if (ip + len >= match_end) break;   // cannot do better
            }
            insert(ip);
            if (best < kMinMatch) { ++ip; continue; }
            if (!sequence(src + anchor, ip - anchor, best_off, best)) return 0;
            for (size_t p = ip + 1; p < ip + best && p <= last_start; ++p) insert(p);
            ip += best;
            anchor = ip;
        }
    }
    if (!sequence(src + anchor, n - anchor, 0, 0)) return 0;
    return op;
}

} // namespace vfs
