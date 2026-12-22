#pragma once
// ---------------------------------------------------------------------------
// nv2a_vk_blocks.hpp — device memory for many images out of a few large
// blocks (the texture cache's host images, the surface pool's targets).
//
// Every vkQueueSubmit costs host time per live VkDeviceMemory on some drivers
// (Mesa ANV on i915 lists each in every execbuf: 6 µs + about 0.3 µs per
// object, measured), so one allocation per image made each submission
// 130-220 µs.  Images of up to BLOCK_BYTES / 2 share blocks of BLOCK_BYTES,
// placed at the image's alignment and bufferImageGranularity; a larger
// image, or one whose block cannot be allocated, gets its own allocation as
// before.  A block whose images are all freed is freed.
// ---------------------------------------------------------------------------

#include <volk.h>
#include <algorithm>
#include <vector>
#include "nv2a_range_heap.hpp"

namespace systems::inline microsoft::xbox {

struct Nv2aVkBlocks {
    static constexpr VkDeviceSize BLOCK_BYTES = VkDeviceSize(32) << 20;
    static constexpr uint32_t OWN = ~0u;   // Allocation::block: its own allocation
    struct Allocation {
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkDeviceSize offset = 0, bytes = 0;
        uint32_t block = OWN;
    };
    struct Block {
        VkDeviceMemory mem = VK_NULL_HANDLE;
        uint32_t type = 0;
        Nv2aRangeHeap heap;
    };
    VkDevice dev = VK_NULL_HANDLE;
    VkDeviceSize granularity = 1;   // bufferImageGranularity
    std::vector<Block> blocks;      // (mem null: a freed block's place)

    void init(VkDevice d, VkPhysicalDevice phys) {
        dev = d;
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(phys, &props);
        granularity = std::max<VkDeviceSize>(props.limits.bufferImageGranularity, 1);
    }
    // Memory of type `type` for `req`, bound to `image`.
    bool bind(VkImage image, const VkMemoryRequirements& req, uint32_t type, Allocation& a) {
        a = Allocation{};
        if (!(req.memoryTypeBits & (1u << type))) return false;
        const VkDeviceSize align = std::max(req.alignment, granularity), bytes = (req.size + align - 1) & ~(align - 1);
        if (req.size <= BLOCK_BYTES / 2 && (align & (align - 1)) == 0) take(type, bytes, align, a);
        if (!a.mem) {
            VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size, type };
            if (vkAllocateMemory(dev, &ai, nullptr, &a.mem) != VK_SUCCESS) { a.mem = VK_NULL_HANDLE; return false; }
            a.bytes = req.size;
        }
        if (vkBindImageMemory(dev, image, a.mem, a.offset) == VK_SUCCESS) return true;
        release(a);
        return false;
    }
    void release(Allocation& a) {
        if (!a.mem) return;
        if (a.block == OWN) {
            vkFreeMemory(dev, a.mem, nullptr);
        } else {
            Block& b = blocks[a.block];
            b.heap.free(a.offset, a.bytes);
            if (!b.heap.used) { vkFreeMemory(dev, b.mem, nullptr); b.mem = VK_NULL_HANDLE; }
        }
        a = Allocation{};
    }
    void destroy() {
        for (Block& b : blocks)
            if (b.mem) vkFreeMemory(dev, b.mem, nullptr);
        blocks.clear();
    }

private:
    void take(uint32_t type, VkDeviceSize bytes, VkDeviceSize align, Allocation& a) {
        uint32_t spare = OWN;
        for (uint32_t i = 0; i < blocks.size(); ++i) {
            Block& b = blocks[i];
            if (!b.mem) { spare = i; continue; }
            if (b.type != type) continue;
            const uint64_t at = b.heap.alloc(bytes, align);
            if (at != Nv2aRangeHeap::NONE) { a = { b.mem, at, bytes, i }; return; }
        }
        VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, BLOCK_BYTES, type };
        VkDeviceMemory mem = VK_NULL_HANDLE;
        if (vkAllocateMemory(dev, &ai, nullptr, &mem) != VK_SUCCESS) return;
        if (spare == OWN) { spare = uint32_t(blocks.size()); blocks.emplace_back(); }
        Block& b = blocks[spare];
        b.mem = mem;
        b.type = type;
        b.heap.init(BLOCK_BYTES);
        a = { mem, b.heap.alloc(bytes, align), bytes, spare };
    }
};

} // namespace systems::xbox
