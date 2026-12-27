// title_icons.cpp — the library's title images (title_icons.hpp).
#include "frontend/title_icons.hpp"
#include "frontend/paths.hpp"
#include "systems/microsoft/xbox/hle/game_patches.hpp"
#include "vfs/vfs.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace frontend {

// The reads, on a thread of their own; left to end with the process when
// the owner goes (a read from an archive can take long).
struct TitleIcons::Worker {
    Reader read;
    std::mutex m;
    std::condition_variable cv;
    std::deque<std::string> want;
    std::deque<std::pair<std::string, std::vector<uint32_t>>> got;   // empty: no image
    bool stop = false, started = false;

    void run() {
        std::unique_lock<std::mutex> lock(m);
        for (;;) {
            cv.wait(lock, [&] { return stop || !want.empty(); });
            if (stop) return;
            std::string path = std::move(want.front());
            want.pop_front();
            lock.unlock();
            TitleImage img;
            std::vector<uint32_t> rgba;
            if (read(path, img) && img.width && img.height) rgba = fit(img);
            lock.lock();
            got.emplace_back(std::move(path), std::move(rgba));
        }
    }
};

TitleIcons::TitleIcons(Reader read) : worker_(std::make_shared<Worker>()) {
    if (!read) read = [](const std::string& path, TitleImage& out) { return read_kept(default_dir(), path, out); };
    worker_->read = std::move(read);
}

TitleIcons::~TitleIcons() {
    std::lock_guard<std::mutex> lock(worker_->m);
    worker_->stop = true;
    worker_->cv.notify_all();
}

std::string TitleIcons::default_dir() {
    return path_to_utf8(path_from_utf8(xbe::patches::default_patch_dir()).parent_path() / "icons");
}

bool TitleIcons::read_kept(const std::string& dir, const std::string& path, TitleImage& out) {
    namespace fs = std::filesystem;
    uint64_t h = 0xcbf29ce484222325ull;   // FNV-1a of the file's identity
    for (unsigned char c : vfs::identity(path)) h = (h ^ c) * 0x100000001b3ull;
    char name[24];
    snprintf(name, sizeof name, "%016llx.rgba", (unsigned long long)h);
    const fs::path kept = path_from_utf8(dir) / name;
    const size_t bytes = size_t(kSize) * kSize * 4;
    out = TitleImage{kSize, kSize, std::vector<uint32_t>(size_t(kSize) * kSize)};
    if (!dir.empty() && std::ifstream(kept, std::ios::binary).read(reinterpret_cast<char*>(out.rgba.data()), std::streamsize(bytes)))
        return true;
    TitleImage img;
    if (!read_title_image(path, img) || !img.width || !img.height) return false;
    out.rgba = fit(img);
    if (dir.empty()) return true;
    std::error_code ec;
    fs::create_directories(path_from_utf8(dir), ec);
    const fs::path tmp = kept.string() + ".tmp";
    if (std::ofstream(tmp, std::ios::binary).write(reinterpret_cast<const char*>(out.rgba.data()), std::streamsize(bytes)))
        fs::rename(tmp, kept, ec);
    return true;
}

int TitleIcons::slot(const std::string& path) {
    auto [it, fresh] = items_.try_emplace(path);
    it->second.shown = frame_;
    if (fresh) {
        std::lock_guard<std::mutex> lock(worker_->m);
        worker_->want.push_back(path);
        if (!worker_->started) {
            worker_->started = true;
            std::thread([w = worker_] { w->run(); }).detach();
        }
        worker_->cv.notify_one();
    }
    return it->second.slot;
}

int TitleIcons::free_slot() {
    int best = 0;
    uint64_t oldest = UINT64_MAX;
    for (int s = 0; s < kSlots; ++s) {
        if (owner_[size_t(s)].empty()) return s;
        const uint64_t shown = items_[owner_[size_t(s)]].shown;
        if (shown < oldest) { oldest = shown; best = s; }
    }
    items_.erase(owner_[size_t(best)]);   // asked for again when shown again
    return best;
}

std::vector<TitleIcons::Upload> TitleIcons::take_uploads(size_t max) {
    ++frame_;
    std::vector<Upload> out;
    std::lock_guard<std::mutex> lock(worker_->m);
    while (out.size() < max && !worker_->got.empty()) {
        auto [path, rgba] = std::move(worker_->got.front());
        worker_->got.pop_front();
        auto it = items_.find(path);
        if (it == items_.end() || rgba.empty()) continue;
        const int s = free_slot();
        owner_[size_t(s)] = path;
        items_[path].slot = s;   // (free_slot may have rehashed the map)
        out.push_back({s, std::move(rgba)});
    }
    return out;
}

void TitleIcons::uv(int slot, float& u0, float& v0, float& u1, float& v1) {
    const float step = 1.0f / float(kGrid);
    u0 = float(uint32_t(slot) % kGrid) * step;
    v0 = float(uint32_t(slot) / kGrid) * step;
    u1 = u0 + step;
    v1 = v0 + step;
}

std::vector<uint32_t> TitleIcons::fit(const TitleImage& img) {
    std::vector<uint32_t> out(size_t(kSize) * kSize);
    const uint32_t bw = std::max(img.width / kSize, 1u), bh = std::max(img.height / kSize, 1u);
    for (uint32_t y = 0; y < kSize; ++y)
        for (uint32_t x = 0; x < kSize; ++x) {
            const uint32_t sx = x * img.width / kSize, sy = y * img.height / kSize;
            uint32_t sum[4] = {};
            for (uint32_t j = 0; j < bh; ++j)
                for (uint32_t i = 0; i < bw; ++i) {
                    const uint32_t v = img.rgba[size_t(sy + j) * img.width + sx + i];
                    for (int c = 0; c < 4; ++c) sum[c] += (v >> (8 * c)) & 0xFFu;
                }
            const uint32_t n = bw * bh;
            uint32_t v = 0;
            for (int c = 0; c < 4; ++c) v |= ((sum[c] + n / 2) / n) << (8 * c);
            out[size_t(y) * kSize + x] = v;
        }
    return out;
}

} // namespace frontend
