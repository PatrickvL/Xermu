// icon_atlas.cpp — the title images' atlas texture (icon_atlas.hpp).
#include "frontend/icon_atlas.hpp"

#include "imgui_impl_vulkan.h"

#include <cstring>

namespace {

constexpr uint32_t kSide = frontend::TitleIcons::kSize * frontend::TitleIcons::kGrid;
constexpr VkDeviceSize kIconBytes = VkDeviceSize(frontend::TitleIcons::kSize) * frontend::TitleIcons::kSize * 4;

bool bind_memory(VulkanContext& vk, const VkMemoryRequirements& req, VkMemoryPropertyFlags want, VkDeviceMemory& mem) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(vk.physical, &mp);
    for (uint32_t t = 0; t < mp.memoryTypeCount; ++t)
        if ((req.memoryTypeBits & (1u << t)) && (mp.memoryTypes[t].propertyFlags & want) == want) {
            VkMemoryAllocateInfo ai = {};
            ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            ai.allocationSize = req.size;
            ai.memoryTypeIndex = t;
            return vkAllocateMemory(vk.device, &ai, nullptr, &mem) == VK_SUCCESS;
        }
    return false;
}

} // namespace

bool IconAtlas::init(VulkanContext& vk) {
    VkImageCreateInfo ic = {};
    ic.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ic.imageType = VK_IMAGE_TYPE_2D;
    ic.format = VK_FORMAT_R8G8B8A8_UNORM;
    ic.extent = {kSide, kSide, 1};
    ic.mipLevels = 1;
    ic.arrayLayers = 1;
    ic.samples = VK_SAMPLE_COUNT_1_BIT;
    ic.tiling = VK_IMAGE_TILING_OPTIMAL;
    ic.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ic.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool ok = vkCreateImage(vk.device, &ic, nullptr, &image_) == VK_SUCCESS;
    if (ok) {
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(vk.device, image_, &req);
        ok = bind_memory(vk, req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, image_mem_) &&
             vkBindImageMemory(vk.device, image_, image_mem_, 0) == VK_SUCCESS;
    }
    if (ok) {
        VkImageViewCreateInfo vc = {};
        vc.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vc.image = image_;
        vc.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vc.format = ic.format;
        vc.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        ok = vkCreateImageView(vk.device, &vc, nullptr, &view_) == VK_SUCCESS;
    }
    if (ok) {
        VkSamplerCreateInfo sc = {};
        sc.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        sc.magFilter = sc.minFilter = VK_FILTER_LINEAR;
        sc.addressModeU = sc.addressModeV = sc.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sc.maxLod = 0.0f;
        ok = vkCreateSampler(vk.device, &sc, nullptr, &sampler_) == VK_SUCCESS;
    }
    for (uint32_t f = 0; ok && f < VulkanContext::FRAMES; ++f) {
        VkBufferCreateInfo bc = {};
        bc.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bc.size = kIconBytes * kPerFrame;
        bc.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        ok = vkCreateBuffer(vk.device, &bc, nullptr, &staging_[f]) == VK_SUCCESS;
        if (!ok) break;
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(vk.device, staging_[f], &req);
        ok = bind_memory(vk, req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, staging_mem_[f]) &&
             vkBindBufferMemory(vk.device, staging_[f], staging_mem_[f], 0) == VK_SUCCESS &&
             vkMapMemory(vk.device, staging_mem_[f], 0, VK_WHOLE_SIZE, 0, &mapped_[f]) == VK_SUCCESS;
    }
    if (ok) set_ = ImGui_ImplVulkan_AddTexture(sampler_, view_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (!ok || !set_) destroy(vk.device);
    return set_ != VK_NULL_HANDLE;
}

void IconAtlas::destroy(VkDevice device) {
    if (set_) ImGui_ImplVulkan_RemoveTexture(set_);
    for (uint32_t f = 0; f < VulkanContext::FRAMES; ++f) {
        if (staging_[f]) vkDestroyBuffer(device, staging_[f], nullptr);
        if (staging_mem_[f]) vkFreeMemory(device, staging_mem_[f], nullptr);   // (unmaps)
    }
    if (sampler_) vkDestroySampler(device, sampler_, nullptr);
    if (view_) vkDestroyImageView(device, view_, nullptr);
    if (image_) vkDestroyImage(device, image_, nullptr);
    if (image_mem_) vkFreeMemory(device, image_mem_, nullptr);
    *this = IconAtlas{};
}

void IconAtlas::record(VkCommandBuffer cmd, uint32_t frame, frontend::TitleIcons& icons) {
    if (!set_) return;
    std::vector<frontend::TitleIcons::Upload> ups = icons.take_uploads(kPerFrame);
    if (ups.empty()) return;
    VkBufferImageCopy regions[kPerFrame] = {};
    for (size_t i = 0; i < ups.size(); ++i) {
        std::memcpy(static_cast<uint8_t*>(mapped_[frame]) + i * kIconBytes, ups[i].rgba.data(), size_t(kIconBytes));
        VkBufferImageCopy& r = regions[i];
        r.bufferOffset = i * kIconBytes;
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.imageOffset = {int32_t(uint32_t(ups[i].slot) % frontend::TitleIcons::kGrid * frontend::TitleIcons::kSize),
                         int32_t(uint32_t(ups[i].slot) / frontend::TitleIcons::kGrid * frontend::TitleIcons::kSize), 0};
        r.imageExtent = {frontend::TitleIcons::kSize, frontend::TitleIcons::kSize, 1};
    }
    VkImageMemoryBarrier b = {};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = written_ ? VK_ACCESS_SHADER_READ_BIT : 0;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = written_ ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image_;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, written_ ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    vkCmdCopyBufferToImage(cmd, staging_[frame], image_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, uint32_t(ups.size()), regions);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr,
                         1, &b);
    written_ = true;
}
