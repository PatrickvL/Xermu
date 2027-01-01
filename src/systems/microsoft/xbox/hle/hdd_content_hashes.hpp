#pragma once
// ---------------------------------------------------------------------------
// hdd_content_hashes.hpp — the HLE hard disk's per-file contents hashes
// (SHA-1), for the save-state digest (HleFs::hdd_digest).
//
// A hash is kept with the file's length and host time, and trusted while
// both match the file's metadata; the files the guest writes are marked dirty
// (their host time is the guest's, which a guest can set back).  The length
// kept and returned is the count of bytes hashed, never the metadata's: on
// Windows a file's size and time as listed (the directory entry) may lag
// behind its contents while a handle writes it, and catch up only when the
// handle closes, at the process's exit.  The hashes persist beside the
// folder, in <hdd_dir>.content-hashes (outside what the guest sees; by path
// below hdd_dir), so a file is read once
// per version, not once per session.  open() starts a thread that hashes
// what the file does not cover, so a first save need not read the disk.
// ---------------------------------------------------------------------------

#include "systems/microsoft/xbox/sha1.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace xbe {

class HddContentHashes {
public:
    using Time = std::filesystem::file_time_type::rep;

    HddContentHashes() = default;
    ~HddContentHashes() { close(); }
    HddContentHashes(const HddContentHashes&) = delete;
    HddContentHashes& operator=(const HddContentHashes&) = delete;

    // The hashes of `hdd_dir` (empty: none), then the warm-up thread.
    void open(const std::string& hdd_dir, bool warm = true) {
        close();
        dir_ = hdd_dir;
        if (dir_.empty()) return;
        read_file();
        if (warm) {
            stop_ = false;
            warm_ = std::thread([this] { warm_up(); });
        }
    }
    void close() {
        stop_ = true;
        if (warm_.joinable()) warm_.join();
        persist();
        std::lock_guard<std::mutex> lock(m_);
        map_.clear();
    }

    // The contents hash of file `p` (below the directory) whose metadata
    // gives this size and time; returns the contents' length.
    uint64_t get(const std::filesystem::path& p, uint64_t size, Time time, uint8_t out[20]) {
        uint64_t length = 0;
        lookup(p, size, time, out, nullptr, &length);
        return length;
    }
    // The guest wrote file `p`: hash it again.
    void dirty(const std::string& p) {
        std::lock_guard<std::mutex> lock(m_);
        Entry& e = map_[rel(p)];
        e.dirty = true;
        ++e.writes;
        changed_ = true;
    }
    // Writes the file if a hash changed.
    void persist() {
        std::lock_guard<std::mutex> lock(m_);
        if (!changed_ || dir_.empty()) return;
        const std::string path = file_path(dir_), tmp = path + ".tmp";
        {
            std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
            if (!f) return;
            static const char* hexd = "0123456789abcdef";
            for (const auto& [k, e] : map_) {
                if (e.dirty) continue;
                std::string h;
                for (uint8_t b : e.sha1) { h += hexd[b >> 4]; h += hexd[b & 15]; }
                f << e.size << '\t' << static_cast<long long>(e.time) << '\t' << h << '\t' << k << '\n';
            }
            if (!f) return;
        }
        std::error_code ec;
        std::filesystem::rename(tmp, path, ec);
        if (!ec) changed_ = false;
    }

    // The hashes' file of hard disk folder `hdd_dir`: beside it.
    static std::string file_path(const std::string& hdd_dir) {
        std::string d = hdd_dir;
        while (d.size() > 1 && (d.back() == '/' || d.back() == '\\')) d.pop_back();
        return d + ".content-hashes";
    }

private:
    struct Entry {
        uint64_t size = 0;   // the bytes hashed
        Time time = 0;
        bool dirty = false;
        uint32_t writes = 0;   // dirty() calls: a hash taken across one is not kept
        uint8_t sha1[20] = {};
    };

    // get(); `stop`: gives up (nothing kept) when it turns true.
    bool lookup(const std::filesystem::path& p, uint64_t size, Time time, uint8_t out[20], const std::atomic<bool>* stop,
                uint64_t* length = nullptr) {
        const std::string key = rel(p);
        uint32_t writes = 0;
        {
            std::lock_guard<std::mutex> lock(m_);
            auto it = map_.find(key);
            if (it != map_.end()) {
                const Entry& e = it->second;
                if (!e.dirty && e.size == size && e.time == time) {
                    std::copy(std::begin(e.sha1), std::end(e.sha1), out);
                    if (length) *length = e.size;
                    return true;
                }
                writes = e.writes;
            }
        }
        uint64_t hashed = 0;
        if (!hash_file(p, out, stop, hashed)) return false;
        if (length) *length = hashed;
        std::lock_guard<std::mutex> lock(m_);
        Entry& e = map_[key];
        if (e.writes != writes) return true;   // written meanwhile (the warm-up thread)
        e.size = hashed;
        e.time = time;
        e.dirty = false;
        std::copy(out, out + 20, e.sha1);
        changed_ = true;
        return true;
    }

    std::string rel(const std::filesystem::path& p) const {
        return std::filesystem::path(p).lexically_relative(dir_).generic_string();
    }
    static bool hash_file(const std::filesystem::path& p, uint8_t out[20], const std::atomic<bool>* stop, uint64_t& length) {
        sha1_detail::SHA1_CTX c;
        sha1_detail::sha1_init(&c);
        bool done = true;
        if (FILE* f = fopen(p.string().c_str(), "rb")) {
            std::vector<uint8_t> buf(65536);
            for (size_t n; (n = fread(buf.data(), 1, buf.size(), f)) > 0;) {
                if (stop && *stop) { done = false; break; }
                sha1_detail::sha1_update(&c, buf.data(), n);
                length += n;
            }
            fclose(f);
        }
        sha1_detail::sha1_final(&c, out);
        return done;
    }
    void read_file() {
        std::ifstream f(file_path(dir_), std::ios::binary);
        std::lock_guard<std::mutex> lock(m_);
        for (std::string line; std::getline(f, line);) {
            std::istringstream s(line);
            Entry e;
            long long t = 0;
            std::string h, k;
            if (!(s >> e.size >> t >> h) || h.size() != 40 || s.get() != '\t' || !std::getline(s, k) || k.empty()) continue;
            e.time = static_cast<Time>(t);
            bool ok = true;
            for (int i = 0; i < 20 && ok; ++i) {
                auto nib = [&](char ch) { return ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : (ok = false, 0); };
                e.sha1[i] = uint8_t(nib(h[2 * i]) << 4 | nib(h[2 * i + 1]));
            }
            if (ok) map_[k] = e;
        }
        changed_ = false;
    }
    // Every regular file below the directory whose hash the map lacks.
    void warm_up() {
        std::error_code ec;
        uint8_t out[20];
        for (auto it = std::filesystem::recursive_directory_iterator(dir_, ec);
             !ec && !stop_ && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
            std::error_code fec;
            if (!it->is_regular_file(fec)) continue;
            const uint64_t size = it->file_size(fec);
            const Time time = it->last_write_time(fec).time_since_epoch().count();
            if (!fec) lookup(it->path(), size, time, out, &stop_);
        }
        persist();
    }

    std::string dir_;
    std::mutex m_;
    std::unordered_map<std::string, Entry> map_;
    bool changed_ = false;
    std::atomic<bool> stop_{true};
    std::thread warm_;
};

}  // namespace xbe
