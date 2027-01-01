// ---------------------------------------------------------------------------
// nv2a_vk_texcache.cpp — the NV2A decoded-texture cache (see the header).
// The level layout is the shaders' own: nv2a_texdecode.glsl (nv_tex_setup,
// nv_level_size, nv_level_bytes).
// ---------------------------------------------------------------------------
#include "nv2a_vk_texcache.hpp"
#include "nv2a_fs_key.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include "cpu/log.hpp"
#include "bcselftest.comp.glsl.h"
#include "texbufselftest.comp.glsl.h"
#include "filterselftest.comp.glsl.h"

#include "nv2a_draw_record.hpp"
#include "nv2a_texdecode_cpp.hpp"

namespace systems::inline microsoft::xbox {
namespace {

// Draw state snapshot / extension record fields (nv2a_common.glsl).
using namespace nv2a_rec;   // (the record fields, sizes and areas, nv2a_draw_record.hpp)

using NvTex = glsl::TexDecode::NvTex;
glsl::TexDecode g_layout;   // (layout only: no RAM)
bool fmt_linear(uint32_t cf) { return g_layout.nv_fmt_linear(cf); }
// The guest RAM bytes a texture's texel reads cover from its offset: a
// linear one's rows up to its last texel (4:2:2 YUV: up to its last pixel
// pair, read as one dword), else its chain (a cube map's six faces, each
// but the last 128-byte aligned).
uint64_t source_bytes(const NvTex& t) {
    if (t.lin) {
        const uint64_t row = uint64_t(g_layout.nv_fmt_yuv(t.cf) ? (t.sx + 1u) & ~1u : t.sx) * t.bpp;
        return (t.sy ? uint64_t(t.sy - 1) * t.pitch : 0) + row;
    }
    const uint64_t chain = g_layout.nv_chain_bytes(t);
    return t.cube ? 5 * ((chain + 127) & ~uint64_t(127)) + chain : chain;
}

// 64-bit content hash (four multiply-rotate lanes over 32-byte blocks).
uint64_t rotl(uint64_t v, int r) { return (v << r) | (v >> (64 - r)); }
uint64_t hash_bytes(const uint8_t* p, size_t n) {
    constexpr uint64_t K1 = 0x9E3779B185EBCA87ull, K2 = 0xC2B2AE3D27D4EB4Full;
    uint64_t h[4] = { K1 + K2, K2, 0, 0 - K1 };
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        for (int l = 0; l < 4; ++l) {
            uint64_t v;
            std::memcpy(&v, p + i + l * 8, 8);
            h[l] = rotl(h[l] + v * K2, 31) * K1;
        }
    }
    uint64_t r = rotl(h[0], 1) + rotl(h[1], 7) + rotl(h[2], 12) + rotl(h[3], 18) + n;
    for (; i < n; ++i) r = rotl(r ^ (p[i] * K1), 11) * K2;
    r ^= r >> 33; r *= K2; r ^= r >> 29; r *= K1; r ^= r >> 32;
    return r;
}

uint32_t find_memory(VkPhysicalDevice phys, uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

bool make_buffer(VkDevice dev, VkPhysicalDevice phys, VkDeviceSize size, VkMemoryPropertyFlags props,
                 VkBuffer& buf, VkDeviceMemory& mem) {
    VkBufferCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    ci.size = size;
    ci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(dev, &ci, nullptr, &buf) != VK_SUCCESS) { buf = VK_NULL_HANDLE; return false; }
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, buf, &req);
    uint32_t mt = find_memory(phys, req.memoryTypeBits, props);
    if (mt == UINT32_MAX) mt = find_memory(phys, req.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = mt;
    if (mt == UINT32_MAX || vkAllocateMemory(dev, &ai, nullptr, &mem) != VK_SUCCESS) {
        vkDestroyBuffer(dev, buf, nullptr);
        buf = VK_NULL_HANDLE;
        mem = VK_NULL_HANDLE;
        return false;
    }
    vkBindBufferMemory(dev, buf, mem, 0);
    return true;
}

bool make_buffer_usage(VkDevice dev, VkPhysicalDevice phys, VkDeviceSize size, VkBufferUsageFlags usage,
                       VkMemoryPropertyFlags props, VkBuffer& buf, VkDeviceMemory& mem) {
    VkBufferCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    ci.size = size;
    ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(dev, &ci, nullptr, &buf) != VK_SUCCESS) { buf = VK_NULL_HANDLE; return false; }
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, buf, &req);
    const uint32_t mt = find_memory(phys, req.memoryTypeBits, props);
    VkMemoryAllocateInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = mt;
    if (mt == UINT32_MAX || vkAllocateMemory(dev, &ai, nullptr, &mem) != VK_SUCCESS) {
        vkDestroyBuffer(dev, buf, nullptr);
        buf = VK_NULL_HANDLE;
        mem = VK_NULL_HANDLE;
        return false;
    }
    vkBindBufferMemory(dev, buf, mem, 0);
    return true;
}

} // namespace

void Nv2aTexCache::bc_selftest(VkDevice dev, VkPhysicalDevice phys, VkQueue queue, uint32_t family,
                               bool bc_feature) {
    for (bool& b : bc_exact) b = false;
    if (!bc_feature) {
        xlog::print(xlog::Level::info, "[texcache] BC self-test: no textureCompressionBC: DXT stays decoded\n");
        return;
    }
    const VkFormat fmts[3] = { VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC2_UNORM_BLOCK, VK_FORMAT_BC3_UNORM_BLOCK };
    for (VkFormat f : fmts) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(phys, f, &fp);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
            xlog::print(xlog::Level::info, "[texcache] BC self-test: BC format %d not sampleable: DXT stays decoded\n",
                        int(f));
            return;
        }
    }
    const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    constexpr uint32_t TEXELS = 3 * 4096;
    VkBuffer blocks = VK_NULL_HANDLE, result = VK_NULL_HANDLE;
    VkDeviceMemory blocks_mem = VK_NULL_HANDLE, result_mem = VK_NULL_HANDLE;
    VkImage img[3] = {};
    VkDeviceMemory img_mem[3] = {};
    VkImageView view[3] = {};
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkCommandPool cpool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool ok = make_buffer_usage(dev, phys, 3 * 4096, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                host, blocks, blocks_mem) &&
              make_buffer_usage(dev, phys, TEXELS * 32, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, host, result, result_mem);
    // The blocks: pseudo-random, the first ones with equal / extreme endpoints.
    if (ok) {
        void* p = nullptr;
        vkMapMemory(dev, blocks_mem, 0, VK_WHOLE_SIZE, 0, &p);
        uint8_t* b = static_cast<uint8_t*>(p);
        uint64_t x = 0x243F6A8885A308D3ull;
        for (uint32_t i = 0; i < 3 * 4096; ++i) {
            x ^= x << 13; x ^= x >> 7; x ^= x << 17;
            b[i] = uint8_t(x >> 24);
        }
        auto put16 = [&](uint32_t at, uint16_t v) { b[at] = uint8_t(v); b[at + 1] = uint8_t(v >> 8); };
        const uint16_t ends[6][2] = { { 0, 0 }, { 0xFFFF, 0xFFFF }, { 0xFFFF, 0 }, { 0, 0xFFFF }, { 0x1234, 0x1234 },
                                      { 0xF800, 0x07E0 } };
        for (uint32_t f = 0; f < 3; ++f)
            for (uint32_t k = 0; k < 6; ++k) {
                const uint32_t at = f * 4096 + k * (f == 0 ? 8 : 16) + (f == 0 ? 0 : 8);
                put16(at, ends[k][0]);
                put16(at + 2, ends[k][1]);
                if (f == 2) { b[f * 4096 + k * 16] = uint8_t(ends[k][0]); b[f * 4096 + k * 16 + 1] = uint8_t(ends[k][1] >> 8); }
            }
        vkUnmapMemory(dev, blocks_mem);
    }
    for (uint32_t f = 0; ok && f < 3; ++f) {
        VkImageCreateInfo ic = {};
        ic.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ic.imageType = VK_IMAGE_TYPE_2D;
        ic.format = fmts[f];
        ic.extent = { 64, 64, 1 };
        ic.mipLevels = 1;
        ic.arrayLayers = 1;
        ic.samples = VK_SAMPLE_COUNT_1_BIT;
        ic.tiling = VK_IMAGE_TILING_OPTIMAL;
        ic.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ic.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ok = vkCreateImage(dev, &ic, nullptr, &img[f]) == VK_SUCCESS;
        if (!ok) break;
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(dev, img[f], &req);
        VkMemoryAllocateInfo ai = {};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = find_memory(phys, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (ai.memoryTypeIndex == UINT32_MAX) ai.memoryTypeIndex = find_memory(phys, req.memoryTypeBits, 0);
        ok = ai.memoryTypeIndex != UINT32_MAX && vkAllocateMemory(dev, &ai, nullptr, &img_mem[f]) == VK_SUCCESS;
        if (!ok) break;
        vkBindImageMemory(dev, img[f], img_mem[f], 0);
        VkImageViewCreateInfo vc = {};
        vc.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vc.image = img[f];
        vc.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vc.format = fmts[f];
        vc.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        ok = vkCreateImageView(dev, &vc, nullptr, &view[f]) == VK_SUCCESS;
    }
    if (ok) {
        VkSamplerCreateInfo sc = {};
        sc.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        sc.magFilter = sc.minFilter = VK_FILTER_NEAREST;
        sc.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sc.addressModeU = sc.addressModeV = sc.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        ok = vkCreateSampler(dev, &sc, nullptr, &sampler) == VK_SUCCESS;
    }
    if (ok) {
        VkDescriptorSetLayoutBinding b[5] = {};
        const uint32_t ids[5] = { 1, 7, 9, 10, 11 };
        for (uint32_t i = 0; i < 5; ++i) {
            b[i].binding = ids[i];
            b[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            b[i].descriptorCount = 1;
            b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        }
        VkDescriptorSetLayoutCreateInfo dci = {};
        dci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dci.bindingCount = 5;
        dci.pBindings = b;
        ok = vkCreateDescriptorSetLayout(dev, &dci, nullptr, &dsl) == VK_SUCCESS;
        VkPipelineLayoutCreateInfo pli = {};
        pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &dsl;
        ok = ok && vkCreatePipelineLayout(dev, &pli, nullptr, &pl) == VK_SUCCESS;
        VkShaderModuleCreateInfo mi = {};
        mi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        mi.codeSize = spv_bcselftest_comp_size * sizeof(uint32_t);
        mi.pCode = spv_bcselftest_comp;
        VkShaderModule m = VK_NULL_HANDLE;
        ok = ok && vkCreateShaderModule(dev, &mi, nullptr, &m) == VK_SUCCESS;
        if (ok) {
            VkComputePipelineCreateInfo ci = {};
            ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            ci.stage.module = m;
            ci.stage.pName = "main";
            ci.layout = pl;
            ok = vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, nullptr, &pipe) == VK_SUCCESS;
            vkDestroyShaderModule(dev, m, nullptr);
        }
    }
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (ok) {
        VkDescriptorPoolSize sizes[2] = { { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 },
                                          { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3 } };
        VkDescriptorPoolCreateInfo pci = {};
        pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        pci.maxSets = 1;
        pci.poolSizeCount = 2;
        pci.pPoolSizes = sizes;
        ok = vkCreateDescriptorPool(dev, &pci, nullptr, &pool) == VK_SUCCESS;
        VkDescriptorSetAllocateInfo ai = {};
        ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        ai.descriptorPool = pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &dsl;
        ok = ok && vkAllocateDescriptorSets(dev, &ai, &set) == VK_SUCCESS;
    }
    if (ok) {
        VkDescriptorBufferInfo bi[2] = { { blocks, 0, VK_WHOLE_SIZE }, { result, 0, VK_WHOLE_SIZE } };
        VkDescriptorImageInfo ii[3];
        VkWriteDescriptorSet w[5] = {};
        for (uint32_t i = 0; i < 5; ++i) {
            w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[i].dstSet = set;
            w[i].descriptorCount = 1;
            if (i < 2) {
                w[i].dstBinding = i == 0 ? 1 : 7;
                w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                w[i].pBufferInfo = &bi[i];
            } else {
                ii[i - 2] = { sampler, view[i - 2], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                w[i].dstBinding = 9 + (i - 2);
                w[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                w[i].pImageInfo = &ii[i - 2];
            }
        }
        vkUpdateDescriptorSets(dev, 5, w, 0, nullptr);
        VkCommandPoolCreateInfo cpi = {};
        cpi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpi.queueFamilyIndex = family;
        ok = vkCreateCommandPool(dev, &cpi, nullptr, &cpool) == VK_SUCCESS;
        VkFenceCreateInfo fci = {};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        ok = ok && vkCreateFence(dev, &fci, nullptr, &fence) == VK_SUCCESS;
    }
    if (ok) {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkCommandBufferAllocateInfo cai = {};
        cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cai.commandPool = cpool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        vkAllocateCommandBuffers(dev, &cai, &cmd);
        VkCommandBufferBeginInfo bgi = {};
        bgi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bgi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &bgi);
        VkImageMemoryBarrier ib[3] = {};
        for (uint32_t f = 0; f < 3; ++f) {
            ib[f].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            ib[f].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            ib[f].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            ib[f].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            ib[f].srcQueueFamilyIndex = ib[f].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ib[f].image = img[f];
            ib[f].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        }
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 3, ib);
        for (uint32_t f = 0; f < 3; ++f) {
            VkBufferImageCopy r = {};
            r.bufferOffset = f * 4096;
            r.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            r.imageExtent = { 64, 64, 1 };
            vkCmdCopyBufferToImage(cmd, blocks, img[f], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
            ib[f].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            ib[f].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            ib[f].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            ib[f].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr,
                             0, nullptr, 3, ib);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &set, 0, nullptr);
        vkCmdDispatch(cmd, TEXELS / 64, 1, 1);
        VkMemoryBarrier mb = {};
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0,
                             nullptr, 0, nullptr);
        vkEndCommandBuffer(cmd);
        VkSubmitInfo si = {};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        ok = vkQueueSubmit(queue, 1, &si, fence) == VK_SUCCESS &&
             vkWaitForFences(dev, 1, &fence, VK_TRUE, 10'000'000'000ull) == VK_SUCCESS;
    }
    if (ok) {
        void* p = nullptr;
        vkMapMemory(dev, result_mem, 0, VK_WHOLE_SIZE, 0, &p);
        std::vector<uint32_t> r(TEXELS * 8);
        std::memcpy(r.data(), p, r.size() * 4);
        vkUnmapMemory(dev, result_mem);
        static const char* names[3] = { "BC1", "BC2", "BC3" };
        for (uint32_t f = 0; f < 3; ++f) {
            uint32_t bad = 0, first = NONE;
            for (uint32_t t = 0; t < 4096; ++t) {
                const uint32_t* q = &r[(f * 4096 + t) * 8];
                if (std::memcmp(q, q + 4, 16) != 0) { if (first == NONE) first = t; ++bad; }
            }
            bc_exact[f] = bad == 0;
            if (bad) {
                const uint32_t* q = &r[(f * 4096 + first) * 8];
                float a[8];
                std::memcpy(a, q, 32);
                xlog::print(xlog::Level::info,
                            "[texcache] BC self-test %s: %u / 4096 texels differ (first: texel %u, shader %.9g %.9g "
                            "%.9g %.9g, BC %.9g %.9g %.9g %.9g): stays decoded\n",
                            names[f], bad, first, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
            } else {
                xlog::print(xlog::Level::info, "[texcache] BC self-test %s: exact\n", names[f]);
            }
        }
    } else {
        xlog::print(xlog::Level::info, "[texcache] BC self-test: could not run: DXT stays decoded\n");
    }
    if (fence) vkDestroyFence(dev, fence, nullptr);
    if (cpool) vkDestroyCommandPool(dev, cpool, nullptr);
    if (pool) vkDestroyDescriptorPool(dev, pool, nullptr);
    if (pipe) vkDestroyPipeline(dev, pipe, nullptr);
    if (pl) vkDestroyPipelineLayout(dev, pl, nullptr);
    if (dsl) vkDestroyDescriptorSetLayout(dev, dsl, nullptr);
    if (sampler) vkDestroySampler(dev, sampler, nullptr);
    for (uint32_t f = 0; f < 3; ++f) {
        if (view[f]) vkDestroyImageView(dev, view[f], nullptr);
        if (img[f]) vkDestroyImage(dev, img[f], nullptr);
        if (img_mem[f]) vkFreeMemory(dev, img_mem[f], nullptr);
    }
    if (blocks) vkDestroyBuffer(dev, blocks, nullptr);
    if (blocks_mem) vkFreeMemory(dev, blocks_mem, nullptr);
    if (result) vkDestroyBuffer(dev, result, nullptr);
    if (result_mem) vkFreeMemory(dev, result_mem, nullptr);
}

void Nv2aTexCache::filter_selftest(VkDevice dev, VkPhysicalDevice phys, VkQueue queue, uint32_t family) {
    filter_exact = false;
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(phys, &props);
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_R8G8B8A8_UNORM, &fp);
    if (props.limits.subTexelPrecisionBits < 8 ||
        !(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) {
        xlog::print(xlog::Level::info, "[texcache] filter self-test: %u sub-texel bits / no RGBA8 linear filter: off\n",
                    props.limits.subTexelPrecisionBits);
        return;
    }
    const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    constexpr uint32_t SAMPLES = 9 * 8192, LEVELS = 3, SX = 4096, SY = 16;
    constexpr uint32_t TEXEL_BYTES = (SX * SY + SX * SY / 4 + SX * SY / 16) * 4;
    VkBuffer src = VK_NULL_HANDLE, out = VK_NULL_HANDLE;
    VkDeviceMemory src_mem = VK_NULL_HANDLE, out_mem = VK_NULL_HANDLE;
    VkImage img = VK_NULL_HANDLE;
    VkDeviceMemory img_mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler smp[3] = {};
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkCommandPool cpool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool ok = make_buffer_usage(dev, phys, TEXEL_BYTES, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, host, src, src_mem) &&
              make_buffer_usage(dev, phys, SAMPLES * 32, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, host, out, out_mem);
    // The texels: pseudo-random bytes, every level; some 0 / 255 neighbours.
    if (ok) {
        void* p = nullptr;
        ok = vkMapMemory(dev, src_mem, 0, VK_WHOLE_SIZE, 0, &p) == VK_SUCCESS;
        if (ok) {
            uint8_t* b = static_cast<uint8_t*>(p);
            uint64_t x = 0x9E3779B97F4A7C15ull;
            for (uint32_t i = 0; i < TEXEL_BYTES; ++i) {
                x ^= x << 13; x ^= x >> 7; x ^= x << 17;
                b[i] = uint8_t(x >> 24);
            }
            for (uint32_t i = 0; i < TEXEL_BYTES; i += 52) b[i] = (i / 52) & 1 ? 255 : 0;
            vkUnmapMemory(dev, src_mem);
        }
    }
    if (ok) {
        VkImageCreateInfo ic = {};
        ic.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ic.imageType = VK_IMAGE_TYPE_2D;
        ic.format = VK_FORMAT_R8G8B8A8_UNORM;
        ic.extent = { SX, SY, 1 };
        ic.mipLevels = LEVELS;
        ic.arrayLayers = 1;
        ic.samples = VK_SAMPLE_COUNT_1_BIT;
        ic.tiling = VK_IMAGE_TILING_OPTIMAL;
        ic.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ic.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ok = vkCreateImage(dev, &ic, nullptr, &img) == VK_SUCCESS;
    }
    if (ok) {
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(dev, img, &req);
        VkMemoryAllocateInfo ai = {};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = find_memory(phys, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (ai.memoryTypeIndex == UINT32_MAX) ai.memoryTypeIndex = find_memory(phys, req.memoryTypeBits, 0);
        ok = ai.memoryTypeIndex != UINT32_MAX && vkAllocateMemory(dev, &ai, nullptr, &img_mem) == VK_SUCCESS &&
             vkBindImageMemory(dev, img, img_mem, 0) == VK_SUCCESS;
    }
    if (ok) {
        VkImageViewCreateInfo vc = {};
        vc.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vc.image = img;
        vc.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vc.format = VK_FORMAT_R8G8B8A8_UNORM;
        vc.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, LEVELS, 0, 1 };
        ok = vkCreateImageView(dev, &vc, nullptr, &view) == VK_SUCCESS;
    }
    const VkSamplerAddressMode modes[3] = { VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
                                            VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE };
    for (uint32_t m = 0; ok && m < 3; ++m) {
        VkSamplerCreateInfo sc = {};
        sc.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        sc.magFilter = sc.minFilter = VK_FILTER_LINEAR;
        sc.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sc.addressModeU = sc.addressModeV = sc.addressModeW = modes[m];
        sc.maxLod = float(LEVELS - 1);
        ok = vkCreateSampler(dev, &sc, nullptr, &smp[m]) == VK_SUCCESS;
    }
    if (ok) {
        VkDescriptorSetLayoutBinding b[4] = {};
        for (uint32_t i = 0; i < 4; ++i) {
            b[i].binding = i;
            b[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            b[i].descriptorCount = 1;
            b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        }
        VkDescriptorSetLayoutCreateInfo dci = {};
        dci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dci.bindingCount = 4;
        dci.pBindings = b;
        ok = vkCreateDescriptorSetLayout(dev, &dci, nullptr, &dsl) == VK_SUCCESS;
        VkPipelineLayoutCreateInfo pli = {};
        pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &dsl;
        ok = ok && vkCreatePipelineLayout(dev, &pli, nullptr, &pl) == VK_SUCCESS;
        VkShaderModuleCreateInfo mi = {};
        mi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        mi.codeSize = spv_filterselftest_comp_size * sizeof(uint32_t);
        mi.pCode = spv_filterselftest_comp;
        VkShaderModule m = VK_NULL_HANDLE;
        ok = ok && vkCreateShaderModule(dev, &mi, nullptr, &m) == VK_SUCCESS;
        if (ok) {
            VkComputePipelineCreateInfo ci = {};
            ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            ci.stage.module = m;
            ci.stage.pName = "main";
            ci.layout = pl;
            ok = vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, nullptr, &pipe) == VK_SUCCESS;
            vkDestroyShaderModule(dev, m, nullptr);
        }
    }
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (ok) {
        VkDescriptorPoolSize sizes[2] = { { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 },
                                          { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3 } };
        VkDescriptorPoolCreateInfo pci = {};
        pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        pci.maxSets = 1;
        pci.poolSizeCount = 2;
        pci.pPoolSizes = sizes;
        ok = vkCreateDescriptorPool(dev, &pci, nullptr, &pool) == VK_SUCCESS;
        VkDescriptorSetAllocateInfo ai = {};
        ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        ai.descriptorPool = pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &dsl;
        ok = ok && vkAllocateDescriptorSets(dev, &ai, &set) == VK_SUCCESS;
    }
    if (ok) {
        VkDescriptorBufferInfo bi = { out, 0, VK_WHOLE_SIZE };
        VkDescriptorImageInfo ii[3];
        VkWriteDescriptorSet w[4] = {};
        for (uint32_t i = 0; i < 4; ++i) {
            w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[i].dstSet = set;
            w[i].dstBinding = i;
            w[i].descriptorCount = 1;
            if (i == 0) {
                w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                w[i].pBufferInfo = &bi;
            } else {
                ii[i - 1] = { smp[i - 1], view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                w[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                w[i].pImageInfo = &ii[i - 1];
            }
        }
        vkUpdateDescriptorSets(dev, 4, w, 0, nullptr);
        VkCommandPoolCreateInfo cpi = {};
        cpi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpi.queueFamilyIndex = family;
        ok = vkCreateCommandPool(dev, &cpi, nullptr, &cpool) == VK_SUCCESS;
        VkFenceCreateInfo fci = {};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        ok = ok && vkCreateFence(dev, &fci, nullptr, &fence) == VK_SUCCESS;
    }
    if (ok) {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkCommandBufferAllocateInfo cai = {};
        cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cai.commandPool = cpool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        ok = vkAllocateCommandBuffers(dev, &cai, &cmd) == VK_SUCCESS;
        if (ok) {
            VkCommandBufferBeginInfo bgi = {};
            bgi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            bgi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(cmd, &bgi);
            VkImageMemoryBarrier ib = {};
            ib.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            ib.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ib.image = img;
            ib.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, LEVELS, 0, 1 };
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                                 0, nullptr, 1, &ib);
            VkBufferImageCopy r[LEVELS] = {};
            for (uint32_t l = 0, at = 0; l < LEVELS; ++l) {
                r[l].bufferOffset = at;
                r[l].imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1 };
                r[l].imageExtent = { SX >> l, SY >> l, 1 };
                at += (SX >> l) * (SY >> l) * 4;
            }
            vkCmdCopyBufferToImage(cmd, src, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, LEVELS, r);
            ib.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            ib.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            ib.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                                 nullptr, 0, nullptr, 1, &ib);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &set, 0, nullptr);
            vkCmdDispatch(cmd, SAMPLES / 64, 1, 1);
            VkMemoryBarrier mb = {};
            mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
            mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0,
                                 nullptr, 0, nullptr);
            vkEndCommandBuffer(cmd);
            VkSubmitInfo si = {};
            si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si.commandBufferCount = 1;
            si.pCommandBuffers = &cmd;
            ok = vkQueueSubmit(queue, 1, &si, fence) == VK_SUCCESS &&
                 vkWaitForFences(dev, 1, &fence, VK_TRUE, 10'000'000'000ull) == VK_SUCCESS;
        }
    }
    if (ok) {
        void* p = nullptr;
        ok = vkMapMemory(dev, out_mem, 0, VK_WHOLE_SIZE, 0, &p) == VK_SUCCESS;
        if (ok) {
            const uint32_t* r = static_cast<const uint32_t*>(p);
            uint32_t bad = 0, first = NONE;
            for (uint32_t i = 0; i < SAMPLES; ++i)
                if (std::memcmp(r + i * 8, r + i * 8 + 4, 16) != 0) {
                    if (first == NONE) first = i;
                    ++bad;
                }
            filter_exact = bad == 0;
            if (bad) {
                const uint32_t* q = r + first * 8;
                xlog::print(xlog::Level::info,
                            "[texcache] filter self-test: %u / %u samples differ (first: sample %u, device S %u %u %u "
                            "%u, NV2A S %u %u %u %u): off\n",
                            bad, SAMPLES, first, q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7]);
            } else {
                xlog::print(xlog::Level::info, "[texcache] filter self-test: exact (%u samples, %u sub-texel bits)\n",
                            SAMPLES, props.limits.subTexelPrecisionBits);
            }
            vkUnmapMemory(dev, out_mem);
        }
    }
    if (!ok) xlog::print(xlog::Level::info, "[texcache] filter self-test: could not run: off\n");
    if (fence) vkDestroyFence(dev, fence, nullptr);
    if (cpool) vkDestroyCommandPool(dev, cpool, nullptr);
    if (pool) vkDestroyDescriptorPool(dev, pool, nullptr);
    if (pipe) vkDestroyPipeline(dev, pipe, nullptr);
    if (pl) vkDestroyPipelineLayout(dev, pl, nullptr);
    if (dsl) vkDestroyDescriptorSetLayout(dev, dsl, nullptr);
    for (VkSampler s : smp)
        if (s) vkDestroySampler(dev, s, nullptr);
    if (view) vkDestroyImageView(dev, view, nullptr);
    if (img) vkDestroyImage(dev, img, nullptr);
    if (img_mem) vkFreeMemory(dev, img_mem, nullptr);
    if (src) vkDestroyBuffer(dev, src, nullptr);
    if (src_mem) vkFreeMemory(dev, src_mem, nullptr);
    if (out) vkDestroyBuffer(dev, out, nullptr);
    if (out_mem) vkFreeMemory(dev, out_mem, nullptr);
}

void Nv2aTexCache::texbuf_selftest(VkDevice dev, VkPhysicalDevice phys, VkQueue queue, uint32_t family) {
    texbuf = false;
    const char* env = getenv("XERMU_TEXCACHE_TEXBUF");
    if (env && env[0] == '0') {
        xlog::print(xlog::Level::info, "[texcache] texel buffer: off (XERMU_TEXCACHE_TEXBUF=0)\n");
        return;
    }
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_R8G8B8A8_UNORM, &fp);
    if (!(fp.bufferFeatures & VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT) || !arena_view) {
        xlog::print(xlog::Level::info, "[texcache] texel buffer: R8G8B8A8_UNORM not supported: storage loads\n");
        return;
    }
    const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkBuffer src = VK_NULL_HANDLE, result = VK_NULL_HANDLE;
    VkDeviceMemory src_mem = VK_NULL_HANDLE, result_mem = VK_NULL_HANDLE;
    VkBufferView view = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkCommandPool cpool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool ok = make_buffer_usage(dev, phys, 1024, VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT, host, src, src_mem) &&
              make_buffer_usage(dev, phys, 1024, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, host, result, result_mem);
    if (ok) {   // texel v = (v, v ^ 0x55, v ^ 0xAA, 255 - v)
        void* p = nullptr;
        ok = vkMapMemory(dev, src_mem, 0, VK_WHOLE_SIZE, 0, &p) == VK_SUCCESS;
        if (ok) {
            uint8_t* b = static_cast<uint8_t*>(p);
            for (uint32_t v = 0; v < 256; ++v) {
                b[v * 4] = uint8_t(v);
                b[v * 4 + 1] = uint8_t(v ^ 0x55);
                b[v * 4 + 2] = uint8_t(v ^ 0xAA);
                b[v * 4 + 3] = uint8_t(255 - v);
            }
            vkUnmapMemory(dev, src_mem);
        }
    }
    if (ok) {
        VkBufferViewCreateInfo vi = {};
        vi.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO;
        vi.buffer = src;
        vi.format = VK_FORMAT_R8G8B8A8_UNORM;
        vi.range = 1024;
        ok = vkCreateBufferView(dev, &vi, nullptr, &view) == VK_SUCCESS;
    }
    if (ok) {
        VkDescriptorSetLayoutBinding b[2] = {};
        b[0] = { 10, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
        b[1] = { 11, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
        VkDescriptorSetLayoutCreateInfo dci = {};
        dci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dci.bindingCount = 2;
        dci.pBindings = b;
        ok = vkCreateDescriptorSetLayout(dev, &dci, nullptr, &dsl) == VK_SUCCESS;
        VkPipelineLayoutCreateInfo pli = {};
        pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &dsl;
        ok = ok && vkCreatePipelineLayout(dev, &pli, nullptr, &pl) == VK_SUCCESS;
        VkShaderModuleCreateInfo mi = {};
        mi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        mi.codeSize = spv_texbufselftest_comp_size * sizeof(uint32_t);
        mi.pCode = spv_texbufselftest_comp;
        VkShaderModule m = VK_NULL_HANDLE;
        ok = ok && vkCreateShaderModule(dev, &mi, nullptr, &m) == VK_SUCCESS;
        if (ok) {
            VkComputePipelineCreateInfo ci = {};
            ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            ci.stage.module = m;
            ci.stage.pName = "main";
            ci.layout = pl;
            ok = vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, nullptr, &pipe) == VK_SUCCESS;
            vkDestroyShaderModule(dev, m, nullptr);
        }
    }
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (ok) {
        VkDescriptorPoolSize sizes[2] = { { VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1 },
                                          { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 } };
        VkDescriptorPoolCreateInfo pci = {};
        pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        pci.maxSets = 1;
        pci.poolSizeCount = 2;
        pci.pPoolSizes = sizes;
        ok = vkCreateDescriptorPool(dev, &pci, nullptr, &pool) == VK_SUCCESS;
        VkDescriptorSetAllocateInfo ai = {};
        ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        ai.descriptorPool = pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &dsl;
        ok = ok && vkAllocateDescriptorSets(dev, &ai, &set) == VK_SUCCESS;
    }
    if (ok) {
        VkDescriptorBufferInfo bi = { result, 0, VK_WHOLE_SIZE };
        VkWriteDescriptorSet w[2] = {};
        for (uint32_t i = 0; i < 2; ++i) {
            w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[i].dstSet = set;
            w[i].descriptorCount = 1;
            w[i].dstBinding = 10 + i;
        }
        w[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
        w[0].pTexelBufferView = &view;
        w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w[1].pBufferInfo = &bi;
        vkUpdateDescriptorSets(dev, 2, w, 0, nullptr);
        VkCommandPoolCreateInfo cpi = {};
        cpi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpi.queueFamilyIndex = family;
        ok = vkCreateCommandPool(dev, &cpi, nullptr, &cpool) == VK_SUCCESS;
        VkFenceCreateInfo fci = {};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        ok = ok && vkCreateFence(dev, &fci, nullptr, &fence) == VK_SUCCESS;
    }
    if (ok) {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkCommandBufferAllocateInfo cai = {};
        cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cai.commandPool = cpool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        ok = vkAllocateCommandBuffers(dev, &cai, &cmd) == VK_SUCCESS;
        if (ok) {
            VkCommandBufferBeginInfo bgi = {};
            bgi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            bgi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(cmd, &bgi);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &set, 0, nullptr);
            vkCmdDispatch(cmd, 256 / 64, 1, 1);
            VkMemoryBarrier mb = {};
            mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
            mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0,
                                 nullptr, 0, nullptr);
            vkEndCommandBuffer(cmd);
            VkSubmitInfo si = {};
            si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si.commandBufferCount = 1;
            si.pCommandBuffers = &cmd;
            ok = vkQueueSubmit(queue, 1, &si, fence) == VK_SUCCESS &&
                 vkWaitForFences(dev, 1, &fence, VK_TRUE, 10'000'000'000ull) == VK_SUCCESS;
        }
    }
    if (ok) {
        void* p = nullptr;
        ok = vkMapMemory(dev, result_mem, 0, VK_WHOLE_SIZE, 0, &p) == VK_SUCCESS;
        if (ok) {
            uint32_t r[256];
            std::memcpy(r, p, sizeof(r));
            vkUnmapMemory(dev, result_mem);
            uint32_t bad = 0, first = NONE;
            for (uint32_t v = 0; v < 256; ++v)
                if (r[v]) { if (first == NONE) first = v; ++bad; }
            texbuf = bad == 0;
            if (bad)
                xlog::print(xlog::Level::info,
                            "[texcache] texel buffer self-test: %u / 256 texels differ (first %u, channels %x): "
                            "storage loads\n", bad, first, r[first]);
            else
                xlog::print(xlog::Level::info, "[texcache] texel buffer self-test: exact (%u texels in the view)\n",
                            texbuf_elems);
        }
    }
    if (!ok) xlog::print(xlog::Level::info, "[texcache] texel buffer self-test: could not run: storage loads\n");
    if (fence) vkDestroyFence(dev, fence, nullptr);
    if (cpool) vkDestroyCommandPool(dev, cpool, nullptr);
    if (pool) vkDestroyDescriptorPool(dev, pool, nullptr);
    if (pipe) vkDestroyPipeline(dev, pipe, nullptr);
    if (pl) vkDestroyPipelineLayout(dev, pl, nullptr);
    if (dsl) vkDestroyDescriptorSetLayout(dev, dsl, nullptr);
    if (view) vkDestroyBufferView(dev, view, nullptr);
    if (src) vkDestroyBuffer(dev, src, nullptr);
    if (src_mem) vkFreeMemory(dev, src_mem, nullptr);
    if (result) vkDestroyBuffer(dev, result, nullptr);
    if (result_mem) vkFreeMemory(dev, result_mem, nullptr);
}

bool Nv2aTexCache::make_arena_view(VkDevice dev, uint32_t max_elems, VkDeviceSize bytes) {
    // R8G8B8A8_UNORM uniform texel buffers are mandatory (Vulkan's required
    // format support), maxTexelBufferElements at least 65536.
    texbuf_elems = uint32_t(std::min<VkDeviceSize>(bytes / 4, max_elems));
    VkBufferViewCreateInfo vi = {};
    vi.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO;
    vi.buffer = arena_buf;
    vi.format = VK_FORMAT_R8G8B8A8_UNORM;
    vi.offset = 0;
    vi.range = VkDeviceSize(texbuf_elems) * 4;
    if (vkCreateBufferView(dev, &vi, nullptr, &arena_view) != VK_SUCCESS) {
        arena_view = VK_NULL_HANDLE;
        texbuf_elems = 0;
        return false;
    }
    return true;
}

bool Nv2aTexCache::create(VkDevice dev, VkPhysicalDevice phys, uint32_t slot_count) {
    dev_ = dev;
    phys_ = phys;
    const char* e = getenv("XERMU_TEXCACHE");
    // On by default (XERMU_TEXCACHE=0 turns it off). Its host images are
    // gated by the device's filter self-test (texcache.host_images). Halo on an
    // Intel Xe was slower with the cache once; re-check that title if it matters.
    const bool want = !(e && e[0] == '0');
    const char* st = getenv("XERMU_TEXCACHE_STATS");
    log_stats = st && st[0] == '1';
    const char* wt = getenv("XERMU_TEXCACHE_WATCH");
    use_watch = !(wt && wt[0] == '0');
    if (const char* rg = getenv("XERMU_TEXCACHE_RGBA")) rgba_spare = rg[0] != '0';
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(phys, &props);
    uint64_t mb = 256;
    if (const char* m = getenv("XERMU_TEXCACHE_MB")) mb = std::max<uint64_t>(strtoull(m, nullptr, 0), 1);
    uint64_t bytes = std::min<uint64_t>(mb << 20, props.limits.maxStorageBufferRange);
    if (!want) bytes = 64;
    bytes &= ~uint64_t(63);
    // One table per state slot (see set_slot()), at storage buffer offsets.
    slots = want ? std::clamp(slot_count, 1u, MAX_SLOTS) : 1u;
    {
        const VkDeviceSize align = std::max<VkDeviceSize>(props.limits.minStorageBufferOffsetAlignment, 256);
        table_stride = slots > 1 ? uint32_t(((VkDeviceSize(TABLE_DWORDS) * 4 + align - 1) / align * align) / 4) : 0;
    }
    const VkDeviceSize table_bytes = want ? (slots > 1 ? VkDeviceSize(table_stride) * 4 * slots
                                                       : VkDeviceSize(TABLE_DWORDS) * 4)
                                          : 64;
    if (!make_buffer(dev, phys, table_bytes,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, table_buf, table_mem))
        return false;
    void* p = nullptr;
    if (vkMapMemory(dev, table_mem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS) return false;
    table = table_base = static_cast<uint32_t*>(p);
    cur_slot = 0;
    std::memset(table, 0, size_t(table_bytes));
    if (slots > 1) rec_shadow.assign(size_t(MAX_RECORDS) * REC_DWORDS, 0);
    for (uint32_t i = 0; i < MAX_SLOTS; ++i) rec_stale[i].assign(i < slots ? MAX_RECORDS / 64 : 0, 0);
    const VkBufferUsageFlags arena_usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |
                                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (!make_buffer_usage(dev, phys, bytes, arena_usage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, arena_buf, arena_mem)) {
        if (!want || !make_buffer_usage(dev, phys, bytes = 64, arena_usage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, arena_buf,
                                        arena_mem))
            return false;
        if (!make_arena_view(dev, props.limits.maxTexelBufferElements, bytes)) return false;
        xlog::print(xlog::Level::info, "[texcache] no arena memory: off\n");
        enabled = false;
        return true;
    }
    if (!make_arena_view(dev, props.limits.maxTexelBufferElements, bytes)) return false;
    arena_dwords = uint32_t(bytes / 4);
    enabled = want;
    reset();
    xlog::print(xlog::Level::info, "[texcache] %s (arena %u MB)\n", enabled ? "on" : "off (XERMU_TEXCACHE=1 turns it on)",
                uint32_t(bytes >> 20));
    return true;
}

void Nv2aTexCache::destroy(VkDevice dev) {
    free_images();
    img_blocks.destroy();
    for (VkSampler& sm : samplers)
        if (sm) { vkDestroySampler(dev, sm, nullptr); sm = VK_NULL_HANDLE; }
    if (dummy_view) vkDestroyImageView(dev, dummy_view, nullptr);
    if (dummy_image) vkDestroyImage(dev, dummy_image, nullptr);
    if (dummy_mem) vkFreeMemory(dev, dummy_mem, nullptr);
    if (dummy_vol_view) vkDestroyImageView(dev, dummy_vol_view, nullptr);
    if (dummy_vol_image) vkDestroyImage(dev, dummy_vol_image, nullptr);
    if (dummy_vol_mem) vkFreeMemory(dev, dummy_vol_mem, nullptr);
    dummy_view = dummy_vol_view = VK_NULL_HANDLE;
    dummy_image = dummy_vol_image = VK_NULL_HANDLE;
    dummy_mem = dummy_vol_mem = VK_NULL_HANDLE;
    host_vol = false;
    img_sets.clear();
    host_images = host_capable = false;
    if (table_mem) vkUnmapMemory(dev, table_mem);
    table = table_base = nullptr;
    slots = 1;
    cur_slot = 0;
    table_stride = 0;
    if (arena_view) vkDestroyBufferView(dev, arena_view, nullptr);
    arena_view = VK_NULL_HANDLE;
    texbuf = false;
    texbuf_elems = 0;
    if (table_buf) vkDestroyBuffer(dev, table_buf, nullptr);
    if (table_mem) vkFreeMemory(dev, table_mem, nullptr);
    if (arena_buf) vkDestroyBuffer(dev, arena_buf, nullptr);
    if (arena_mem) vkFreeMemory(dev, arena_mem, nullptr);
    table_buf = arena_buf = VK_NULL_HANDLE;
    table_mem = arena_mem = VK_NULL_HANDLE;
    enabled = false;
}

void Nv2aTexCache::reset() {
    free_images();
    copies.clear();
    std::memset(host_masks, 0, sizeof host_masks);
    std::memset(host_slots, 0xFF, sizeof host_slots);
    entries.assign(MAX_RECORDS, Entry{});
    free_ids.clear();
    for (uint32_t i = MAX_RECORDS; i-- > 0;) free_ids.push_back(i);
    ids_used = 0;
    index.clear();
    free_space.clear();
    // (The copies' reserve at the arena's end, when it is large enough.)
    reserve_at = arena_dwords >= 8 * RESERVE_DWS ? (arena_dwords - RESERVE_DWS) & ~15u : 0;
    reserve_used = 0;
    if (arena_dwords) free_space[0] = (reserve_at ? reserve_at : arena_dwords) & ~15u;
    batch_ranges.clear();
    batch_overflow = false;
    jobs.clear();
    dirty_seen = 0;
    if (table_base) {
        for (uint32_t s = 0; s < slots; ++s) table_base[size_t(s) * table_stride] = 0;
        table = table_base;
        cur_slot = 0;
    } else if (table) {
        table[0] = 0;
    }
    for (uint32_t s = 0; s < slots; ++s) std::fill(rec_stale[s].begin(), rec_stale[s].end(), 0);
}

// The table once per slot, from `slots` == 1 (the renderer arming its state
// slots, idle): a new table buffer holds the current one in every slot, the
// records move to rec_shadow, and the old table goes.  On failure nothing
// changes.  The renderer rewrites the sets' binding 6.
bool Nv2aTexCache::set_slots(uint32_t n) {
    n = std::clamp(n, 1u, MAX_SLOTS);
    if (n <= slots || !table_base || slots != 1 || !enabled) return n <= slots;
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(phys_, &props);
    const VkDeviceSize align = std::max<VkDeviceSize>(props.limits.minStorageBufferOffsetAlignment, 256);
    const uint32_t stride = uint32_t(((VkDeviceSize(TABLE_DWORDS) * 4 + align - 1) / align * align) / 4);
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (!make_buffer(dev_, phys_, VkDeviceSize(stride) * 4 * n,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, buf, mem))
        return false;
    void* p = nullptr;
    if (vkMapMemory(dev_, mem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS || !p) {
        if (buf) vkDestroyBuffer(dev_, buf, nullptr);
        if (mem) vkFreeMemory(dev_, mem, nullptr);
        return false;
    }
    uint32_t* nt = static_cast<uint32_t*>(p);
    std::memset(nt, 0, size_t(stride) * 4 * n);
    for (uint32_t s = 0; s < n; ++s) std::memcpy(nt + size_t(s) * stride, table_base, size_t(TABLE_DWORDS) * 4);
    rec_shadow.assign(table_base + REC_DW, table_base + REC_DW + size_t(MAX_RECORDS) * REC_DWORDS);
    for (uint32_t i = 0; i < MAX_SLOTS; ++i) rec_stale[i].assign(i < n ? MAX_RECORDS / 64 : 0, 0);
    vkUnmapMemory(dev_, table_mem);
    vkDestroyBuffer(dev_, table_buf, nullptr);
    vkFreeMemory(dev_, table_mem, nullptr);
    table_buf = buf;
    table_mem = mem;
    table_base = nt;
    table = nt;   // (slot 0, the current one)
    table_stride = stride;
    slots = n;
    cur_slot = 0;
    return true;
}

void Nv2aTexCache::set_slot(uint32_t s) {
    if (slots <= 1 || !table_base) return;
    s %= slots;
    uint32_t* t = table_base + size_t(s) * table_stride;
    std::vector<uint64_t>& st = rec_stale[s];
    for (uint32_t w = 0; w < st.size(); ++w) {
        for (uint64_t bits = st[w]; bits; bits &= bits - 1) {
            const uint32_t id = w * 64 + uint32_t(std::countr_zero(bits));
            std::memcpy(t + REC_DW + id * REC_DWORDS, rec_shadow.data() + size_t(id) * REC_DWORDS, REC_DWORDS * 4);
        }
        st[w] = 0;
    }
    table = t;
    cur_slot = s;
    table[0] = 0;   // (end_batch()'s, deferred while the slot's batch ran)
}

void Nv2aTexCache::rec_commit(uint32_t id) {
    if (slots <= 1) return;
    std::memcpy(table + REC_DW + id * REC_DWORDS, rec_shadow.data() + size_t(id) * REC_DWORDS, REC_DWORDS * 4);
    for (uint32_t s = 0; s < slots; ++s)
        if (s != cur_slot) rec_stale[s][id / 64] |= 1ull << (id % 64);
}

void Nv2aTexCache::begin_render() {
    if (!enabled) return;
    ++epoch;
    dirty_seen = 0;
    if (log_stats && (++stats.renders & 255) == 0) {
        size_t live = index.size();
        uint64_t used = 0;
        for (const Entry& e : entries) if (e.live) used += e.arena_dws;
        xlog::print(xlog::Level::debug,
                    "[texcache] lookups %llu hits %llu decodes %llu (%llu texels) uncached %llu evictions %llu "
                    "hashed %llu MB in %.1f ms (%llu skipped: queued stores), %llu unchanged by page generation; "
                    "%zu entries, arena %llu / %u MB\n",
                    (unsigned long long)stats.lookups, (unsigned long long)stats.hits,
                    (unsigned long long)stats.decodes, (unsigned long long)stats.decoded_texels,
                    (unsigned long long)stats.uncached, (unsigned long long)stats.evictions,
                    (unsigned long long)(stats.hashed_bytes >> 20), stats.hash_ns * 1e-6,
                    (unsigned long long)stats.hash_skips,
                    (unsigned long long)stats.gen_skips, live,
                    (unsigned long long)(used * 4 >> 20), arena_dwords >> 18);
        xlog::print(xlog::Level::debug, "[texcache] RGBA8 in spare room: %llu stored, %llu denied, %llu released for space\n",
                    (unsigned long long)stats.rgba_spare, (unsigned long long)stats.rgba_spare_denied,
                    (unsigned long long)stats.rgba_spare_released);
        if (host_images)
            xlog::print(xlog::Level::debug,
                        "[texcache] host images: %llu made, %llu dropped, %llu fills, %llu stage-draws; %u MB\n",
                        (unsigned long long)stats.images_made, (unsigned long long)stats.images_dropped,
                        (unsigned long long)stats.image_copies, (unsigned long long)stats.host_stages,
                        uint32_t(img_bytes >> 20));
    }
}

uint64_t Nv2aTexCache::gen_sum(const Entry& e) const {
    uint64_t sum = 0;
    for (uint32_t p = e.src_lo >> 12; p <= (e.src_hi - 1) >> 12; ++p) sum += ram_watch.gen(ram_watch.user, p << 12);
    if (e.pal_hi)
        for (uint32_t p = e.pal_lo >> 12; p <= (e.pal_hi - 1) >> 12; ++p) sum += ram_watch.gen(ram_watch.user, p << 12);
    return sum;
}

void Nv2aTexCache::invalidate_range(uint32_t lo, uint32_t hi) {
    for (uint32_t i = 0; i < ids_used; ++i) {
        Entry& e = entries[i];
        if (!e.live) continue;
        if ((lo < e.src_hi && e.src_lo < hi) || (lo < e.pal_hi && e.pal_lo < hi)) {
            e.needs_decode = true;
            e.by_write = true;
            e.hash_valid = false;
        }
    }
}

void Nv2aTexCache::invalidate_all() {
    for (uint32_t i = 0; i < ids_used; ++i) {
        Entry& e = entries[i];
        e.needs_decode = true;
        e.hash_valid = false;
    }
}

void Nv2aTexCache::consume_dirty(const uint32_t* dirty, uint32_t count, uint32_t max, bool reset_list) {
    if (!enabled) return;
    if (count > max) {
        invalidate_all();
        batch_overflow = true;
    } else {
        // mark_dirty() drops a range equal to the list's last one.  A list
        // kept across parses (GPU parser, mirror copy mode) can so hide a
        // repeated write of the last range already seen (a surface stored
        // again, its texture decoded in between): that range is taken again.
        const uint32_t from = !reset_list && dirty_seen > 0 && dirty_seen <= count ? dirty_seen - 1 : dirty_seen;
        for (uint32_t i = from; i < count; ++i) {
            const uint32_t lo = dirty[i * 2], size = dirty[i * 2 + 1];
            const uint32_t hi = size > ~lo ? ~0u : lo + size;
            invalidate_range(lo, hi);
            batch_ranges.push_back(lo);
            batch_ranges.push_back(hi);
        }
    }
    dirty_seen = reset_list ? 0 : std::min(count, max);
}

bool Nv2aTexCache::alloc(uint32_t dws, uint32_t& at) {
    dws = (dws + 15) & ~15u;
    for (auto it = free_space.begin(); it != free_space.end(); ++it) {
        if (it->second < dws) continue;
        at = it->first;
        const uint32_t rest = it->second - dws;
        free_space.erase(it);
        if (rest) free_space[at + dws] = rest;
        return true;
    }
    return false;
}

void Nv2aTexCache::release(uint32_t id) {
    Entry& e = entries[id];
    if (e.img != NONE) drop_image(id);
    index.erase(e.key);
    if (e.in_reserve) { e = Entry{}; free_ids.push_back(id); return; }
    uint32_t at = e.arena_dw, n = (e.arena_dws + 15) & ~15u;
    auto next = free_space.lower_bound(at);
    if (next != free_space.end() && next->first == at + n) { n += next->second; next = free_space.erase(next); }
    if (next != free_space.begin()) {
        auto prev = std::prev(next);
        if (prev->first + prev->second == at) { at = prev->first; n += prev->second; free_space.erase(prev); }
    }
    free_space[at] = n;
    e = Entry{};
    free_ids.push_back(id);
}

bool Nv2aTexCache::cow_sizes(uint32_t fmt, uint32_t off, uint32_t control1, uint32_t palette, uint32_t rect,
                             uint32_t ram_bytes, uint32_t& src, uint32_t& dws) const {
    const uint32_t cf = (fmt >> 8) & 0xFF;
    const bool lin = fmt_linear(cf);
    const NvTex t = g_layout.nv_tex_setup(fmt, off, lin ? control1 & 0xFFFF0000u : 0, cf == 0x0B ? palette & ~63u : 0,
                                          lin ? rect : 0);
    if (!ram_bytes || uint64_t(t.sx) * t.sy * t.sz > (1u << 24)) return false;
    const uint64_t bytes = source_bytes(t), lo = off & (ram_bytes - 1);
    uint64_t texels = 0;
    for (uint32_t l = 0; l < t.levels && l < 16; ++l) {
        const glsl::uvec4 s = g_layout.nv_level_size(t, l);
        texels += uint64_t(s.x) * s.y * s.z;
    }
    texels *= t.cube ? 6 : 1;
    const uint64_t words = std::max(texels, (texels * t.bpp + 3) / 4);
    if (words > arena_dwords / 2 || lo + bytes > ram_bytes ||
        (cf == 0x0B && uint64_t(palette & ~63u & (ram_bytes - 1)) + 1024 > ram_bytes))
        return false;
    // (As snapshot() takes them: whole dwords, and the palette.)
    src = uint32_t(bytes + 8 + (cf == 0x0B ? 1024 : 0));
    dws = uint32_t(words + 16);
    return true;
}

uint32_t Nv2aTexCache::lookup(const Key& k, uint32_t ram_bytes, bool reserve) {
    ++stats.lookups;
    if (auto it = index.find(k); it != index.end()) { ++stats.hits; return it->second; }
    const NvTex t = g_layout.nv_tex_setup(k.format, k.offset, k.pitch << 16, k.palette, k.rect);
    // (Sizes the 32-bit shader layout math cannot hold: direct path.)
    if (uint64_t(t.sx) * t.sy * t.sz > (1u << 24)) { ++stats.uncached; return NONE; }
    // Source bytes and stored texels.
    const uint64_t src = source_bytes(t);
    uint64_t chain_texels = 0;
    uint32_t level_off[16] = {};
    for (uint32_t l = 0; l < t.levels && l < 16; ++l) {
        const glsl::uvec4 s = g_layout.nv_level_size(t, l);
        level_off[l] = uint32_t(chain_texels);
        chain_texels += uint64_t(s.x) * s.y * s.z;
    }
    const uint32_t faces = t.cube ? 6 : 1;
    // Kinds: 1 = RGBA8 (DXT and YUV: decoded, every channel n / 255), 3 =
    // the raw texel words at their own size (texel() decodes them as from RAM).
    const bool yuv = t.cf == 0x24 || t.cf == 0x25;
    // A host image candidate (see the header): RGBA8 in the arena too, the
    // bytes the image is copied from.
    const bool wide16 = t.cf == 0x32 || t.cf == 0x33 || t.cf == 0x35 || t.cf == 0x36;
    auto pow2 = [](uint32_t v) { return v != 0 && (v & (v - 1)) == 0; };
    // (A 3D texture: a 3D image, power-of-two sizes up to 512, host_vol.)
    const bool vol = t.dims == 3 && !t.lin && host_vol && pow2(t.sz) && t.sz <= 512;
    uint32_t full_chain = 1;
    while ((std::max({ t.sx, t.sy, vol ? t.sz : 1u }) >> full_chain) != 0) ++full_chain;
    const bool host_ok = host_images && (t.dims == 2 || vol) && !t.border && g_layout.nv_fmt_depth(t.cf) == 0 &&
                         !wide16 && (t.lin || (pow2(t.sx) && pow2(t.sy))) && t.sx <= 4096 && t.sy <= 4096 &&
                         t.levels <= full_chain && t.levels <= 16;
    const uint32_t kind = t.dxt || yuv || host_ok ? 1 : 3;
    const uint64_t total = chain_texels * faces;
    const uint64_t dws = kind == 1 ? total : (total * t.bpp + 3) / 4;
    const uint32_t lo = k.offset & (ram_bytes - 1);
    if (dws > arena_dwords / 2 || lo + src > ram_bytes || (t.cf == 0x0B && (k.palette & ~63u) + 1024 > ram_bytes)) {
        ++stats.uncached;
        return NONE;
    }
    // Evict least recently used entries not used by this batch until a
    // record and the arena space are free.
    // (For space: the entries that are RGBA8 only because there was room
    // go first, so they cost no other entry its place.)
    auto evict_one = [&](bool for_space) {
        uint32_t victim = NONE;
        uint64_t oldest = batch_serial;
        bool spare = false;
        for (uint32_t i = 0; i < MAX_RECORDS; ++i) {
            const Entry& c = entries[i];
            if (!c.live || c.last_use >= batch_serial) continue;
            const bool sp = for_space && c.rgba_spare;
            if (sp == spare ? c.last_use < oldest : sp) { oldest = c.last_use; victim = i; spare = sp; }
        }
        if (victim == NONE) return false;
        if (spare) ++stats.rgba_spare_released;
        release(victim);
        ++stats.evictions;
        return true;
    };
    while (free_ids.empty())
        if (!evict_one(false)) { ++stats.uncached; return NONE; }
    uint32_t at = 0;
    // A raw-word colour texture as RGBA8, when the free space holds it and
    // leaves a quarter of the arena (the depth formats' texels are no bytes).
    bool spare = false;
    if (rgba_spare && kind == 3 && g_layout.nv_fmt_depth(t.cf) == 0) {
        uint64_t free_dws = 0;
        for (const auto& f : free_space) free_dws += f.second;
        const uint64_t need = (total + 15) & ~uint64_t(15);
        spare = total <= arena_dwords / 2 && free_dws >= need + arena_dwords / 4 && alloc(uint32_t(total), at);
        ++(spare ? stats.rgba_spare : stats.rgba_spare_denied);
    }
    const uint32_t kind_stored = spare ? 1 : kind;
    const uint64_t dws_stored = spare ? total : dws;
    // (A texture that reads copied pages: for this batch from the copies'
    // reserve when the arena has no room, cow_sizes() bounds it.)
    bool in_reserve = false;
    while (!spare && !alloc(uint32_t(dws), at))
        if (!evict_one(true)) {
            const uint32_t n = uint32_t((dws + 15) & ~uint64_t(15));
            if (!reserve || !reserve_at || reserve_used + n > RESERVE_DWS) { ++stats.uncached; return NONE; }
            at = reserve_at + reserve_used;
            reserve_used += n;
            in_reserve = true;
            ++stats.cow_reserved;
            break;
        }
    const uint32_t id = free_ids.back();
    free_ids.pop_back();
    ids_used = std::max(ids_used, id + 1);
    Entry& e = entries[id];
    e = Entry{};
    e.key = k;
    e.live = true;
    // RGBA8 inside the texel buffer view: kind 4 (the same bytes, read
    // through the texture unit).
    e.kind = kind_stored == 1 && texbuf && uint64_t(at) + dws_stored <= texbuf_elems ? 4 : kind_stored;
    e.arena_dw = at;
    e.arena_dws = uint32_t(dws_stored);
    e.host_ok = host_ok && !in_reserve;
    e.in_reserve = in_reserve;
    e.rgba_spare = spare;
    e.sx = t.sx;
    e.sy = t.sy;
    e.sz = t.dims == 3 ? std::max(t.sz, 1u) : 1u;
    e.levels = t.levels;
    e.faces = faces;
    e.total = uint32_t(total);
    e.src_lo = lo;
    e.src_hi = uint32_t(lo + src);
    if (t.cf == 0x0B) { e.pal_lo = k.palette & ~63u & (ram_bytes - 1); e.pal_hi = e.pal_lo + 1024; }
    index[k] = id;
    uint32_t* r = rec(id);
    r[0] = at;
    r[1] = e.kind;
    r[2] = uint32_t(chain_texels);
    r[3] = std::min(t.levels, 16u);
    for (uint32_t l = 0; l < 16; ++l) r[4 + l] = l < t.levels ? level_off[l] : uint32_t(chain_texels);
    r[REC_IMAGE] = NONE;
    rec_commit(id);
    return id;
}

bool Nv2aTexCache::texture_source(uint32_t fmt, uint32_t off, uint32_t control1, uint32_t palette, uint32_t rect,
                                  uint32_t ram_bytes, uint32_t& lo, uint32_t& size, uint32_t& pal_lo) {
    if (!ram_bytes) return false;
    const uint32_t cf = (fmt >> 8) & 0xFF;
    const bool lin = fmt_linear(cf);
    const uint32_t pal = cf == 0x0B ? palette & ~63u : 0;
    const NvTex tx = g_layout.nv_tex_setup(fmt, off, lin ? control1 & 0xFFFF0000u : 0, pal, lin ? rect : 0);
    const uint64_t src = source_bytes(tx);
    lo = off & (ram_bytes - 1);
    size = uint32_t(std::min<uint64_t>(src, ram_bytes - lo));
    pal_lo = cf == 0x0B ? pal & (ram_bytes - 1) : ~0u;
    return true;
}

void Nv2aTexCache::watch_sources(const uint32_t* state, uint32_t draws, uint32_t ram_bytes,
                                 uint32_t color_pa, uint32_t color_bytes,
                                 uint32_t zeta_pa, uint32_t zeta_bytes, bool watch, const uint32_t* arena_masks) {
    if (!ram_watch.watch_gpu) watch = false;
    if (!watch && !hooks.gpu_read) return;
    auto emit = [&](uint32_t pa, uint32_t size, uint32_t kind) {
        if (watch) ram_watch.watch_gpu(ram_watch.user, pa, size);
        if (watch && ram_watch.gpu_kind) ram_watch.gpu_kind(ram_watch.user, pa, size, kind);
        if (hooks.gpu_read) hooks.gpu_read(hooks.user, pa, size);
    };
    // (An attribute from the vertex arena: only its parse reads the RAM.)
    auto emit_vtx = [&](uint32_t pa, uint32_t size) {
        if (watch) (ram_watch.watch_vtx ? ram_watch.watch_vtx : ram_watch.watch_gpu)(ram_watch.user, pa, size);
    };
    draws = std::min(draws, MAX_DRAWS);
    // The batch's surfaces: a CPU store into one of them, after the batch
    // was queued but before it runs, would be overwritten by its store-back
    // of the stale render target (or missed by its load).
    if (color_bytes) emit(color_pa, color_bytes, 1);
    if (zeta_bytes) emit(zeta_pa, zeta_bytes, 1);
    uint32_t last_off[4] = {}, last_fmt[4] = {}, last_rect[4] = {};
    bool last_valid[4] = {};
    // The arrays' RAM ranges: one span per attribute, extended across the
    // batch's draws (a repeated array is watched once).
    uint64_t attr_lo[16] = {}, attr_hi[16] = {};
    bool attr_valid[16] = {};
    uint64_t arena_lo[16] = {}, arena_hi[16] = {};
    bool arena_valid[16] = {};
    for (uint32_t d = 0; d < draws; ++d) {
        const uint32_t* ds = state + DRAW_STATE_DW + d * DRAW_STATE_DWORDS;
        const uint32_t* ext = state + DRAW_EXT_DW + d * DRAW_EXT_DWORDS;
        for (uint32_t t = 0; t < NV097_TEXTURE_STAGES; ++t) {
            if (!NV_TEST(ds[DS_TEX_CONTROL0 + t], NV097_SET_TEXTURE_CONTROL0_ENABLE) || !nv2a_tex_samples(ds, ext, t)) continue;
            const uint32_t off = ds[DS_TEX_OFFSET + t], fmt = ds[DS_TEX_FORMAT + t], rect = ds[DS_TEX_IMAGE_RECT + t];
            if (last_valid[t] && off == last_off[t] && fmt == last_fmt[t] && rect == last_rect[t]) continue;
            last_valid[t] = true; last_off[t] = off; last_fmt[t] = fmt; last_rect[t] = rect;
            uint32_t lo, size, pal_lo;
            if (texture_source(fmt, off, ext[EXT_TEX_CONTROL1 + t], ext[EXT_TEX_PALETTE + t], rect, ram_bytes, lo, size, pal_lo)) {
                // (Read from the arena only: as an arena attribute.)
                const bool parsed = enabled && ((parse_masks[d] >> t) & 1u);
                if (size) parsed ? emit_vtx(lo, size) : emit(lo, size, 2);
                if (pal_lo != ~0u) parsed ? emit_vtx(pal_lo, 1024) : emit(pal_lo, 1024, 2);
            }
        }
        // Vertex arrays: the vertices the draw fetches from guest RAM.  Inline
        // and immediate vertices live in the state buffer; indexed draws keep
        // the index range they were built from (the parser's EXT_INDEX_MIN /
        // MAX).  The range is [lowest, highest] vertex, which over-approximates
        // sparse indices (only splits a batch needlessly).
        const uint32_t kind = ds[DS_DRAW_KIND], first = ds[DS_FIRST], count = ds[DS_STREAM_COUNT];
        uint64_t vlo, vhi;
        if (kind == 0) {
            if (!count) continue;
            vlo = first;
            vhi = uint64_t(first) + count - 1;
        } else if (kind == 1) {
            vlo = ext[EXT_INDEX_MIN];
            vhi = ext[EXT_INDEX_MAX];
            if (vlo > vhi) continue;
        } else {
            continue;
        }
        for (uint32_t i = 0; i < 16; ++i) {
            const uint32_t fmt = ds[DS_ATTR_FORMAT + i];
            const uint32_t comps = (fmt >> 4) & 0xFu;
            if (!comps) continue;
            const uint32_t type = fmt & 0xFu;
            const uint32_t bytes = type == 0u || type == 4u || type == 6u ? 4u
                                 : type == 1u || type == 5u ? comps * 2u : comps * 4u;
            const uint32_t stride = fmt >> 8;
            const uint32_t base = ds[DS_ATTR_OFFSET + i] & 0x0FFFFFFFu;
            const uint64_t lo = uint64_t(base) + vlo * stride;
            uint64_t hi = uint64_t(base) + vhi * stride + bytes;
            if (lo >= ram_bytes) continue;
            hi = std::min<uint64_t>(hi, ram_bytes);
            if (arena_masks && ((arena_masks[d] >> i) & 1u)) {
                if (!watch || (arena_valid[i] && lo >= arena_lo[i] && hi <= arena_hi[i])) continue;
                if (vtx_snap && vtx_snap->covers(lo, hi)) continue;
                arena_lo[i] = arena_valid[i] ? std::min(arena_lo[i], lo) : lo;
                arena_hi[i] = arena_valid[i] ? std::max(arena_hi[i], hi) : hi;
                arena_valid[i] = true;
                emit_vtx(uint32_t(lo), uint32_t(hi - lo));
                continue;
            }
            if (attr_valid[i] && lo >= attr_lo[i] && hi <= attr_hi[i]) continue;
            attr_lo[i] = attr_valid[i] ? std::min(attr_lo[i], lo) : lo;
            attr_hi[i] = attr_valid[i] ? std::max(attr_hi[i], hi) : hi;
            attr_valid[i] = true;
            emit(uint32_t(lo), uint32_t(hi - lo), 4);
        }
    }
}

// A batch still on the GPU stores there: the entry is decoded after it (the
// queue's order), the hash would decide nothing, nor wait for that batch.
// Else: the source's hash, and a decode if it changed.
void Nv2aTexCache::rehash(Entry& e, const uint8_t* ram) {
    if (hooks.ram_written && (hooks.ram_written(hooks.user, e.src_lo, e.src_hi) ||
                              (e.pal_hi && hooks.ram_written(hooks.user, e.pal_lo, e.pal_hi)))) {
        e.needs_decode = true;
        e.hash_valid = false;
        ++stats.hash_skips;
        return;
    }
    auto t0 = std::chrono::steady_clock::now();
    uint64_t h = hash_bytes(ram + e.src_lo, e.src_hi - e.src_lo);
    if (e.pal_hi) h ^= rotl(hash_bytes(ram + e.pal_lo, e.pal_hi - e.pal_lo), 17);
    if (copied(e)) {   // (the bytes the job reads: copied pages over RAM)
        auto read = [&](uint32_t lo, uint32_t hi) {
            cow_buf.assign(ram + lo, ram + hi);
            cow.patch(cow_buf.data(), lo, hi);
            return hash_bytes(cow_buf.data(), cow_buf.size());
        };
        h = read(e.src_lo, e.src_hi);
        if (e.pal_hi) h ^= rotl(read(e.pal_lo, e.pal_hi), 17);
    }
    stats.hash_ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - t0).count());
    stats.hashed_bytes += (e.src_hi - e.src_lo) + (e.pal_hi - e.pal_lo);
    if (!e.hash_valid || h != e.hash) e.needs_decode = true;
    e.hash = h;
    e.hash_valid = true;
}

void Nv2aTexCache::prepare_batch(const uint32_t* state, uint32_t draws, const uint8_t* ram, uint32_t ram_bytes) {
    if (!enabled) return;
    drop_reserved();
    ++batch_serial;
    jobs.clear();
    job_sets.clear();
    copies.clear();
    jobs_recorded = false;
    draws = std::min(draws, MAX_DRAWS);
    std::memset(host_masks, 0, sizeof host_masks);
    std::memset(parse_masks, 0, sizeof parse_masks);
    std::memset(host_slots, 0xFF, sizeof host_slots);
    const uint32_t snap_used0 = snap.used;
    Key last[4] = {};
    uint32_t last_id[4] = { NONE, NONE, NONE, NONE }, last_host[4] = { NONE, NONE, NONE, NONE };
    bool last_valid[4] = {};
    for (uint32_t d = 0; d < draws; ++d) {
        const uint32_t* ds = state + DRAW_STATE_DW + d * DRAW_STATE_DWORDS;
        const uint32_t* ext = state + DRAW_EXT_DW + d * DRAW_EXT_DWORDS;
        uint32_t mask = 0;
        for (uint32_t t = 0; t < NV097_TEXTURE_STAGES; ++t) {
            uint32_t slot = NONE, host = NONE;
            // (A stage that samples nothing, as mode NONE with a texture
            // left enabled, needs none: no decode, no image, no watch.)
            if (NV_TEST(ds[DS_TEX_CONTROL0 + t], NV097_SET_TEXTURE_CONTROL0_ENABLE) && nv2a_tex_samples(ds, ext, t)) {
                const uint32_t fmt = ds[DS_TEX_FORMAT + t];
                const uint32_t cf = (fmt >> 8) & 0xFF;
                const bool lin = fmt_linear(cf);
                Key k{ ds[DS_TEX_OFFSET + t], fmt, lin ? ds[DS_TEX_IMAGE_RECT + t] : 0,
                       lin ? ext[EXT_TEX_CONTROL1 + t] >> 16 : 0, cf == 0x0B ? ext[EXT_TEX_PALETTE + t] & ~63u : 0 };
                uint32_t id;
                if (last_valid[t] && k == last[t]) {
                    id = last_id[t];
                    host = last_host[t];
                } else {
                    id = lookup(k, ram_bytes);
                    // (Not cached: the GPU reads RAM.  Unless it reads copied
                    // pages: then from the copies' reserve, which holds it.)
                    if (id == NONE && cow.ok.load(std::memory_order_relaxed)) {
                        Entry src{};
                        uint32_t size = 0, pal_lo = 0;
                        if (texture_source(fmt, k.offset, ext[EXT_TEX_CONTROL1 + t], ext[EXT_TEX_PALETTE + t],
                                           ds[DS_TEX_IMAGE_RECT + t], ram_bytes, src.src_lo, size, pal_lo)) {
                            src.src_hi = src.src_lo + size;
                            if (pal_lo != ~0u) { src.pal_lo = pal_lo; src.pal_hi = pal_lo + 1024; }
                            if (size && guard_ram(src)) id = lookup(k, ram_bytes, true);
                        }
                    }
                    if (id != NONE) {
                        Entry& e = entries[id];
                        // (Its content matches RAM as of that sum: hashed then, or decoded after
                        // it, which reads after every parsed store, queued ones included.  A
                        // parsed store since then set needs_decode: invalidate_range().)
                        if (e.epoch != epoch && e.gen_valid && watching() && gen_sum(e) == e.gen_sum) {
                            // First use in this render, no store to its pages since the last.
                            e.epoch = epoch;
                            ++stats.gen_skips;
                        }
                        if (e.epoch != epoch) {
                            // First use in this render: CPU writes since the last one?  (Watched
                            // first: a later store bumps a generation.)
                            e.gen_valid = watching();
                            if (e.gen_valid) {
                                ram_watch.watch(ram_watch.user, e.src_lo, e.src_hi - e.src_lo);
                                if (e.pal_hi) ram_watch.watch(ram_watch.user, e.pal_lo, e.pal_hi - e.pal_lo);
                                e.gen_sum = gen_sum(e);
                            }
                            e.epoch = epoch;
                            rehash(e, ram);
                        }
                        // Copied pages (Nv2aPageCopies): what this job reads is the copies' bytes,
                        // decoded from a snapshot; validated anew at the next render.
                        bool cp = copied(e);
                        if (cp) e.gen_valid = false;
                        // A linear texture a parsed RAM write changed since its last use (a
                        // render target): this batch reads it from RAM (the direct path, the
                        // same texel() decode), no decode pass, or, where a resident target
                        // holds it exactly, the host image stages sample that target.
                        // Unchanged until its next use, it is decoded then.
                        bool direct = lin && e.needs_decode && e.by_write && e.job_batch != batch_serial;
                        if (direct && !cp && guard_ram(e)) cp = true;
                        if (cp) direct = false;
                        if (direct && surf.image) host = surf.image(surf.user, fmt, k.offset, k.pitch, k.rect);
                        if (direct) {
                            e.by_write = false;
                            ++(host != NONE ? stats.pool_stages : stats.direct_written);
                        } else if (e.needs_decode && e.job_batch != batch_serial) {
                            // (So too a render target to decode, for a host image stage:
                            // linear, or swizzled on a swizzled surface, surf.image.)
                            if (!cp && surf.image && nv2a_tex_host_class(ds, ext, t))
                                host = surf.image(surf.user, fmt, k.offset, k.pitch, k.rect);
                            // (Decode jobs: the copies' reserve kept for entries that read them.)
                            const size_t room = MAX_JOBS - (cow.ok.load(std::memory_order_relaxed) ? RESERVE_JOBS : 0);
                            if (host == NONE && !cp && jobs.size() >= room && guard_ram(e)) cp = true;
                            if (host != NONE) {
                                ++stats.pool_decodes;
                            } else if (jobs.size() < (cp ? size_t(MAX_JOBS) : room)) {
                                uint32_t* j = table + JOB_DW + uint32_t(jobs.size()) * JOB_DWORDS;
                                j[0] = fmt; j[1] = k.offset; j[2] = ext[EXT_TEX_CONTROL1 + t];
                                j[3] = ext[EXT_TEX_PALETTE + t]; j[4] = ds[DS_TEX_IMAGE_RECT + t];
                                j[5] = REC_DW + id * REC_DWORDS; j[6] = e.total;
                                // (A resident target's decode keeps the RAM job's page watches.)
                                // (No snapshot: unless the entry reads copied pages after all.)
                                bool snapped = snapshot(j, e, ram, ram_bytes, cp);
                                if (!snapped && !cp && guard_ram(e)) snapped = snapshot(j, e, ram, ram_bytes, cp = true);
                                if (!snapped) e.ram_job_batch = batch_serial;
                                if (cp) ++stats.cow_entries;
                                j[12] = NONE;
                                job_sets.push_back(e.ram_job_batch == batch_serial && surf.source
                                                   ? surf.source(surf.user, e.src_lo, e.src_hi, j) : VK_NULL_HANDLE);
                                jobs.push_back(id);
                                e.needs_decode = false;
                                e.job_batch = batch_serial;
                                ++stats.decodes;
                                stats.decoded_texels += e.total;
                                if (e.by_write) { ++stats.decodes_written; stats.texels_written += e.total; }
                                if (lin) { ++stats.decodes_linear; stats.texels_linear += e.total; }
                                e.by_write = false;
                            }
                        }
                        if (direct || e.needs_decode) {
                            id = NONE;   // (else no job room: direct this batch)
                        } else {
                            e.last_use = batch_serial;
                            // Its host image: made at its first use, filled after each decode.
                            if (e.host_ok && e.img == NONE && make_image(id)) e.copy_batch = 0;
                            if (e.img != NONE && e.copy_batch != batch_serial &&
                                (e.copy_batch == 0 || e.job_batch == batch_serial)) {
                                copies.push_back(id);
                                e.copy_batch = batch_serial;
                                ++stats.image_copies;
                            }
                        }
                    }
                    last[t] = k;
                    last_id[t] = id;
                    last_host[t] = host;
                    last_valid[t] = true;
                }
                if (id != NONE) slot = REC_DW + id * REC_DWORDS;
                // (Read from the arena only: no decode from guest RAM queued
                // in this batch.)
                if (id != NONE && entries[id].ram_job_batch != batch_serial) parse_masks[d] |= uint8_t(1u << t);
                if (id != NONE && entries[id].img != NONE) host = entries[id].img;
                if (host != NONE) {
                    mask |= 1u << t;
                    host_slots[d][t] = uint16_t(host);
                    ++stats.host_stages;
                }
            }
            table[SLOT_DW + d * 4 + t] = slot;
        }
        host_masks[d] = uint8_t(mask);
    }
    stats.snapshot_max_batch_bytes = std::max(stats.snapshot_max_batch_bytes, (snap.used - snap_used0) * 4u);
    table[0] = 1;
}

// Entry e's source left to the GPU (direct path, no snapshot, no decode
// room): watched as GPU-read before the copies are looked at, so that
// either a store after this waits for the parse and the GPU work (the CPU
// thread checks the watch after its copy: Nv2aLagModelT::store_parse), or
// the copy is seen here and the entry takes a snapshot after all (true).
bool Nv2aTexCache::guard_ram(const Entry& e) {
    if (!cow.ok.load(std::memory_order_relaxed)) return false;
    if (ram_watch.watch_gpu) {
        ram_watch.watch_gpu(ram_watch.user, e.src_lo, e.src_hi - e.src_lo);
        if (e.pal_hi) ram_watch.watch_gpu(ram_watch.user, e.pal_lo, e.pal_hi - e.pal_lo);
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    return copied(e);
}

// The entries in the copies' reserve: for their batch only.
void Nv2aTexCache::drop_reserved() {
    if (!reserve_used) return;
    for (uint32_t i = 0; i < ids_used; ++i)
        if (entries[i].live && entries[i].in_reserve) release(i);
    reserve_used = 0;
}

// Job j's source snapshot (Snapshots; dwords 7-11: texture dwords' arena
// index, byte address, byte count; palette's arena index, byte address or
// NONE), or false (count 0: the decode reads guest RAM).  `copied`: the
// entry reads copied pages (Nv2aPageCopies): the reserve's room, and no
// GPU-write check (the CPU thread took the copies only where no GPU work
// may write).  The copies that apply are patched over what RAM gave.
bool Nv2aTexCache::snapshot(uint32_t* j, const Entry& e, const uint8_t* ram, uint32_t ram_bytes, bool copied) {
    j[7] = 0; j[8] = 0; j[9] = 0; j[10] = 0; j[11] = NONE;
    if (!snap.data || !ram) return false;
    const uint32_t lo = e.src_lo & ~3u, n = ((e.src_hi + 3u) & ~3u) - lo;
    const uint32_t need = n / 4 + (e.pal_hi ? 256u : 0u);
    if (uint64_t(lo) + n > ram_bytes || (e.pal_hi && uint64_t(e.pal_lo) + 1024u > ram_bytes) ||
        (!copied && snap.gpu_writes && (snap.gpu_writes(snap.user, lo, lo + n) ||
                                        (e.pal_hi && snap.gpu_writes(snap.user, e.pal_lo, e.pal_hi))))) {
        ++stats.snapshot_hazards;
        return false;
    }
    const uint32_t keep = copied || !cow.ok.load(std::memory_order_relaxed) ? 0u : RESERVE_SNAP_DW;
    if (uint64_t(need) + keep > snap.cap - snap.used) { ++stats.snapshot_full; return false; }
    const auto t0 = std::chrono::steady_clock::now();
    std::memcpy(snap.data + snap.used, ram + lo, n);
    cow.patch(reinterpret_cast<uint8_t*>(snap.data + snap.used), lo, lo + n);
    j[7] = snap.used; j[8] = lo; j[9] = n;
    snap.used += n / 4;
    if (e.pal_hi) {
        std::memcpy(snap.data + snap.used, ram + e.pal_lo, 1024);
        cow.patch(reinterpret_cast<uint8_t*>(snap.data + snap.used), e.pal_lo, e.pal_lo + 1024);
        j[10] = snap.used; j[11] = e.pal_lo;
        snap.used += 256;
    }
    ++stats.snapshots;
    stats.snapshot_bytes += uint64_t(need) * 4;
    stats.snapshot_ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - t0).count());
    return true;
}

// ---- Host images ----

bool Nv2aTexCache::init_host_images(VkDevice dev, VkPhysicalDevice phys, VkQueue queue, uint32_t family,
                                    uint32_t max_images) {
    dev_ = dev;
    phys_ = phys;
    img_blocks.init(dev, phys);
    host_images = host_capable = false;
    image_slots = std::max(max_images, 1u);
    // The samplers: linear, mip level nearest (the shader asks for one level
    // at an exact LOD), by U / V address mode.
    const VkSamplerAddressMode am[3] = { VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
                                         VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE };
    for (uint32_t i = 0; i < 9; ++i) {
        VkSamplerCreateInfo sc = {};
        sc.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        sc.magFilter = sc.minFilter = VK_FILTER_LINEAR;
        sc.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sc.addressModeU = am[i / 3];
        sc.addressModeV = am[i % 3];
        sc.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sc.maxLod = VK_LOD_CLAMP_NONE;
        if (vkCreateSampler(dev, &sc, nullptr, &samplers[i]) != VK_SUCCESS) return false;
    }
    // The placeholder: 1x1, in SHADER_READ_ONLY_OPTIMAL.
    VkImageCreateInfo ic = {};
    ic.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ic.imageType = VK_IMAGE_TYPE_2D;
    ic.format = VK_FORMAT_R8G8B8A8_UNORM;
    ic.extent = { 1, 1, 1 };
    ic.mipLevels = 1;
    ic.arrayLayers = 1;
    ic.samples = VK_SAMPLE_COUNT_1_BIT;
    ic.tiling = VK_IMAGE_TILING_OPTIMAL;
    ic.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    ic.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(dev, &ic, nullptr, &dummy_image) != VK_SUCCESS) { dummy_image = VK_NULL_HANDLE; return false; }
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(dev, dummy_image, &req);
    img_type = find_memory(phys, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (img_type == UINT32_MAX) img_type = find_memory(phys, req.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = img_type;
    if (img_type == UINT32_MAX || vkAllocateMemory(dev, &ai, nullptr, &dummy_mem) != VK_SUCCESS) {
        dummy_mem = VK_NULL_HANDLE;
        return false;
    }
    vkBindImageMemory(dev, dummy_image, dummy_mem, 0);
    VkImageViewCreateInfo vc = {};
    vc.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vc.image = dummy_image;
    vc.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    vc.format = VK_FORMAT_R8G8B8A8_UNORM;
    vc.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    if (vkCreateImageView(dev, &vc, nullptr, &dummy_view) != VK_SUCCESS) { dummy_view = VK_NULL_HANDLE; return false; }
    // The 3D placeholder (set 1 bindings 4-7), 1 x 1 x 1.
    ic.imageType = VK_IMAGE_TYPE_3D;
    if (vkCreateImage(dev, &ic, nullptr, &dummy_vol_image) != VK_SUCCESS) { dummy_vol_image = VK_NULL_HANDLE; return false; }
    vkGetImageMemoryRequirements(dev, dummy_vol_image, &req);
    ai.allocationSize = req.size;
    if (!(req.memoryTypeBits & (1u << img_type)) || vkAllocateMemory(dev, &ai, nullptr, &dummy_vol_mem) != VK_SUCCESS) {
        dummy_vol_mem = VK_NULL_HANDLE;
        return false;
    }
    vkBindImageMemory(dev, dummy_vol_image, dummy_vol_mem, 0);
    vc.image = dummy_vol_image;
    vc.viewType = VK_IMAGE_VIEW_TYPE_3D;
    if (vkCreateImageView(dev, &vc, nullptr, &dummy_vol_view) != VK_SUCCESS) { dummy_vol_view = VK_NULL_HANDLE; return false; }
    VkCommandPool cpool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cpi = {};
    cpi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpi.queueFamilyIndex = family;
    VkFenceCreateInfo fci = {};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    bool ok = vkCreateCommandPool(dev, &cpi, nullptr, &cpool) == VK_SUCCESS &&
              vkCreateFence(dev, &fci, nullptr, &fence) == VK_SUCCESS;
    if (ok) {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkCommandBufferAllocateInfo cai = {};
        cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cai.commandPool = cpool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        ok = vkAllocateCommandBuffers(dev, &cai, &cmd) == VK_SUCCESS;
        if (ok) {
            VkCommandBufferBeginInfo bgi = {};
            bgi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            bgi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(cmd, &bgi);
            VkImageMemoryBarrier b = {};
            b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = dummy_image;
            b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            VkImageMemoryBarrier bv = b;
            bv.image = dummy_vol_image;
            const VkImageMemoryBarrier bb[2] = { b, bv };
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0,
                                 nullptr, 0, nullptr, 2, bb);
            vkEndCommandBuffer(cmd);
            VkSubmitInfo si = {};
            si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si.commandBufferCount = 1;
            si.pCommandBuffers = &cmd;
            ok = vkQueueSubmit(queue, 1, &si, fence) == VK_SUCCESS &&
                 vkWaitForFences(dev, 1, &fence, VK_TRUE, 10'000'000'000ull) == VK_SUCCESS;
        }
    }
    if (fence) vkDestroyFence(dev, fence, nullptr);
    if (cpool) vkDestroyCommandPool(dev, cpool, nullptr);
    if (!ok) return false;
    uint64_t mb = 256;
    if (const char* m = getenv("XERMU_TEXCACHE_IMG_MB")) mb = std::max<uint64_t>(strtoull(m, nullptr, 0), 1);
    img_budget = VkDeviceSize(mb) << 20;
    images.assign(image_slots, HostImage{});
    free_slots.clear();
    for (uint32_t i = image_slots; i-- > 0;) free_slots.push_back(i);
    const char* e = getenv("XERMU_TEXCACHE_HOSTIMG");
    host_capable = enabled && max_images > 0 && !(e && e[0] == '0');
    // 3D images (the stages read them by texelFetch() only, no filter: the
    // bytes as the arena's): RGBA8, sampled, of 512 texels a side and the
    // levels down to one.
    VkImageFormatProperties ifp = {};
    host_vol = host_capable &&
               vkGetPhysicalDeviceImageFormatProperties(phys, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_3D, VK_IMAGE_TILING_OPTIMAL,
                                                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0,
                                                        &ifp) == VK_SUCCESS &&
               ifp.maxExtent.width >= 512 && ifp.maxExtent.height >= 512 && ifp.maxExtent.depth >= 512 && ifp.maxMipLevels >= 10;
    xlog::print(xlog::Level::info, "[texcache] 3D host images: %s\n", host_vol ? "on" : "off (no 3D RGBA8 images of 512 texels)");
    return true;
}

void Nv2aTexCache::bind_host_images(const VkDescriptorSet* sets, uint32_t count) {
    img_sets.assign(sets, sets + count);
    for (VkDescriptorSet set : img_sets) write_host_bindings(set, true);
}

// with_images: the host images where there are; else the placeholder throughout.
void Nv2aTexCache::write_host_bindings(VkDescriptorSet set, bool with_images) const {
    if (!set || !dummy_view) return;
    std::vector<VkDescriptorImageInfo> ii(image_slots);
    for (uint32_t i = 0; i < image_slots; ++i)
        ii[i] = { VK_NULL_HANDLE,
                  with_images && images.size() > i && images[i].view && !images[i].vol ? images[i].view : dummy_view,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo si[9];
    for (uint32_t i = 0; i < 9; ++i) si[i] = { samplers[i], VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    VkWriteDescriptorSet w[2] = {};
    w[0].sType = w[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w[0].dstSet = w[1].dstSet = set;
    w[0].dstBinding = 10;
    w[0].descriptorCount = image_slots;
    w[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    w[0].pImageInfo = ii.data();
    w[1].dstBinding = 11;
    w[1].descriptorCount = 9;
    w[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    w[1].pImageInfo = si;
    vkUpdateDescriptorSets(dev_, 2, w, 0, nullptr);
}

// (Descriptor writes between submits: the renderer waits for each submit,
// and prepare_batch() runs before the batch's commands are recorded.)
void Nv2aTexCache::write_image_descriptor(uint32_t slot) {
    if (slot_gens.size() <= slot) slot_gens.resize(slot + 1);
    ++slot_gens[slot];
    if (img_sets.empty()) return;
    // (Binding 10 holds 2D array views: a 3D image's slot the placeholder.)
    VkDescriptorImageInfo ii = { VK_NULL_HANDLE, images[slot].view && !images[slot].vol ? images[slot].view : dummy_view,
                                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet w = {};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstBinding = 10;
    w.dstArrayElement = slot;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    w.pImageInfo = &ii;
    for (VkDescriptorSet set : img_sets) {
        w.dstSet = set;
        vkUpdateDescriptorSets(dev_, 1, &w, 0, nullptr);
    }
}

bool Nv2aTexCache::make_image(uint32_t id) {
    Entry& e = entries[id];
    if (!host_images || img_sets.empty()) return false;
    if (hooks.images) hooks.images(hooks.user);   // (no batch on the GPU may use the images)
    VkImageCreateInfo ic = {};
    ic.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    const bool vol = e.sz > 1;
    ic.imageType = vol ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    ic.format = VK_FORMAT_R8G8B8A8_UNORM;
    ic.extent = { e.sx, e.sy, e.sz };
    ic.mipLevels = e.levels;
    ic.arrayLayers = e.faces;
    ic.samples = VK_SAMPLE_COUNT_1_BIT;
    ic.tiling = VK_IMAGE_TILING_OPTIMAL;
    ic.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ic.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    HostImage h;
    if (vkCreateImage(dev_, &ic, nullptr, &h.image) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(dev_, h.image, &req);
    h.bytes = req.size;
    // Room: a slot and the budget, dropping the least recently used images
    // not used by this batch.
    auto drop_one = [&] {
        uint32_t victim = NONE;
        uint64_t oldest = batch_serial;
        for (const HostImage& o : images)
            if (o.owner != NONE && entries[o.owner].last_use < oldest) { oldest = entries[o.owner].last_use; victim = o.owner; }
        if (victim == NONE) return false;
        drop_image(victim);
        return true;
    };
    bool room = req.size <= img_budget && (req.memoryTypeBits & (1u << img_type));
    while (room && (free_slots.empty() || img_bytes + req.size > img_budget)) room = drop_one();
    if (!room || !img_blocks.bind(h.image, req, img_type, h.mem)) {
        vkDestroyImage(dev_, h.image, nullptr);
        return false;
    }
    VkImageViewCreateInfo vc = {};
    vc.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vc.image = h.image;
    // (A cube map's faces as layers: the shader picks the face.  A 3D texture: a 3D view.)
    vc.viewType = vol ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    vc.format = VK_FORMAT_R8G8B8A8_UNORM;
    vc.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, e.levels, 0, e.faces };
    if (vkCreateImageView(dev_, &vc, nullptr, &h.view) != VK_SUCCESS) {
        vkDestroyImage(dev_, h.image, nullptr);
        img_blocks.release(h.mem);
        return false;
    }
    h.owner = id;
    h.vol = vol;
    const uint32_t slot = free_slots.back();
    free_slots.pop_back();
    images[slot] = h;
    img_bytes += h.bytes;
    e.img = slot;
    rec(id)[REC_IMAGE] = slot;
    rec_commit(id);
    write_image_descriptor(slot);
    ++stats.images_made;
    return true;
}

void Nv2aTexCache::drop_image(uint32_t id) {
    Entry& e = entries[id];
    if (e.img == NONE) return;
    if (hooks.images) hooks.images(hooks.user);   // (no batch on the GPU may use it)
    HostImage& h = images[e.img];
    vkDestroyImageView(dev_, h.view, nullptr);
    vkDestroyImage(dev_, h.image, nullptr);
    img_blocks.release(h.mem);
    img_bytes -= h.bytes;
    h = HostImage{};
    write_image_descriptor(e.img);
    free_slots.push_back(e.img);
    if (table) { rec(id)[REC_IMAGE] = NONE; rec_commit(id); }
    e.img = NONE;
    ++stats.images_dropped;
}

void Nv2aTexCache::free_images() {
    for (uint32_t id = 0; id < entries.size(); ++id)
        if (entries[id].img != NONE) drop_image(id);
}

void Nv2aTexCache::surface_reloaded(uint32_t entry) {
    for (uint32_t i = 0; i < jobs.size(); ++i) {
        uint32_t* j = table + JOB_DW + i * JOB_DWORDS;
        if (job_sets[i] && j[12] == entry) { j[12] = NONE; job_sets[i] = VK_NULL_HANDLE; ++stats.surface_reloaded; }
    }
}

bool Nv2aTexCache::record_decodes(VkCommandBuffer cmd, VkPipelineLayout layout) {
    if (!enabled || (jobs.empty() && copies.empty()) || jobs_recorded || !decode_pipeline) return false;
    if (!jobs.empty()) vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, decode_pipeline);
    bool rebound = false;
    for (uint32_t i = 0; i < jobs.size(); ++i) {
        if (job_sets[i]) {
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 2, 1, &job_sets[i], 0, nullptr);
            rebound = true;
            ++stats.surface_decodes;
        }
        const uint32_t pc[4] = { i, 0, 0, 0 };
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_ALL, 0, sizeof pc, pc);
        const Entry& e = entries[jobs[i]];
        const uint32_t items = e.kind == 3 ? e.arena_dws : e.total;
        const uint32_t groups = std::min<uint32_t>((items + 63) / 64, DECODE_GROUPS);
        vkCmdDispatch(cmd, std::max(groups, 1u), 1, 1);
    }
    VkMemoryBarrier mb = {};
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    // The host images: filled from the arena's RGBA8 texels, level by level
    // (stored at their own size: no border), then read by the draws.
    std::vector<VkImageMemoryBarrier> ib;
    ib.reserve(copies.size());
    for (uint32_t id : copies) {
        VkImageMemoryBarrier b = {};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = images[entries[id].img].image;
        b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, entries[id].levels, 0, entries[id].faces };
        ib.push_back(b);
    }
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0,
                         nullptr, uint32_t(ib.size()), ib.data());
    if (!copies.empty()) {
        VkBufferImageCopy r[16 * 6];
        for (uint32_t id : copies) {
            const Entry& e = entries[id];
            const uint32_t* rec = this->rec(id);
            uint32_t n = 0;
            // (A cube map's faces follow each other, a chain apart: rec[2].)
            for (uint32_t f = 0; f < e.faces; ++f)
                for (uint32_t l = 0; l < e.levels; ++l, ++n) {
                    r[n] = {};
                    r[n].bufferOffset = (VkDeviceSize(e.arena_dw) + rec[4 + l] + VkDeviceSize(f) * rec[2]) * 4;
                    r[n].imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, l, f, 1 };
                    r[n].imageExtent = { std::max(e.sx >> l, 1u), std::max(e.sy >> l, 1u), std::max(e.sz >> l, 1u) };
                }
            vkCmdCopyBufferToImage(cmd, arena_buf, images[e.img].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, n, r);
        }
        for (VkImageMemoryBarrier& b : ib) {
            b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr,
                             0, nullptr, uint32_t(ib.size()), ib.data());
    }
    jobs_recorded = true;
    return rebound;
}

void Nv2aTexCache::end_batch() {
    if (!enabled) return;
    // Jobs never recorded (no raster passes): those entries are not decoded.
    if (!jobs_recorded) {
        for (uint32_t id : jobs) if (entries[id].live) entries[id].needs_decode = true;
        // (Images never filled: dropped, made again at their next use.)
        for (uint32_t id : copies) if (entries[id].live && entries[id].img != NONE) drop_image(id);
    }
    jobs.clear();
    copies.clear();
    drop_reserved();
    // The batch's surface / zeta stores ran after its draws.
    if (batch_overflow) invalidate_all();
    for (size_t i = 0; i + 1 < batch_ranges.size(); i += 2) invalidate_range(batch_ranges[i], batch_ranges[i + 1]);
    batch_ranges.clear();
    batch_overflow = false;
    // (State slots: the batch may still run; set_slot() disables its table
    // when the slot is next used.)
    if (!slots_active) table[0] = 0;
}

} // namespace systems::xbox
