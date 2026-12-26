#pragma once
// ---------------------------------------------------------------------------
// title_icons.hpp — the library's title images (each XBE's $$XTIMAGE,
// library.hpp read_title_image), read on a thread of their own when a title
// is first shown, scaled to kSize x kSize and kept in the slots of one atlas
// texture (icon_atlas.hpp uploads them); when all slots are taken, the
// least recently shown title's is given away.  No download: the images come
// from the titles' own files.
// ---------------------------------------------------------------------------
#include "frontend/library.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace frontend {

class TitleIcons {
public:
    static constexpr uint32_t kSize = 64;   // texels a side
    static constexpr uint32_t kGrid = 16;   // slots a side of the atlas
    static constexpr int kSlots = int(kGrid * kGrid);
    using Reader = std::function<bool(const std::string& path, TitleImage& out)>;

    explicit TitleIcons(Reader read = read_title_image);
    ~TitleIcons();
    TitleIcons(const TitleIcons&) = delete;
    TitleIcons& operator=(const TitleIcons&) = delete;

    // A title's slot once its image is uploaded; -1 before, or when it has
    // none.  The first call asks for it.  (UI thread.)
    int slot(const std::string& path);

    struct Upload {
        int slot;
        std::vector<uint32_t> rgba;   // kSize x kSize
    };
    // Up to `max` images read since the last call, each given a slot; once
    // per frame, before the frame's uploads.  (UI thread.)
    std::vector<Upload> take_uploads(size_t max);

    // A slot's texture coordinates in the atlas.
    static void uv(int slot, float& u0, float& v0, float& u1, float& v1);
    // An image scaled to kSize x kSize: averaged down, repeated up.
    static std::vector<uint32_t> fit(const TitleImage& img);

private:
    struct Item {
        int slot = -1;
        uint64_t shown = 0;   // the frame it was last asked for
    };
    struct Worker;
    std::unordered_map<std::string, Item> items_;
    std::array<std::string, size_t(kSlots)> owner_;   // each slot's title ("" free)
    uint64_t frame_ = 1;
    std::shared_ptr<Worker> worker_;
    int free_slot();
};

} // namespace frontend
