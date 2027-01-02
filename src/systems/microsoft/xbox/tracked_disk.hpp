#pragma once
// tracked_disk.hpp — a guest kernel's hard disk as save states see it
// (save_state.cpp's HDDB section, doc/design/save-states.md).
//
// A BlockDisk between the IDE drive and the disk (attach_hdd).  At the
// first write to a 64 KB chunk it keeps the chunk's bytes from before (an
// undo copy), so it knows every chunk that differs from the disk as
// attached.  A state holds those chunks; a load writes the state's chunks
// and puts the undo copies back for the other chunks written since.  For a
// disk in RAM that is the whole story: a new process starts from the same
// generated disk.
//
// A disk image written in place (raw, qcow2) also changed in the processes
// before.  Beside it, never inside it, `<image>.xermu-gen` says which write
// session last changed it and which chunks that session wrote, with their
// SHA-1.  A session is a random 64-bit id, new at the first write after the
// disk is attached.  A state records the session and the chunk hashes at
// the save; a load is refused unless every chunk that may differ from the
// save is a chunk the state holds (load_check).  A chunk whose hash is not
// known (all zero) counts as changed: a write marks its chunk unknown in
// the file before the disk is written, so a process that stops before
// updating the hashes leaves the file saying so.  Writes by other programs
// are seen only in chunks the file lists (the hashes are checked).
#include "systems/microsoft/xbox/sha1.hpp"
#include "vfs/file.hpp"
#include "vfs/vfs.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <system_error>
#include <vector>

namespace systems::inline microsoft::xbox {

class TrackedDisk final : public vfs::BlockDisk {
public:
    static constexpr uint32_t CHUNK = 64u << 10;
    using Hash = std::array<uint8_t, 20>;            // all zero: not known
    using Hashes = std::map<uint32_t, Hash>;         // chunk index -> SHA-1
    using Chunks = std::map<uint32_t, std::vector<uint8_t>>;

    // `sidecar`: the session file of an image written in place, "" for a
    // disk in RAM.  `identity`: what the save-state key names (no host path).
    TrackedDisk(std::shared_ptr<vfs::BlockDisk> disk, std::string sidecar, std::string identity)
        : disk_(std::move(disk)), sidecar_(std::move(sidecar)), identity_(std::move(identity)) {
        identity_ += ", " + std::to_string(disk_->size()) + " bytes";
        if (in_place()) {
            read_sidecar(sidecar_, base_session_, base_hashes_);
            session_ = base_session_;
            hashes_ = base_hashes_;
        }
    }
    ~TrackedDisk() override {
        if (in_place() && (!stale_.empty() || dirty_)) refresh();
    }
    TrackedDisk(const TrackedDisk&) = delete;
    TrackedDisk& operator=(const TrackedDisk&) = delete;

    uint64_t size() const override { return disk_->size(); }
    size_t read(uint64_t off, void* buf, size_t len) const override { return disk_->read(off, buf, len); }
    bool write(uint64_t off, const void* buf, size_t len) override {
        if (off > size() || len > size() - off) return false;
        if (len)
            for (uint64_t c = off / CHUNK; c <= (off + len - 1) / CHUNK; ++c) touch(uint32_t(c));
        return disk_->write(off, buf, len);
    }
    bool flush() override {
        const bool ok = disk_->flush();
        if (in_place()) refresh();
        return ok;
    }

    bool in_place() const { return !sidecar_.empty(); }
    const std::string& identity() const { return identity_; }
    // Why the session file could not be written ("" when it could).
    const std::string& error() const { return error_; }
    // Before a save: the hashes brought up to date and the session file
    // written (made, for an image that has none).  False with `err` set
    // when it cannot be written: a state made then could not be checked.
    bool prepare_save(std::string& err) {
        if (!in_place()) return true;
        if (!session_) {   // an image no session of ours has written: it gets one as it is now
            session_ = base_session_ = new_session();
            dirty_ = true;
        }
        refresh();
        if (!error_.empty()) err = error_;
        return error_.empty();
    }

    // The session file: "XGEN", version 1, the session, the count, then
    // each chunk as {index, SHA-1}; little-endian.  False when `path`
    // cannot be read or is not one (a missing file: session 0, no chunks).
    static bool read_sidecar(const std::string& path, uint64_t& session, Hashes& hashes) {
        session = 0;
        hashes.clear();
        std::string err;
        const vfs::FilePtr f = vfs::open(path, err);
        if (!f) return false;
        std::vector<uint8_t> b(size_t(std::min<uint64_t>(f->size(), 64ull << 20)));
        if (f->read(0, b.data(), b.size()) != b.size() || b.size() < 20 || std::memcmp(b.data(), "XGEN", 4) != 0 ||
            get(b, 4, 4) != 1)
            return false;
        const uint64_t n = get(b, 16, 4);
        if (b.size() != 20 + n * 24) return false;
        for (uint64_t i = 0; i < n; ++i) {
            Hash h;
            std::memcpy(h.data(), b.data() + 24 + i * 24, h.size());
            hashes.emplace(uint32_t(get(b, 20 + i * 24, 4)), h);
        }
        session = get(b, 8, 8);
        return true;
    }

    // A state's disk: the size, whether it was an image written in place,
    // the session and hashes (in place), and the chunks that differed from
    // the disk as attached, as they were.
    template<class Ar> friend void state(Ar& ar, TrackedDisk& d) {
        uint64_t size = d.size(), session = d.session_;
        bool in_place = d.in_place();
        Hashes hashes = d.hashes_;
        Chunks chunks;
        if constexpr (!Ar::loading) {
            for (const auto& [c, undo] : d.undo_) chunks.emplace(c, d.read_chunk(c));
        }
        ar.local(size, in_place, session, hashes, chunks);
        if constexpr (Ar::loading) {
            ar.check(size == d.size(), "the state's hard disk has " + std::to_string(size) + " bytes, this one " +
                                           std::to_string(d.size()));
            ar.check(in_place == d.in_place(), in_place ? "the state's hard disk was an image file, this one is in RAM"
                                                        : "the state's hard disk was in RAM, this one is an image file");
            for (const auto& [c, bytes] : chunks)
                ar.check(uint64_t(c) * CHUNK < d.size() && bytes.size() == d.chunk_len(c),
                         "a hard disk chunk in the state is not one of this disk's");
            if (ar.ok() && !ar.stores() && d.in_place())
                if (const std::string why = d.load_check(session, hashes, chunks); !why.empty()) ar.check(false, why);
            if (ar.stores()) d.apply(session, std::move(hashes), chunks);
        }
    }

    // Why a state (its session, hashes and chunks) cannot be loaded onto
    // this image, or "".  With this process's writes undone the image is as
    // attached: the session file's then.  A state saved in a session this
    // process began holds every chunk this process changed before the save.
    // Otherwise the state's session must be the attached image's, and each
    // chunk that session wrote must be in the state, or hash now as in the
    // state.
    std::string load_check(uint64_t session, const Hashes& hashes, const Chunks& chunks) const {
        for (uint64_t s : own_sessions_)
            if (s == session) return {};
        const std::string redo = ": load a newer state, or restore the image (and " + sidecar_name() +
                                 ") from when the state was made";
        if (!session || session != base_session_)
            return base_session_ ? "the hard disk image was written after this state was saved" + redo
                                 : "the hard disk image has no record (" + sidecar_name() +
                                       ") of the session the state was saved in" + redo;
        for (const auto& [c, h] : base_hashes_) {
            if (chunks.count(c)) continue;
            const auto s = hashes.find(c);
            if (s == hashes.end() || s->second != h || h == Hash{} || base_hash(c) != h)
                return "the hard disk image was written after this state was saved" + redo;
        }
        for (const auto& [c, h] : hashes)
            if (!chunks.count(c) && !base_hashes_.count(c))
                return "the hard disk image's record (" + sidecar_name() + ") misses chunks the state lists" + redo;
        return {};
    }

    // For tests: the chunks this process changed, and the current session.
    size_t changed_chunks() const { return undo_.size(); }
    uint64_t session() const { return session_; }

private:
    static uint64_t get(const std::vector<uint8_t>& b, size_t at, int n) {
        uint64_t v = 0;
        for (int i = n - 1; i >= 0; --i) v = v << 8 | b[at + size_t(i)];
        return v;
    }
    static void put(std::vector<uint8_t>& b, uint64_t v, int n) {
        for (int i = 0; i < n; ++i) b.push_back(uint8_t(v >> (8 * i)));
    }
    static uint64_t new_session() {
        std::random_device rd;
        uint64_t s = 0;
        while (!s) s = uint64_t(rd()) << 32 | rd();
        return s;
    }
    static Hash sha1(const std::vector<uint8_t>& b) {
        sha1_detail::SHA1_CTX c;
        Hash h;
        sha1_detail::sha1_init(&c);
        sha1_detail::sha1_update(&c, b.data(), b.size());
        sha1_detail::sha1_final(&c, h.data());
        return h;
    }
    std::string sidecar_name() const { return vfs::u8str(vfs::u8path(sidecar_).filename()); }
    size_t chunk_len(uint32_t c) const { return size_t(std::min<uint64_t>(CHUNK, size() - uint64_t(c) * CHUNK)); }
    std::vector<uint8_t> read_chunk(uint32_t c) const {
        std::vector<uint8_t> b(chunk_len(c));
        disk_->read(uint64_t(c) * CHUNK, b.data(), b.size());
        return b;
    }
    // The chunk's hash in the disk as attached (this process's writes undone).
    Hash base_hash(uint32_t c) const {
        const auto u = undo_.find(c);
        return sha1(u != undo_.end() ? u->second : read_chunk(c));
    }

    // Before the first write to chunk `c`: its undo copy; in place, a new
    // session at the first write since the disk was attached, and the chunk
    // in the session file (hash not known) before the image changes.
    void touch(uint32_t c) {
        if (auto [u, fresh] = undo_.try_emplace(c); fresh) u->second = read_chunk(c);
        if (!in_place()) return;
        bool persist = false;
        if (!session_owned_) {
            session_owned_ = true;
            session_ = new_session();
            own_sessions_.push_back(session_);
            hashes_.clear();
            stale_.clear();
            persist = true;
        }
        if (auto [h, fresh] = hashes_.try_emplace(c, Hash{}); fresh) persist = true;
        stale_.insert(c);
        if (persist) write_sidecar();
    }
    // The stale chunks' hashes, then the file.
    void refresh() {
        for (uint32_t c : stale_) hashes_[c] = sha1(read_chunk(c));
        stale_.clear();
        write_sidecar();
    }
    void write_sidecar() {
        dirty_ = true;
        if (!session_) return;   // (nothing of ours to record yet)
        std::vector<uint8_t> b = {'X', 'G', 'E', 'N'};
        put(b, 1, 4);
        put(b, session_, 8);
        put(b, hashes_.size(), 4);
        for (const auto& [c, h] : hashes_) {
            put(b, c, 4);
            b.insert(b.end(), h.begin(), h.end());
        }
        const std::filesystem::path p = vfs::u8path(sidecar_), tmp = vfs::u8path(sidecar_ + ".new");
        std::error_code ec;
        bool wrote;
        {
            std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
            f.write(reinterpret_cast<const char*>(b.data()), std::streamsize(b.size()));
            f.close();
            wrote = bool(f);
        }
        if (wrote) std::filesystem::rename(tmp, p, ec);
        if (!wrote || ec) {
            error_ = sidecar_ + ": cannot be written" + (ec ? " (" + ec.message() + ")" : std::string());
            return;
        }
        error_.clear();
        dirty_ = false;
    }
    // A load that passed: the state's chunks written, the undo copies put
    // back for the chunks it does not hold.  The image is as at the save:
    // its session and hashes are the state's, and writes go on in it.
    void apply(uint64_t session, Hashes hashes, const Chunks& chunks) {
        for (auto u = undo_.begin(); u != undo_.end();) {
            if (chunks.count(u->first)) { ++u; continue; }
            disk_->write(uint64_t(u->first) * CHUNK, u->second.data(), u->second.size());
            u = undo_.erase(u);
        }
        for (const auto& [c, bytes] : chunks) {
            if (auto [u, fresh] = undo_.try_emplace(c); fresh) u->second = read_chunk(c);
            disk_->write(uint64_t(c) * CHUNK, bytes.data(), bytes.size());
        }
        if (!in_place()) return;
        session_ = session;
        hashes_ = std::move(hashes);
        stale_.clear();
        session_owned_ = true;   // (writes after the load go on in the state's session)
        write_sidecar();
    }

    std::shared_ptr<vfs::BlockDisk> disk_;
    std::string sidecar_, identity_, error_;
    std::map<uint32_t, std::vector<uint8_t>> undo_;   // chunk -> its bytes as attached
    // In place: the session file as attached, and as it is now.
    uint64_t base_session_ = 0, session_ = 0;
    Hashes base_hashes_, hashes_;
    std::set<uint32_t> stale_;            // chunks written since their hash was taken
    std::vector<uint64_t> own_sessions_;  // the sessions this process began
    bool session_owned_ = false;          // writes go into session_ without a new one
    bool dirty_ = false;                  // the file is behind session_ / hashes_
};

}  // namespace systems::inline microsoft::xbox
