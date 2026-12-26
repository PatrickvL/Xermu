#pragma once
// ---------------------------------------------------------------------------
// icon_atlas.hpp — the library's title images on the GPU: one RGBA8 atlas
// image of TitleIcons' slots, sampled by ImGui (icon_atlas.cpp).  The
// images read since the last frame are copied in at the start of a frame's
// command buffer, before its render pass, from that frame's staging buffer.
// ---------------------------------------------------------------------------
#include "frontend/title_icons.hpp"
#include "frontend/vk_context.hpp"

#include <cstdint>

class IconAtlas {
public:
    static constexpr uint32_t kPerFrame = 16;   // uploads a frame at most
    // After ImGui_ImplVulkan_Init.  False (and nothing to destroy) on failure.
    bool init(VulkanContext& vk);
    void destroy(VkDevice device);   // after vkDeviceWaitIdle, before ImGui_ImplVulkan_Shutdown
    // The frame's uploads into `cmd` (outside a render pass); `frame`: its
    // frame in flight, whose fence has been waited for.
    void record(VkCommandBuffer cmd, uint32_t frame, frontend::TitleIcons& icons);
    uint64_t texture_id() const { return uint64_t(set_); }   // the ImTextureID

private:
    VkImage image_ = VK_NULL_HANDLE;
    VkDeviceMemory image_mem_ = VK_NULL_HANDLE;
    VkImageView view_ = VK_NULL_HANDLE;
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkDescriptorSet set_ = VK_NULL_HANDLE;
    VkBuffer staging_[VulkanContext::FRAMES] = {};
    VkDeviceMemory staging_mem_[VulkanContext::FRAMES] = {};
    void* mapped_[VulkanContext::FRAMES] = {};
    bool written_ = false;   // the image has left VK_IMAGE_LAYOUT_UNDEFINED
};
