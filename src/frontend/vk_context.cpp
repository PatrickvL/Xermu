// vk_context.cpp — see vk_context.hpp.
#include "frontend/vk_context.hpp"

#include "frontend/paths.hpp"
#include "gpu/gpu_fault.hpp"
#include "gpu/vk_loader.hpp"
#include "log.hpp"
#include "tools/png_write.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <vulkan/vulkan_win32.h>   // (VK_EXT_full_screen_exclusive)
#endif

#include <algorithm>
#include <cctype>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <string>
#include <vector>

static void check_vk(VkResult r, const char* msg) {
    if (r != VK_SUCCESS) {
        xlog::print(xlog::Level::error, "[vulkan] %s failed: %d\n", msg, (int)r);
    }
}

bool init_vulkan(VulkanContext& vk, SDL_Window* window) {
    // The Vulkan library (vulkan-1.dll, libvulkan.so.1, or MoltenVK on macOS).
    if (!xvk::load_library()) {
        xlog::print(xlog::Level::error, "[vulkan] volkInitialize failed — no Vulkan driver?\n");
        return false;
    }

    // Instance
    uint32_t sdl_ext_count = 0;
    const char* const* sdl_exts = vk.headless ? nullptr : SDL_Vulkan_GetInstanceExtensions(&sdl_ext_count);
    // Headless (our own images, no surface) still uses VK_KHR_swapchain's
    // PRESENT_SRC layout, which needs VK_KHR_surface on the instance
    // (VUID-vkCreateDevice-ppEnabledExtensionNames-01387).
    static const char* const kHeadlessExts[] = {VK_KHR_SURFACE_EXTENSION_NAME};
    if (vk.headless && xvk::instance_extension_available(VK_KHR_SURFACE_EXTENSION_NAME)) {
        sdl_exts = kHeadlessExts;
        sdl_ext_count = 1;
    }

    VkApplicationInfo app_info = {};
    app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app_info.pApplicationName = "Xermu";
    app_info.applicationVersion = VK_MAKE_VERSION(0, 1, 0);
    app_info.pEngineName = "Xermu";
    app_info.engineVersion = VK_MAKE_VERSION(0, 1, 0);
    app_info.apiVersion = VK_API_VERSION_1_2;

    VkInstanceCreateInfo inst_info = {};
    inst_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    inst_info.pApplicationInfo = &app_info;
    std::vector<const char*> inst_exts =
        xvk::instance_extensions(sdl_exts, sdl_ext_count, inst_info.flags);
#ifdef _WIN32
    // (VK_EXT_full_screen_exclusive's requirement: see create_swapchain.)
    const bool surface_caps2 = !vk.headless &&
                               xvk::instance_extension_available(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
    if (surface_caps2) inst_exts.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
#endif
    inst_info.enabledExtensionCount = uint32_t(inst_exts.size());
    inst_info.ppEnabledExtensionNames = inst_exts.data();

    check_vk(vkCreateInstance(&inst_info, nullptr, &vk.instance), "vkCreateInstance");
    if (!vk.instance) return false;
    volkLoadInstance(vk.instance);

    // Surface
    if (!vk.headless && !SDL_Vulkan_CreateSurface(window, vk.instance, nullptr, &vk.surface)) {
        xlog::print(xlog::Level::error, "[vulkan] SDL_Vulkan_CreateSurface failed: %s\n", SDL_GetError());
        return false;
    }

    // Physical device — pick first discrete GPU, or first available
    uint32_t gpu_count = 0;
    vkEnumeratePhysicalDevices(vk.instance, &gpu_count, nullptr);
    if (gpu_count == 0) { xlog::print(xlog::Level::error, "[vulkan] No GPUs found\n"); return false; }

    std::vector<VkPhysicalDevice> gpus(gpu_count);
    vkEnumeratePhysicalDevices(vk.instance, &gpu_count, gpus.data());
    vk.physical = gpus[0];
    for (auto& g : gpus) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(g, &props);
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            vk.physical = g;
            break;
        }
    }

    // The GPU and driver, for a lost device's messages (gpu/gpu_fault.hpp).
    {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(vk.physical, &props);
        VkPhysicalDeviceDriverProperties drv = {};
        drv.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
        if (props.apiVersion >= VK_API_VERSION_1_2) {   // core in 1.2
            VkPhysicalDeviceProperties2 p2 = {};
            p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            p2.pNext = &drv;
            vkGetPhysicalDeviceProperties2(vk.physical, &p2);
        }
        char ver[96];
        snprintf(ver, sizeof ver, " (version 0x%08X), Vulkan %u.%u.%u", props.driverVersion,
                 VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion),
                 VK_API_VERSION_PATCH(props.apiVersion));
        std::string desc = std::string(props.deviceName) + ", driver " + (drv.driverName[0] ? drv.driverName : "?");
        if (drv.driverInfo[0]) desc += std::string(" ") + drv.driverInfo;
        desc += ver;
        xlog::print(xlog::Level::info, "[vulkan] GPU: %s\n", desc.c_str());
        systems::xbox::gpu_fault::set_gpu_description(std::move(desc));
    }

    // Queue family — graphics + present
    uint32_t qf_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(vk.physical, &qf_count, nullptr);
    std::vector<VkQueueFamilyProperties> qf_props(qf_count);
    vkGetPhysicalDeviceQueueFamilyProperties(vk.physical, &qf_count, qf_props.data());

    vk.queue_family = UINT32_MAX;
    for (uint32_t i = 0; i < qf_count; i++) {
        VkBool32 present_support = vk.headless ? VK_TRUE : VK_FALSE;
        if (!vk.headless) vkGetPhysicalDeviceSurfaceSupportKHR(vk.physical, i, vk.surface, &present_support);
        if ((qf_props[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present_support) {
            vk.queue_family = i;
            break;
        }
    }
    if (vk.queue_family == UINT32_MAX) {
        xlog::print(xlog::Level::error, "[vulkan] No suitable queue family\n");
        return false;
    }

    // Logical device
    float priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info = {};
    queue_info.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queue_info.queueFamilyIndex = vk.queue_family;
    queue_info.queueCount = 1;
    queue_info.pQueuePriorities = &priority;

    systems::xbox::Nv2aVkRenderer::DeviceSetup setup;
    // (Without what the NV2A renderer needs, the UI still comes up.)
    systems::xbox::Nv2aVkRenderer::prepare_device(vk.physical, setup);
    vk.caps = setup.caps;
    std::vector<const char*> dev_exts = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    dev_exts.insert(dev_exts.end(), setup.extensions, setup.extensions + setup.extension_count);
#ifdef _WIN32
    if (surface_caps2) {
        uint32_t n = 0;
        vkEnumerateDeviceExtensionProperties(vk.physical, nullptr, &n, nullptr);
        std::vector<VkExtensionProperties> exts(n);
        vkEnumerateDeviceExtensionProperties(vk.physical, nullptr, &n, exts.data());
        for (const auto& e : exts)
            if (strcmp(e.extensionName, VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME) == 0) vk.fse_control = true;
        if (vk.fse_control) dev_exts.push_back(VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME);
    }
#endif

    VkDeviceCreateInfo dev_info = {};
    dev_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dev_info.pNext = &setup.features;
    dev_info.queueCreateInfoCount = 1;
    dev_info.pQueueCreateInfos = &queue_info;
    dev_info.enabledExtensionCount = uint32_t(dev_exts.size());
    dev_info.ppEnabledExtensionNames = dev_exts.data();

    check_vk(vkCreateDevice(vk.physical, &dev_info, nullptr, &vk.device), "vkCreateDevice");
    if (!vk.device) return false;
    volkLoadDevice(vk.device);
    vkGetDeviceQueue(vk.device, vk.queue_family, 0, &vk.queue);

    // Descriptor pool for ImGui
    VkDescriptorPoolSize pool_sizes[] = {
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 100 },
    };
    VkDescriptorPoolCreateInfo pool_info = {};
    pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pool_info.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    pool_info.maxSets = 100;
    pool_info.poolSizeCount = 1;
    pool_info.pPoolSizes = pool_sizes;
    check_vk(vkCreateDescriptorPool(vk.device, &pool_info, nullptr, &vk.descriptor_pool),
             "vkCreateDescriptorPool");

    return true;
}

bool create_render_pass(VulkanContext& vk) {
    VkAttachmentDescription att = {};
    att.format = vk.swapchain_format;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    VkAttachmentReference att_ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription subpass = {};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &att_ref;

    VkSubpassDependency dep = {};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.srcAccessMask = 0;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo rp_info = {};
    rp_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rp_info.attachmentCount = 1;
    rp_info.pAttachments = &att;
    rp_info.subpassCount = 1;
    rp_info.pSubpasses = &subpass;
    rp_info.dependencyCount = 1;
    rp_info.pDependencies = &dep;
    check_vk(vkCreateRenderPass(vk.device, &rp_info, nullptr, &vk.render_pass), "vkCreateRenderPass");
    return vk.render_pass != VK_NULL_HANDLE;
}

bool create_frame_resources(VulkanContext& vk) {
    VkCommandPoolCreateInfo cp = {};
    cp.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cp.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cp.queueFamilyIndex = vk.queue_family;
    check_vk(vkCreateCommandPool(vk.device, &cp, nullptr, &vk.cmd_pool), "vkCreateCommandPool");

    VkCommandBufferAllocateInfo cb = {};
    cb.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cb.commandPool = vk.cmd_pool;
    cb.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cb.commandBufferCount = VulkanContext::FRAMES;
    check_vk(vkAllocateCommandBuffers(vk.device, &cb, vk.cmd_buffers), "vkAllocateCommandBuffers");

    for (uint32_t i = 0; i < VulkanContext::FRAMES; i++) {
        VkFenceCreateInfo fi = {};
        fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        vkCreateFence(vk.device, &fi, nullptr, &vk.image_acquired[i]);
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        vkCreateFence(vk.device, &fi, nullptr, &vk.in_flight[i]);
    }
    return vk.cmd_buffers[0] != VK_NULL_HANDLE;
}

static void destroy_swapchain_views(VulkanContext& vk) {
    for (auto& s : vk.render_finished) if (s) vkDestroySemaphore(vk.device, s, nullptr);
    for (auto& fb : vk.framebuffers)   if (fb) vkDestroyFramebuffer(vk.device, fb, nullptr);
    for (auto& iv : vk.swapchain_views) if (iv) vkDestroyImageView(vk.device, iv, nullptr);
    vk.render_finished.clear();
    vk.framebuffers.clear();
    vk.swapchain_views.clear();
    if (vk.headless)   // our own images (else the swapchain's)
        for (auto& im : vk.swapchain_images) vkDestroyImage(vk.device, im, nullptr);
    vk.swapchain_images.clear();
    for (VkDeviceMemory m : vk.headless_memory) vkFreeMemory(vk.device, m, nullptr);
    vk.headless_memory.clear();
}

// Headless: the "swapchain" is two images of our own (readable, as for
// screenshots); nothing is presented.
static bool create_headless_images(VulkanContext& vk, SDL_Window* window) {
    int w = 1280, h = 720;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    if (w <= 0 || h <= 0) { w = 1280; h = 720; }
    vk.swapchain_extent = { (uint32_t)w, (uint32_t)h };
    {
        QueueLock q(vk);
        vkDeviceWaitIdle(vk.device);
    }
    destroy_swapchain_views(vk);
    vk.swapchain_readable = true;
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(vk.physical, &mp);
    vk.image_count = 2;
    for (uint32_t i = 0; i < vk.image_count; i++) {
        VkImageCreateInfo ic = {};
        ic.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ic.imageType = VK_IMAGE_TYPE_2D;
        ic.format = vk.swapchain_format;
        ic.extent = { vk.swapchain_extent.width, vk.swapchain_extent.height, 1 };
        ic.mipLevels = 1;
        ic.arrayLayers = 1;
        ic.samples = VK_SAMPLE_COUNT_1_BIT;
        ic.tiling = VK_IMAGE_TILING_OPTIMAL;
        ic.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ic.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImage image = VK_NULL_HANDLE;
        check_vk(vkCreateImage(vk.device, &ic, nullptr, &image), "vkCreateImage (headless)");
        if (!image) return false;
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(vk.device, image, &req);
        VkMemoryAllocateInfo ai = {};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        for (uint32_t t = 0; t < mp.memoryTypeCount; ++t)
            if ((req.memoryTypeBits & (1u << t)) && (mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                ai.memoryTypeIndex = t;
                break;
            }
        VkDeviceMemory mem = VK_NULL_HANDLE;
        check_vk(vkAllocateMemory(vk.device, &ai, nullptr, &mem), "vkAllocateMemory (headless)");
        if (!mem) return false;
        vkBindImageMemory(vk.device, image, mem, 0);
        vk.swapchain_images.push_back(image);
        vk.headless_memory.push_back(mem);
    }
    vk.swapchain_views.resize(vk.image_count);
    vk.framebuffers.resize(vk.image_count);
    for (uint32_t i = 0; i < vk.image_count; i++) {
        VkImageViewCreateInfo iv = {};
        iv.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        iv.image = vk.swapchain_images[i];
        iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
        iv.format = vk.swapchain_format;
        iv.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        check_vk(vkCreateImageView(vk.device, &iv, nullptr, &vk.swapchain_views[i]), "vkCreateImageView");
        VkFramebufferCreateInfo fb = {};
        fb.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fb.renderPass = vk.render_pass;
        fb.attachmentCount = 1;
        fb.pAttachments = &vk.swapchain_views[i];
        fb.width = vk.swapchain_extent.width;
        fb.height = vk.swapchain_extent.height;
        fb.layers = 1;
        check_vk(vkCreateFramebuffer(vk.device, &fb, nullptr, &vk.framebuffers[i]), "vkCreateFramebuffer");
    }
    return true;
}

// (Re)create the swapchain for the window's current size.  False while the
// window has no area (minimized).
bool create_swapchain(VulkanContext& vk, SDL_Window* window) {
    if (vk.headless) return create_headless_images(vk, window);
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk.physical, vk.surface, &caps);

    int w, h;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    if (caps.currentExtent.width != UINT32_MAX) {
        w = int(caps.currentExtent.width);
        h = int(caps.currentExtent.height);
    }
    if (w <= 0 || h <= 0) return false;
    vk.swapchain_extent = { (uint32_t)w, (uint32_t)h };

    {
        QueueLock q(vk);   // (the renderer submits on the same queue)
        vkDeviceWaitIdle(vk.device);
    }
    destroy_swapchain_views(vk);

    uint32_t image_count = std::max(caps.minImageCount + 1, 2u);
    if (caps.maxImageCount > 0 && image_count > caps.maxImageCount)
        image_count = caps.maxImageCount;

    vk.swapchain_readable = (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    VkSwapchainCreateInfoKHR sc_info = {};
    sc_info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sc_info.surface = vk.surface;
    sc_info.minImageCount = image_count;
    sc_info.imageFormat = vk.swapchain_format;
    sc_info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    sc_info.imageExtent = vk.swapchain_extent;
    sc_info.imageArrayLayers = 1;
    sc_info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                         (vk.swapchain_readable ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0);
    sc_info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sc_info.preTransform = caps.currentTransform;
    sc_info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sc_info.presentMode = VK_PRESENT_MODE_FIFO_KHR;  // vsync
    sc_info.clipped = VK_TRUE;
#ifdef _WIN32
    // No full-screen exclusive mode, which a driver may otherwise take for
    // a borderless window that covers its monitor (SDL's fullscreen): the
    // queue is the NV2A renderer's too, and there a present held it until
    // its flip.  Seen on an Iris Xe (igvk64 101.7092): every wait of the
    // emulation thread for the guest's GPU work took 25-30 ms (about 30 a
    // second), Turok - Evolution's title screen ran at 0.2 % speed, and
    // at 16 % (its windowed speed) with full-screen exclusive disallowed,
    // the waits 1.7 ms.  The window still presents under FIFO (vsync).
    VkSurfaceFullScreenExclusiveInfoEXT fse = {};
    fse.sType = VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT;
    fse.fullScreenExclusive = VK_FULL_SCREEN_EXCLUSIVE_DISALLOWED_EXT;
    if (vk.fse_control) sc_info.pNext = &fse;
#endif
    VkSwapchainKHR old = vk.swapchain;
    sc_info.oldSwapchain = old;

    vk.swapchain = VK_NULL_HANDLE;
    check_vk(vkCreateSwapchainKHR(vk.device, &sc_info, nullptr, &vk.swapchain), "vkCreateSwapchainKHR");
    if (old) vkDestroySwapchainKHR(vk.device, old, nullptr);
    if (!vk.swapchain) return false;

    vkGetSwapchainImagesKHR(vk.device, vk.swapchain, &image_count, nullptr);
    vk.swapchain_images.resize(image_count);
    vkGetSwapchainImagesKHR(vk.device, vk.swapchain, &image_count, vk.swapchain_images.data());
    vk.image_count = image_count;

    vk.swapchain_views.resize(image_count);
    vk.framebuffers.resize(image_count);
    vk.render_finished.resize(image_count);
    for (uint32_t i = 0; i < image_count; i++) {
        VkImageViewCreateInfo iv = {};
        iv.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        iv.image = vk.swapchain_images[i];
        iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
        iv.format = vk.swapchain_format;
        iv.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        check_vk(vkCreateImageView(vk.device, &iv, nullptr, &vk.swapchain_views[i]), "vkCreateImageView");

        VkFramebufferCreateInfo fb = {};
        fb.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fb.renderPass = vk.render_pass;
        fb.attachmentCount = 1;
        fb.pAttachments = &vk.swapchain_views[i];
        fb.width = vk.swapchain_extent.width;
        fb.height = vk.swapchain_extent.height;
        fb.layers = 1;
        check_vk(vkCreateFramebuffer(vk.device, &fb, nullptr, &vk.framebuffers[i]), "vkCreateFramebuffer");

        VkSemaphoreCreateInfo si = {};
        si.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        vkCreateSemaphore(vk.device, &si, nullptr, &vk.render_finished[i]);
    }
    return true;
}

void cleanup_vulkan(VulkanContext& vk) {
    if (vk.device) vkDeviceWaitIdle(vk.device);
    for (uint32_t i = 0; i < VulkanContext::FRAMES; i++) {
        if (vk.in_flight[i])       vkDestroyFence(vk.device, vk.in_flight[i], nullptr);
        if (vk.image_acquired[i])  vkDestroyFence(vk.device, vk.image_acquired[i], nullptr);
    }
    if (vk.cmd_pool)        vkDestroyCommandPool(vk.device, vk.cmd_pool, nullptr);
    if (vk.device)          destroy_swapchain_views(vk);
    if (vk.render_pass)     vkDestroyRenderPass(vk.device, vk.render_pass, nullptr);
    if (vk.swapchain)       vkDestroySwapchainKHR(vk.device, vk.swapchain, nullptr);
    if (vk.descriptor_pool) vkDestroyDescriptorPool(vk.device, vk.descriptor_pool, nullptr);
    if (vk.device)          vkDestroyDevice(vk.device, nullptr);
    if (vk.surface)         vkDestroySurfaceKHR(vk.instance, vk.surface, nullptr);
    if (vk.instance)        vkDestroyInstance(vk.instance, nullptr);
}

bool record_screenshot(VulkanContext& vk, UiScreenshot& shot, VkCommandBuffer cmd, uint32_t img) {
    const VkDeviceSize size = VkDeviceSize(vk.swapchain_extent.width) * vk.swapchain_extent.height * 4;
    VkBufferCreateInfo bci = {};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = size;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vkCreateBuffer(vk.device, &bci, nullptr, &shot.buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(vk.device, shot.buffer, &req);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(vk.physical, &mp);
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if ((req.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) { type = i; break; }
    if (type == UINT32_MAX) return false;
    VkMemoryAllocateInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if (vkAllocateMemory(vk.device, &ai, nullptr, &shot.memory) != VK_SUCCESS) return false;
    vkBindBufferMemory(vk.device, shot.buffer, shot.memory, 0);

    VkImageMemoryBarrier b = {};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = vk.swapchain_images[img];
    b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &b);
    VkBufferImageCopy region = {};
    region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.imageExtent = { vk.swapchain_extent.width, vk.swapchain_extent.height, 1 };
    vkCmdCopyImageToBuffer(cmd, b.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shot.buffer, 1, &region);
    b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b.dstAccessMask = 0;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &b);
    shot.recorded = true;
    return true;
}

bool write_screenshot(VulkanContext& vk, UiScreenshot& shot) {
    {
        QueueLock q(vk);
        vkQueueWaitIdle(vk.queue);
    }
    const uint32_t w = vk.swapchain_extent.width, h = vk.swapchain_extent.height;
    void* p = nullptr;
    bool ok = false;
    if (vkMapMemory(vk.device, shot.memory, 0, VK_WHOLE_SIZE, 0, &p) == VK_SUCCESS) {
        const uint8_t* src = static_cast<const uint8_t*>(p);
        std::vector<uint8_t> rgb(size_t(w) * h * 3);
        for (size_t i = 0; i < size_t(w) * h; ++i) {   // B8G8R8A8 → RGB
            rgb[i * 3 + 0] = src[i * 4 + 2];
            rgb[i * 3 + 1] = src[i * 4 + 1];
            rgb[i * 3 + 2] = src[i * 4 + 0];
        }
        vkUnmapMemory(vk.device, shot.memory);
        ok = png::write(shot.path.c_str(), w, h, 3, rgb.data(), size_t(w) * 3);
    }
    vkDestroyBuffer(vk.device, shot.buffer, nullptr);
    vkFreeMemory(vk.device, shot.memory, nullptr);
    shot.buffer = VK_NULL_HANDLE;
    shot.memory = VK_NULL_HANDLE;
    return ok;
}

bool read_screenshot(VulkanContext& vk, UiScreenshot& shot, std::vector<uint8_t>& bgrx, uint32_t& w, uint32_t& h) {
    {
        QueueLock q(vk);   // (the renderer submits on the same queue)
        vkQueueWaitIdle(vk.queue);
    }
    w = vk.swapchain_extent.width;
    h = vk.swapchain_extent.height;
    void* p = nullptr;
    const bool ok = vkMapMemory(vk.device, shot.memory, 0, VK_WHOLE_SIZE, 0, &p) == VK_SUCCESS;
    if (ok) {
        bgrx.assign(static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + size_t(w) * h * 4);
        vkUnmapMemory(vk.device, shot.memory);
    }
    discard_screenshot(vk, shot);
    return ok;
}

void discard_screenshot(VulkanContext& vk, UiScreenshot& shot) {
    if (shot.buffer) vkDestroyBuffer(vk.device, shot.buffer, nullptr);
    if (shot.memory) vkFreeMemory(vk.device, shot.memory, nullptr);
    shot.buffer = VK_NULL_HANDLE;
    shot.memory = VK_NULL_HANDLE;
    shot.recorded = false;
}

// <pref dir>/screenshots/<title>-YYYYMMDD-HHMMSS[-n].png, the folder made
// on demand; "" if it cannot be.
std::string screenshot_path(const std::string& pref_dir, const std::string& title) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path dir = (pref_dir.empty() ? fs::current_path(ec) : frontend::path_from_utf8(pref_dir)) / "screenshots";
    fs::create_directories(dir, ec);
    if (!fs::is_directory(dir, ec)) return {};
    std::string name;
    for (char c : title.empty() ? std::string("xermu") : title) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (std::isalnum(u) || c == '-' || c == '_') name += c;
        else if (!name.empty() && name.back() != '_') name += '_';
        if (name.size() >= 40) break;
    }
    while (!name.empty() && name.back() == '_') name.pop_back();
    if (name.empty()) name = "xermu";
    char stamp[32];
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm);
    for (int n = 0; n < 100; ++n) {
        std::string file = name + "-" + stamp + (n ? "-" + std::to_string(n) : "") + ".png";
        const fs::path p = dir / frontend::path_from_utf8(file);
        if (!fs::exists(p, ec)) return frontend::path_to_utf8(p);
    }
    return {};
}

// ---------------------------------------------------------------------------
// xermu --vulkan-info: the Vulkan library and devices Xermu would use, and
// whether each has what the NV2A renderer needs.  Exit status 0 once an
// instance is created (with or without devices), 1 without one: release CI
// runs it on the packaged app to check that the bundled MoltenVK loads.
// ---------------------------------------------------------------------------
int vulkan_info() {
    if (!xvk::load_library()) {
        xlog::console("Vulkan: no Vulkan library found\n");
        return 1;
    }
    xlog::console("Vulkan library: %s\n", xvk::bundled_library() ? xvk::bundled_library() : "system loader");
    VkApplicationInfo app = {};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "Xermu";
    app.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo ici = {};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    const std::vector<const char*> exts = xvk::instance_extensions(nullptr, 0, ici.flags);
    ici.enabledExtensionCount = uint32_t(exts.size());
    ici.ppEnabledExtensionNames = exts.data();
    VkInstance instance = VK_NULL_HANDLE;
    const VkResult r = vkCreateInstance(&ici, nullptr, &instance);
    if (r != VK_SUCCESS) {
        xlog::console("Vulkan: vkCreateInstance failed (%d)\n", (int)r);
        return 1;
    }
    volkLoadInstance(instance);
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(instance, &n, nullptr);
    std::vector<VkPhysicalDevice> devs(n);
    vkEnumeratePhysicalDevices(instance, &n, devs.data());
    xlog::console("Vulkan devices: %u\n", n);
    for (VkPhysicalDevice d : devs) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(d, &props);
        systems::xbox::Nv2aVkRenderer::DeviceSetup setup;
        const bool ok = systems::xbox::Nv2aVkRenderer::prepare_device(d, setup);
        xlog::console("  %s (Vulkan %u.%u.%u): %s\n", props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion),
                      VK_API_VERSION_MINOR(props.apiVersion), VK_API_VERSION_PATCH(props.apiVersion),
                      ok ? "supported" : "lacks what the NV2A renderer requires");
    }
    vkDestroyInstance(instance, nullptr);
    return 0;
}
