// ---------------------------------------------------------------------------
// main.cpp — Xermu: Xbox emulator with SDL3 / ImGui / Vulkan UI.
//
// Starts on the title library (src/frontend/ui.cpp): type to search, Enter
// or a click launches (HLE).  A title path on the command line launches
// directly, with the boot modes below.  Host keyboard, mouse and gamepads
// drive the emulated controllers through the binding table in the settings
// file (src/frontend/input_map.hpp); click the game to capture the mouse.
//
//   xermu [<title.xbe>]                          library, or boot the XBE
//   xermu <game.iso>                             boot an XISO's default.xbe (HLE)
//   xermu --nboxkrnl <nboxkrnl.exe> <game.xbe>   nboxkrnl mode
//   xermu --kernel <xboxkrnl.exe> <game.xbe>     LLE-kernel mode
//   xermu --bios [<bios.bin>] [--mcpx <mcpx.bin>] [--rc4-key <key.bin>] LLE BIOS boot
//   xermu --headless ... <xbe>                   off-screen capture (capture.cpp)
//   --hdd <disk>      (BIOS and guest-kernel boots) a raw or qcow2 hard-disk image
//                     as the hard disk, written in place.  Without it a BIOS boot
//                     uses the persistent retail_disk.qcow2 in the hard disk
//                     directory (made on first boot; an older retail_disk.img stays
//                     in use while there is no qcow2); --hdd :memory: gives a disk
//                     in RAM, dropped at exit
//   --hdd-format qcow2|raw  the persistent disk's format (raw: retail_disk.img)
//   --hdd-dir <dir>   the hard disk directory (HLE C:, E: ... folders, persistent disks)
//   --dashboard <path>  (repeatable) a folder or archive with dashboards; a hard
//                     disk without one gets the chosen (else the highest) version
//   xermu --input-test <script> <xbe>            scripted input test (input_test.cpp)
//   xermu --vulkan-info                          Vulkan library and devices, then quit
//   xermu --import-hdd <disk.qcow2> [<disk.img>] import a qcow2 into a sparse raw image, then quit
// Frontend options:
//   --config FILE            settings file (default: the platform config dir)
//   --screenshot-ui PNG      write the window to PNG after N frames and quit
//   --screenshot-frames N    (default 10)
//   --settings-tab NAME      open the settings panel at that section (its name
//                            or the start of it: display, input, dashboard, ...)
//   --ui-script FILE         test: run a script of UI actions and checks
//                            (frontend/ui_script.hpp); the exit code: 0
//                            passed, 1 a check failed, 2 a bad script
//   --hold-keys K1,K2,...    test: hold these keys (scancode names) for the
//                            title, focus or not (with --screenshot-ui)
//   --fullscreen, --windowed start so (default: fullscreen on a Steam Deck
//                            or in Steam's Gaming Mode, frontend/host_env.hpp)
// A gamepad drives the UI too: Guide, or Back + Start held for a second,
// opens the controller menu (pausing the title); the library and the
// settings take the D-pad.
// ---------------------------------------------------------------------------

#include "core/stop_request.hpp"
#include "xermu_version.h"
#include "systems/microsoft/xbox/hle/bootstrap.hpp"
#include "systems/microsoft/xbox/hle/relaunch.hpp"
#include "systems/microsoft/xbox/hle/xbe_integrity.hpp"
#include "systems/microsoft/xbox/xkernel_boot.hpp"
#include "log.hpp"
#include "systems/microsoft/xbox/emu_thread.hpp"
#include "systems/microsoft/xbox/io_activity.hpp"
#include "audio_sdl.hpp"
#include "gpu/nv2a_vk_renderer.hpp"
#include "gpu/nv2a_vk_frame.hpp"
#include "frontend/host_env.hpp"
#include "frontend/patch_db.hpp"
#include "frontend/boot_files.hpp"
#include "gpu/vk_loader.hpp"
#include "frontend/app_icon.hpp"
#include "frontend/input_map.hpp"
#include "frontend/input_script.hpp"
#include "frontend/hdd_convert.hpp"
#include "frontend/library.hpp"
#include "frontend/log_config.hpp"
#include "frontend/disc_set.hpp"
#include "frontend/media.hpp"
#include "frontend/display_options.hpp"
#include "frontend/ui_script.hpp"
#include "frontend/paths.hpp"
#include "frontend/settings.hpp"
#include "frontend/settings_class.hpp"
#include "frontend/netplay.hpp"
#include "frontend/title_watch.hpp"
#include "frontend/stop_reason.hpp"
#include "gpu/gpu_fault.hpp"
#include "frontend/ui.hpp"
#include "tools/png_write.hpp"

#include <filesystem>
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

// Use volk for Vulkan dynamic loading (no SDK required)
#include <volk.h>

#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_vulkan.h"

#include <algorithm>
#include <chrono>
#include <atomic>
#include <future>
#include <cctype>
#include <cmath>
#include <ctime>
#include <fstream>
#include <functional>
#include <sstream>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <mutex>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Vulkan helpers — minimal single-queue setup for ImGui rendering.
// ---------------------------------------------------------------------------

struct VulkanContext {
    VkInstance               instance       = VK_NULL_HANDLE;
    VkPhysicalDevice         physical       = VK_NULL_HANDLE;
    VkDevice                 device         = VK_NULL_HANDLE;
    VkQueue                  queue          = VK_NULL_HANDLE;
    uint32_t                 queue_family   = 0;
    VkSurfaceKHR             surface        = VK_NULL_HANDLE;
    VkDescriptorPool         descriptor_pool= VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT debug_messenger= VK_NULL_HANDLE;

    // Present pass and swapchain (re-created on resize).
    VkRenderPass             render_pass    = VK_NULL_HANDLE;
    VkSwapchainKHR           swapchain      = VK_NULL_HANDLE;
    std::vector<VkImage>     swapchain_images;
    std::vector<VkImageView> swapchain_views;
    std::vector<VkFramebuffer> framebuffers;
    std::vector<VkSemaphore> render_finished;   // per swapchain image
    VkFormat                 swapchain_format = VK_FORMAT_B8G8R8A8_UNORM;
    VkExtent2D               swapchain_extent = {1280, 720};
    bool                     swapchain_readable = false;   // TRANSFER_SRC usage (screenshots)
    uint32_t                 image_count    = 0;
    // No display (SDL's dummy / offscreen video driver, the scripted UI
    // test): no surface or swapchain; the frames go to images of our own.
    bool                     headless       = false;
    std::vector<VkDeviceMemory> headless_memory;

    // Frames in flight.
    static constexpr uint32_t FRAMES = 2;
    VkCommandPool            cmd_pool       = VK_NULL_HANDLE;
    VkCommandBuffer          cmd_buffers[FRAMES] = {};
    VkSemaphore              image_available[FRAMES] = {};
    VkFence                  in_flight[FRAMES] = {};
    uint32_t                 current_frame  = 0;
    systems::xbox::Nv2aVkRenderer::Capabilities caps;           // NV2A renderer paths (prepare_device)
};

static void check_vk(VkResult r, const char* msg) {
    if (r != VK_SUCCESS) {
        xlog::print(xlog::Level::error, "[vulkan] %s failed: %d\n", msg, (int)r);
    }
}

static bool init_vulkan(VulkanContext& vk, SDL_Window* window) {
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
    const std::vector<const char*> inst_exts =
        xvk::instance_extensions(sdl_exts, sdl_ext_count, inst_info.flags);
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

static bool create_render_pass(VulkanContext& vk) {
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

static bool create_frame_resources(VulkanContext& vk) {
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
        VkSemaphoreCreateInfo si = {};
        si.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        vkCreateSemaphore(vk.device, &si, nullptr, &vk.image_available[i]);
        VkFenceCreateInfo fi = {};
        fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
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
    vkDeviceWaitIdle(vk.device);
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
static bool create_swapchain(VulkanContext& vk, SDL_Window* window) {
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

    vkDeviceWaitIdle(vk.device);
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

static void cleanup_vulkan(VulkanContext& vk) {
    if (vk.device) vkDeviceWaitIdle(vk.device);
    for (uint32_t i = 0; i < VulkanContext::FRAMES; i++) {
        if (vk.in_flight[i])       vkDestroyFence(vk.device, vk.in_flight[i], nullptr);
        if (vk.image_available[i]) vkDestroySemaphore(vk.device, vk.image_available[i], nullptr);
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

// The overlay's activity counters: totals that only grow while one machine
// runs (a new one starts them over; activity_rates takes that as no work).
struct ActivityTotals {
    uint64_t paced_ns = 0, gpu_ns = 0, apu_ns = 0;   // the emulation thread asleep, GPU and APU busy
    uint64_t dvd = 0, hdd_read = 0, hdd_write = 0;   // bytes
};

// Over `secs` of wall time from `a` to `b`: the overlay's shares and MB/s.
static void activity_rates(frontend::UiState& ui, const ActivityTotals& a, const ActivityTotals& b, double secs, bool paused) {
    auto d = [secs](uint64_t x, uint64_t y) { return y > x ? double(y - x) / secs : 0.0; };
    auto share = [](double v) { return float(std::clamp(v, 0.0, 1.0)); };
    ui.cpu_load = paused ? 0.0f : share(1.0 - d(a.paced_ns, b.paced_ns) * 1e-9);
    ui.gpu_load = share(d(a.gpu_ns, b.gpu_ns) * 1e-9);
    ui.apu_load = share(d(a.apu_ns, b.apu_ns) * 1e-9);
    ui.dvd_mbs = float(d(a.dvd, b.dvd) * 1e-6);
    ui.hdd_read_mbs = float(d(a.hdd_read, b.hdd_read) * 1e-6);
    ui.hdd_write_mbs = float(d(a.hdd_write, b.hdd_write) * 1e-6);
}

// --screenshot-ui: copy a swapchain image (after the frame's render pass)
// to a host buffer, then to PNG.
struct UiScreenshot {
    std::string    path;
    int            frames = 10;      // frames to render first
    VkBuffer       buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    bool           recorded = false;
};

static bool record_screenshot(VulkanContext& vk, UiScreenshot& shot, VkCommandBuffer cmd, uint32_t img) {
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

static bool write_screenshot(VulkanContext& vk, UiScreenshot& shot) {
    vkQueueWaitIdle(vk.queue);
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

static void discard_screenshot(VulkanContext& vk, UiScreenshot& shot) {
    if (shot.buffer) vkDestroyBuffer(vk.device, shot.buffer, nullptr);
    if (shot.memory) vkFreeMemory(vk.device, shot.memory, nullptr);
    shot.buffer = VK_NULL_HANDLE;
    shot.memory = VK_NULL_HANDLE;
    shot.recorded = false;
}

// <pref dir>/screenshots/<title>-YYYYMMDD-HHMMSS[-n].png, the folder made
// on demand; "" if it cannot be.
static std::string screenshot_path(const std::string& pref_dir, const std::string& title) {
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
static int vulkan_info() {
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

// ---------------------------------------------------------------------------
// find_data_root — locate the project data/ directory (BIOS, kernels,
// dashboard for the other boot modes).  Walks up from the executable's
// directory until a "data" subfolder is found, then tries `extra` (the
// AppImage's folder, the per-user data folder); falls back to "data".
// ---------------------------------------------------------------------------
static std::string find_data_root(const char* argv0, const std::vector<std::string>& extra) {
    std::string exe_dir;
    if (argv0) {
        exe_dir = argv0;
        size_t sep = exe_dir.find_last_of("/\\");
        if (sep != std::string::npos) exe_dir = exe_dir.substr(0, sep);
        else exe_dir = ".";
    } else {
        exe_dir = ".";
    }

    // A "data" folder with at least one expected file (nboxkrnl.exe or a
    // dashboard), to avoid stale/empty data directories in build folders.
    auto is_valid_data_dir = [](const std::string& path) {
        std::string probe = path + "/nboxkrnl.exe";
        FILE* f = fopen(probe.c_str(), "rb");
        if (f) { fclose(f); return true; }
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(path, ec)) {
            if (!entry.is_directory(ec)) continue;
            if (entry.path().filename().string().starts_with(".")) continue;
            if (std::filesystem::exists(entry.path() / "xboxdash.xbe", ec))
                return true;
        }
        return false;
    };

    std::string dir = exe_dir;
    for (int i = 0; i < 5; ++i) {
        std::string candidate = dir + "/data";
        std::error_code ec;
        if (std::filesystem::is_directory(candidate, ec) && is_valid_data_dir(candidate))
            return candidate;
        size_t sep = dir.find_last_of("/\\");
        if (sep == std::string::npos) break;
        dir = dir.substr(0, sep);
    }
    for (const std::string& candidate : extra) {
        std::error_code ec;
        if (!candidate.empty() && std::filesystem::is_directory(candidate, ec) && is_valid_data_dir(candidate))
            return candidate;
    }
#ifdef __APPLE__
    // Xermu.app is read-only (signed, and possibly run from a translocated
    // copy), and a Finder launch starts in /: the data folder is the
    // per-user one, ~/Library/Application Support/Xermu/Xermu/data.
    if (char* pref = SDL_GetPrefPath("Xermu", "Xermu")) {
        std::string data = std::string(pref) + "data";
        SDL_free(pref);
        std::error_code ec;
        std::filesystem::create_directories(data, ec);
        return data;
    }
#endif
    return "data";
}

static_assert(SDL_GAMEPAD_BUTTON_BACK == frontend::kPadButtonBack &&
              SDL_GAMEPAD_BUTTON_START == frontend::kPadButtonStart, "frontend/input_map.hpp's button indices");

// SDL file dialogs answer through a callback, possibly on another thread.
enum DialogKind { DIALOG_XBE = 1, DIALOG_XISO, DIALOG_FOLDER, DIALOG_EEPROM, DIALOG_EEPROM_KEY, DIALOG_DVD, DIALOG_INSERT,
                  DIALOG_PATCH_ARCHIVE, DIALOG_PATCH_FOLDER, DIALOG_DASHBOARD_FOLDER, DIALOG_DASHBOARD_ARCHIVE,
                  DIALOG_HDD, DIALOG_HDD_DIR, DIALOG_BOOT_FILE };   // + a frontend::BootFileRole: a BIOS start's file
struct DialogResult {
    std::mutex  m;
    int         kind = 0;      // 0: nothing pending
    std::string path;
};
static DialogResult g_dialog;

static void SDLCALL dialog_callback(void* userdata, const char* const* filelist, int /*filter*/) {
    if (filelist && filelist[0]) {
        std::lock_guard<std::mutex> lock(g_dialog.m);
        g_dialog.kind = int(reinterpret_cast<intptr_t>(userdata));
        g_dialog.path = filelist[0];
    }
}

// Host audio (the AudioSink): apply Settings::audio_device / audio_volume /
// audio_muted / audio_output_51.  Called at startup, whenever they change
// and when the platform's devices change (`devices_changed`).  The sink is
// an SDL audio stream on the chosen device (reopened when it or the layout
// changes); volume and mute are host gain only.  The speaker layout is only
// what the device can service: 5.1 needs a device reporting six channels
// (probe) and opening with them, else stereo, and a missing device is the
// system default.  Returns a notice for the user when the settings could not
// be followed ("" otherwise, and for the same notice again).
// XERMU_AUDIO_WAV=<path> writes a file instead, XERMU_AUDIO=0 turns host
// audio off.
static std::unique_ptr<SdlAudioSink> g_audio_sink;
static std::vector<std::unique_ptr<SdlAudioSink>> g_audio_retired;   // freed once emulation stops
static std::string g_audio_device;
static bool g_audio_51 = false;
static SdlAudioSink::Probe g_audio_probe;
static std::string g_audio_notice;                                   // the last notice given
static bool g_audio_in_background = false;                           // the window has no focus / is minimised
static std::string audio_settings_changed(const frontend::Settings& settings, frontend::UiState& ui,
                                          bool devices_changed = false) {
    const char* off = std::getenv("XERMU_AUDIO");
    if (std::getenv("XERMU_AUDIO_WAV") || (off && !strcmp(off, "0"))) {
        systems::xbox::audio_set_surround(settings.audio_output_51);          // a file can take either layout
        ui.audio_device_channels = settings.audio_output_51 ? 6 : 2;
        return "";
    }
    const bool was_found = g_audio_probe.found;
    if (!g_audio_sink || settings.audio_device != g_audio_device || devices_changed)
        g_audio_probe = SdlAudioSink::probe(settings.audio_device);
    const bool want51 = settings.audio_output_51 && g_audio_probe.channels >= 6;
    if (!g_audio_sink || settings.audio_device != g_audio_device || want51 != g_audio_51 ||
        (devices_changed && (!g_audio_sink->ok() || g_audio_probe.found != was_found))) {
        // The emulator may be pushing to the old sink right now: it is
        // retired (muted), not freed, until audio_shutdown.
        g_audio_device = settings.audio_device;
        g_audio_51 = want51;
        auto sink = std::make_unique<SdlAudioSink>(SdlAudioSink::find_device(g_audio_device), 120, g_audio_51);
        systems::xbox::audio_sink_set_default(sink->ok() ? sink.get() : nullptr);
        if (g_audio_sink) {
            g_audio_sink->set_gain(0.0f);
            g_audio_retired.push_back(std::move(g_audio_sink));
        }
        g_audio_sink = std::move(sink);
    }
    g_audio_sink->set_gain(settings.audio_muted ? 0.0f
                                                : settings.audio_volume / 100.0f *
                                                      frontend::background_gain(settings.audio_background, g_audio_in_background));
    const bool is51 = g_audio_sink->ok() && g_audio_sink->host_channels() == 6;
    systems::xbox::audio_set_surround(is51);
    int channels = g_audio_sink->ok() ? int(std::max<uint32_t>(g_audio_probe.channels, 2)) : 0;
    if (want51 && !is51) channels = std::min(channels, 2);           // reported six, would not open with them
    ui.audio_device_channels = channels;
    std::string notice;
    if (!g_audio_sink->ok()) notice = "No audio output: the audio device cannot be opened";
    else if (!g_audio_probe.found)
        notice = "Audio output device \"" + settings.audio_device + "\" not found: playing on the system default";
    if (settings.audio_output_51 && !is51 && g_audio_sink->ok())
        notice += std::string(notice.empty() ? "" : ". ") +
                  "Speakers: this output device has no 5.1 (" + std::to_string(g_audio_probe.channels) +
                  " channels): playing stereo";
    if (notice == g_audio_notice) return "";
    g_audio_notice = notice;
    return notice;
}
// The machine's audio notices (surround_tap.hpp): what Xermu does when the
// title's own output cannot be heard.  Polled by the frontend's loop.
static void audio_machine_notices(frontend::UiState& ui) {
    const uint32_t bits = systems::xbox::audio_notice::take();
    if (!bits) return;
    const bool six = g_audio_sink ? g_audio_sink->ok() && g_audio_sink->host_channels() == 6
                                  : systems::xbox::audio_surround_wanted();
    const char* how = six ? "playing the title's 5.1 mix instead" : "playing the title's 5.1 mix, downmixed to stereo";
    using namespace systems::xbox::audio_notice;
    if (bits & (kTapSurround | kTapDolby))
        ui.notify(std::string("Console audio mode ") + ((bits & kTapDolby) ? "Dolby Digital" : "Surround") +
                  ": the title's encoder needs console data Xermu doesn't have; " + how);
    if (bits & kTapSilent) ui.notify(std::string("The title's audio output stays silent; ") + how);
    if (bits & kSpdifAc3)
        ui.notify("The title sends Dolby Digital over S/PDIF, which Xermu doesn't decode; "
                  "its mix plays instead when available");
}
static void audio_shutdown() {   // after emulation has stopped
    systems::xbox::audio_sink_set_default(nullptr);
    g_audio_sink.reset();
    g_audio_retired.clear();
}

// ---------------------------------------------------------------------------
// Application
// ---------------------------------------------------------------------------

enum class AppState {
    Menu,       // title library
    Starting,   // a title is set up and waits for the renderer's pipelines (start_emu)
    Running,    // emulation active
    Halted,     // guest halted or crashed
};

// SDL's modifier state as hotkey chord bits (frontend/hotkeys.hpp).
static uint8_t key_mods(SDL_Keymod m) {
    uint8_t out = 0;
    if (m & SDL_KMOD_CTRL) out |= frontend::kModCtrl;
    if (m & SDL_KMOD_ALT) out |= frontend::kModAlt;
    if (m & SDL_KMOD_SHIFT) out |= frontend::kModShift;
    if (m & SDL_KMOD_GUI) out |= frontend::kModSuper;
    return out;
}

// How a title was started (for restart).
struct Launch {
    enum class Kind { None, Hle, Auto, Lle, LleKernel, Nboxkrnl } kind = Kind::None;
    systems::xbox::BootConfig cfg;
    // App::last: cfg before the settings were applied (the command line's,
    // the disc swaps'); a restart applies the settings of now on top of it.
    systems::xbox::BootConfig base;
    bool has_base = false;
};

struct App {
    SDL_Window*            window = nullptr;
    frontend::HddConvert   hdd_convert;   // Settings' Convert to qcow2
    VkDevice               device = VK_NULL_HANDLE;
    AppState               state = AppState::Menu;
    systems::xbox::XboxSystem       sys;
    std::unique_ptr<systems::xbox::NboxkrnlState> nbox = std::make_unique<systems::xbox::NboxkrnlState>();
    systems::xbox::BootMode         boot_mode = systems::xbox::BootMode::None;
    systems::xbox::MachineHdd       title_disk;      // a guest kernel's hard disk (boot)
    systems::xbox::EmuThread        emu_thread;  // dedicated emulation thread
    systems::xbox::Nv2aVkRenderer   nv2a_renderer;  // GPU-driven NV2A renderer
    bool                   console_widescreen = false;   // the running console's (boot())
    bool                   gpu_attached = false;   // the machine's RAM is attached to it (start_emu)
    // The emulation thread runs the GPU pusher too (DMA_GET reads): this
    // serialises it and the shared Vulkan queue with the frame loop.
    std::mutex             gpu_lock;
    systems::xbox::PusherSync       pusher_sync;
    std::string            status = "Ready";
    std::vector<std::string> log_lines;
    systems::xbox::BootConfig       detected;   // files found in data/ (other boot modes)
    Launch                 last;
    std::string            title;
    bool                   paused = false;
    bool                   screenshot_requested = false;
    bool                   quit_requested = false;     // the Quit hotkey

    frontend::Settings     settings;
    std::string            settings_path;
    std::string            pref_dir;        // per-user data dir (screenshots/), may be empty
    bool                   settings_dirty = false;
    uint64_t               settings_dirty_ms = 0;
    std::vector<frontend::TitleEntry> library;
    frontend::UiState      ui;
    std::vector<int>       extra_boot_ids;   // per ui.extra_boots
    bool                   device_threads_env = false;
    // Input recording (frontend/input_script.hpp): XERMU_INPUT_RECORD (1, 0
    // or a file) overrides Settings > Emulation > Record controller input.
    bool                   record_env = false;
    std::string            record_env_value;
    frontend::InputRecorder recorder;        // written on the emulation thread
    device::usb::XboxPadInput     rec_posted;       // controller 1 as last posted to it
    uint64_t               rec_base_ticks = 0;   // device time of the machines before a relaunch
    bool                   rec_set_boot_time = false;   // XERMU_BOOT_TIME is ours (a recording's)
    bool record_wanted() const { return record_env ? record_env_value != "0" : settings.record_input; }
    bool                   network_env = false;       // XERMU_NET set: it decides
    std::string            hdd_format_cli, hdd_dir_cli;   // --hdd-format, --hdd-dir: they decide
    bool                   title_updates_env = false; // XERMU_TITLE_UPDATES set: it decides
    uint32_t               title_update_blocks_seen = 0;   // HleFs refusals told about
    frontend::TitleWatch   title_watch;               // a title that shows nothing (watch_title)
    uint64_t               watch_dev_base = 0;        // device clock at the first watch after a boot
    bool                   watch_dev_based = false;
    int                    blocked_relaunches = 0;    // in a row, this session

    // The console's front panel (frontend/media.hpp): the eject and power
    // buttons, and the disc in the drive with its set (Next disc).
    struct FrontPanel : frontend::MediaPort {
        App* app = nullptr;
        bool tray_open() const override;
        void press_eject() override;
        bool insert(const std::string& path, std::string& err) override;
        uint64_t press_taken_ms() const override { return taken_ms.load(std::memory_order_acquire); }
        std::atomic<uint64_t> taken_ms{0};   // guest ms + 1 when the emulation thread took the press
    } panel;
    frontend::MediaControl media;
    frontend::PowerWatch   power;
    frontend::DiscSet      discs;
    std::string            disc_path;        // the disc in the drive ("" none known)

    // The scripted UI test (--ui-script, frontend/ui_script.hpp).
    std::unique_ptr<frontend::UiScript> script;
    std::vector<std::string> script_picks;   // the next file dialogs' answers
    std::string            script_shot_path;     // "shot PATH": the window with the UI, next frame
    bool                   script_shot_done = false;
    std::vector<SDL_JoystickID> script_pads;     // "pad attach": virtual gamepads

    // Input
    frontend::HostKbm      kbm;
    bool                   kbm_allowed = false;
    std::vector<std::string> held_keys;      // --hold-keys
    bool                   mouse_captured = false;
    std::vector<SDL_Gamepad*> gamepads;      // connection order
    frontend::PadMapper    mappers[device::usb::XBOX_PAD_PORTS];
    device::usb::XboxPadInput     pad_out[device::usb::XBOX_PAD_PORTS];
    bool                   port_connected[device::usb::XBOX_PAD_PORTS] = {};
    int                    port_pad[device::usb::XBOX_PAD_PORTS] = {-1, -1, -1, -1};
    uint16_t               rumble_sent[device::usb::XBOX_PAD_PORTS][2] = {};
    uint64_t               rumble_ms[device::usb::XBOX_PAD_PORTS] = {};
    // Gamepads in the UI: after a press the UI acted on (launch, menu
    // closed, binding captured), the guest and ImGui's nav wait until every
    // button is up, so the press does not carry over.
    bool                   pads_wait_release = false;
    bool                   menu_paused = false;      // the controller menu or the settings paused the title
    bool                   ui_over_title = false;    // last frame: the menu, settings or browser were open
    // The library over the running title (F1, "Library"): the title is
    // paused behind it (not during networked play); F1 or Esc goes back to
    // it, a launch replaces it.
    bool                   library_over_title = false;
    frontend::Settings     started_with;             // what the running title started with (boot)
    // Networked play (frontend/netplay.hpp): the NIC has a cable and moved
    // frames in the last 10 s.  update_netplay() each frame; the scripted
    // test can force it (netplay on|off|auto).
    frontend::NetPlayWatch netplay;
    int                    netplay_forced = -1;      // -1 the watch decides, 0 off, 1 on
    bool networked_play() const { return netplay_forced >= 0 ? netplay_forced == 1 : netplay.active(); }
    void update_netplay() {
        bool connected = false;
        uint64_t frames = 0;
        if (state != AppState::Menu && sys.hw && sys.hw->nvnet.backend) {
            // The emulation thread counts them: relaxed reads, a frame late at worst.
            connected = true;
            frames = std::atomic_ref<uint64_t>(sys.hw->nvnet.stat_tx_frames).load(std::memory_order_relaxed) +
                     std::atomic_ref<uint64_t>(sys.hw->nvnet.stat_rx_frames).load(std::memory_order_relaxed);
        }
        const bool was = networked_play();
        netplay.update(connected, frames, SDL_GetTicks());
        const bool now = networked_play();
        if (now != was) log(now ? "[ui] Networked play: the title keeps running behind the menus, Pause is off"
                                : "[ui] Networked play ended");
        // The menus do not hold the title during networked play.
        if (now && (menu_paused || background_paused || pad_paused)) {
            menu_paused = background_paused = pad_paused = false;
            set_paused(false);
        }
    }
    // The window went to the background (no focus, minimised) or came back:
    // offline the title pauses (Settings::pause_in_background) and goes on
    // when it is back, unless something else paused it; the volume follows
    // Settings::audio_background (also in network play).
    bool window_focused = true, window_minimized = false;
    bool background_paused = false;
    void window_state_changed() {
        const bool bg = !window_focused || window_minimized;
        if (bg == g_audio_in_background) return;
        g_audio_in_background = bg;
        if (std::string m = audio_settings_changed(settings, ui); !m.empty()) ui.notify(m);
        if (bg) {
            if (settings.pause_in_background && !networked_play() && state == AppState::Running && !paused) {
                set_paused(true);
                background_paused = true;
                log("[ui] Paused: the window is in the background");
            }
        } else if (background_paused) {
            background_paused = false;
            if (paused && !menu_paused) set_paused(false);
        }
    }
    // Pause / resume asked for by the user (hotkey, menu bar): not during
    // networked play.
    void toggle_pause() {
        if (!paused && networked_play()) {
            ui.notify("Pause is off during network play: the other players' games keep running");
            return;
        }
        if (paused) background_paused = pad_paused = false;   // the user goes on
        set_paused(!paused);
    }
    // The restart confirmation (only with a title: in the library alone
    // there is nothing to restart).
    void ask_restart() {
        if (state == AppState::Menu || last.kind == Launch::Kind::None) return;
        capture_mouse(false);
        ui.confirm_restart = true;
    }
    void show_library() {
        if (state == AppState::Menu) return;
        library_over_title = true;
        capture_mouse(false);
        ui.focus_search = true;
        log("[ui] The library, over the title");
    }
    void back_to_title() {
        library_over_title = false;
        ui.focus_library = false;
    }
    frontend::HoldTrigger  menu_hold;                // Back + Start held: the controller menu
    std::string            home;                     // $HOME (file browser, suggestions)

    void log(const char* msg) {
        log_lines.emplace_back(msg);
        if (log_lines.size() > 500) log_lines.erase(log_lines.begin());
        status = msg;
    }

    void mark_settings() {
        settings_dirty = true;
        settings_dirty_ms = SDL_GetTicks();
    }
    void save_settings() {
        if (settings_path.empty()) return;
        if (!frontend::settings_save(settings_path, settings))
            log(("[ui] cannot write " + settings_path).c_str());
        settings_dirty = false;
    }

    void resolve_recent() {
        ui.recent.clear();
        for (const std::string& p : settings.recent) {
            auto it = std::find_if(library.begin(), library.end(),
                                   [&](const frontend::TitleEntry& e) { return e.path == p; });
            if (it != library.end()) { ui.recent.push_back(*it); continue; }
            // Not in the library: a file on disk is read (its header); one in
            // an archive on disk is named from its path (opening the archive
            // here could decode for long); one that is gone is listed dimmed.
            if (!frontend::path_available(p)) { ui.recent.push_back(frontend::missing_entry(p)); continue; }
            if (!vfs::is_archive_path(p)) { ui.recent.push_back(frontend::make_entry(p)); continue; }
            frontend::TitleEntry e = frontend::missing_entry(p);
            e.available = true;
            ui.recent.push_back(std::move(e));
        }
    }
    // The library folders and recent titles no longer on disk (after each
    // scan): the library offers to remove them.
    void find_stale() {
        ui.stale = {};
        for (const std::string& d : settings.library_dirs)
            if (!frontend::dir_available(d)) ui.stale.dirs.push_back(d);
        for (const frontend::TitleEntry& e : ui.recent)
            if (!e.available) ui.stale.recent.push_back(e.path);
    }
    void remove_stale() {
        auto gone = [](const std::vector<std::string>& list) {
            return [&list](const std::string& x) { return std::find(list.begin(), list.end(), x) != list.end(); };
        };
        auto& dirs = settings.library_dirs;
        dirs.erase(std::remove_if(dirs.begin(), dirs.end(), gone(ui.stale.dirs)), dirs.end());
        auto& recent = settings.recent;
        recent.erase(std::remove_if(recent.begin(), recent.end(), gone(ui.stale.recent)), recent.end());
        mark_settings();
        resolve_recent();
        ui.stale = {};
    }
    // The library is scanned on a thread of its own (archives can take
    // minutes the first time); poll_library_scan() takes its results.  A
    // launch cancels it, and it runs again once the library shows.
    frontend::LibraryScan library_scan;
    uint32_t library_partial_version = 0;
    bool     library_stale = false;   // a scan was cancelled: scan again in the library
    void library_scanned(const char* how) {
        resolve_recent();
        find_stale();
        char msg[128];
        snprintf(msg, sizeof msg, "[ui] %zu titles in %zu library folders%s", library.size(),
                 settings.library_dirs.size(), how);
        log(msg);
    }
    void rescan_library(bool wait = false) {
        library_stale = false;
        if (wait) {   // the scripted UI test: the library as the script starts
            library_scan.cancel();
            library = frontend::scan_library(settings.library_dirs);
            library_scanned("");
            return;
        }
        library_partial_version = 0;
        library_scan.start(settings.library_dirs);
    }
    void cancel_library_scan() {
        if (!library_scan.running()) return;
        library_scan.cancel();
        library_stale = true;
    }
    void poll_library_scan() {
        // The first scan shows the titles outside archives while it opens
        // the archives; a rescan keeps the old list until it is done.
        std::vector<frontend::TitleEntry> got;
        if (library.empty() && library_scan.take_partial(got, library_partial_version) && !got.empty()) {
            library = std::move(got);
            resolve_recent();
        }
        bool cancelled = false;
        if (library_scan.take_result(got, cancelled)) {
            if (!cancelled || got.size() >= library.size()) library = std::move(got);
            library_scanned(cancelled ? " (scan stopped for a title)" : "");
        }
        frontend::ScanProgress* p = library_scan.running() ? library_scan.progress() : nullptr;
        ui.scan.active = p != nullptr;
        if (p) {
            ui.scan.done  = p->done;
            ui.scan.total = p->total;
            ui.scan.found = p->found;
            std::lock_guard<std::mutex> lock(p->m);
            ui.scan.current = p->current;
        }
        if (library_stale && state == AppState::Menu && !library_scan.running()) rescan_library();
    }

    void capture_mouse(bool on) {
        if (on == mouse_captured) return;
        mouse_captured = on;
        SDL_SetWindowRelativeMouseMode(window, on);
        kbm.mouse_buttons = 0;
        kbm.end_frame();
    }

    void stop_rumble() {
        for (SDL_Gamepad* g : gamepads) SDL_RumbleGamepad(g, 0, 0, 0);
        memset(rumble_sent, 0, sizeof rumble_sent);
    }

    // How far the machine got, for the log: emulated seconds against wall
    // seconds since it started running.
    std::chrono::steady_clock::time_point run_started{};
    std::string play_path;   // the running title's path in the play history
    // A title in an archive, after its first start: what the scan could not
    // read without decoding the game (title ID, region, XDK) read now, and
    // kept for the next scans (library.cpp learn_entry).
    void learn_title(const std::string& path) {
        auto it = std::find_if(library.begin(), library.end(), [&](const frontend::TitleEntry& e) { return e.path == path; });
        if (it == library.end() || (it->title_id && it->region) ||
            !(vfs::is_archive_path(path) || vfs::is_archive_extension(vfs::extension(path))))
            return;
        frontend::TitleEntry fresh = frontend::learn_entry(path);
        if (!fresh.valid || !fresh.title_id) return;
        fresh.folder = it->folder;
        *it = std::move(fresh);
    }
    void log_run_time() {
        if (!sys.hw || run_started == std::chrono::steady_clock::time_point{}) return;
        const uint64_t dev = std::atomic_ref<uint64_t>(sys.hw->device_time).load(std::memory_order_relaxed);
        const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - run_started).count();
        if (!play_path.empty()) {   // the library's Play time
            frontend::settings_add_play_time(settings, play_path, uint64_t(wall));
            mark_settings();
        }
        char msg[160];
        snprintf(msg, sizeof msg, "[ui] The title ran %.1f s of emulated time in %.1f s", double(dev) / double(systems::xbox::DEVICE_TICKS_PER_SECOND), wall);
        log(msg);
        xlog::print(xlog::Level::info, "%s\n", msg);
        run_started = {};
    }
    // The recording's guest time in µs (the machines before a relaunch count on).
    uint64_t rec_us() const {
        if (!sys.hw) return 0;
        const uint64_t dev = std::atomic_ref<uint64_t>(sys.hw->device_time).load(std::memory_order_relaxed);
        return (rec_base_ticks + dev) * 1'000'000 / systems::xbox::DEVICE_TICKS_PER_SECOND;
    }
    // A recorded title ended: a "# end: <guest ms> <what>" line closes its recording.
    void end_recording(uint64_t us, const std::string& what) {
        recorder.comment("end: " + frontend::script_format_ms(us) + " " + what);
        recorder.close();
    }
    // Stop the title and drop the emulated machine (back to the library);
    // a relaunch goes on recording.
    // The machine's hard disk (systems::xbox::attach_hdd): cfg.hdd_path, else
    // the persistent retail disk when `retail`, the generated guest-kernel disk
    // otherwise.  False, logged, when the image cannot be used.
    template <typename Log>
    bool attach_hdd(const systems::xbox::BootConfig& cfg, bool retail, Log&& log_fn) {
        std::string err;
        if (systems::xbox::attach_hdd(sys, title_disk, cfg, retail, err)) {
            if (const std::string m = systems::xbox::provide_hdd_dashboard(sys, cfg); !m.empty()) log_fn(m.c_str());
            return true;
        }
        log_fn(("[boot] hard disk image: " + err).c_str());
        return false;
    }
    // ---- BIOS starts: their files (frontend/boot_files.hpp) ----
    // A BIOS start that lacks its BIOS, or the MCPX ROM / 2BL key its BIOS
    // needs, waits: a bounded search (off the UI thread, only while nothing
    // usable is located) offers what it finds, then the guided dialog asks
    // for the rest.  HLE, guest-kernel and Auto starts never get here.
    Launch bios_launch;                                 // the start that waits
    bool   bios_waiting = false;
    bool   bios_searched = false;                       // this start's search ran
    bool   bios_setup_mode = false;                     // opened from Settings: no start
    std::future<frontend::SearchResult> bios_search;
    std::atomic<bool> bios_search_stop{false};
    std::vector<std::pair<int, frontend::BootFile>> bios_found;   // hits to confirm (role, file)

    std::string bios_dir() const {
        return pref_dir.empty() ? std::string() : frontend::path_to_utf8(frontend::path_from_utf8(pref_dir) / "bios");
    }
    std::string& bios_cfg_path(systems::xbox::BootConfig& c, int role) {
        return role == frontend::kBootBios ? c.bios_path : role == frontend::kBootMcpxRom ? c.mcpx_path : c.rc4_key_path;
    }
    std::string& bios_found_setting(int role) {
        return role == frontend::kBootBios ? settings.found_bios : role == frontend::kBootMcpxRom ? settings.found_mcpx
                                                                  : settings.found_key;
    }
    frontend::BootNeeds bios_needs(const systems::xbox::BootConfig& c) const {
        using systems::xbox::KNOWN_IMAGES;
        return frontend::boot_needs(c.bios_path, c.mcpx_path, c.rc4_key_path, KNOWN_IMAGES, std::size(KNOWN_IMAGES));
    }
    // The files a start has: its own, else the per-user BIOS folder's, else
    // the search's cached finds (each only while it exists).
    void bios_fill(systems::xbox::BootConfig& c) {
        std::error_code ec;
        for (int r = 0; r < frontend::kBootRoles; ++r) {
            std::string& p = bios_cfg_path(c, r);
            if (!p.empty()) continue;
            const std::string own = bios_dir().empty() ? "" : bios_dir() + "/" + frontend::boot_role_file(r);
            if (!own.empty() && std::filesystem::is_regular_file(frontend::path_from_utf8(own), ec)) p = own;
            else if (std::filesystem::is_regular_file(frontend::path_from_utf8(bios_found_setting(r)), ec)) p = bios_found_setting(r);
        }
    }
    bool bios_files_ready(const Launch& l) {
        Launch w = l;
        bios_fill(w.cfg);
        const frontend::BootNeeds need = bios_needs(w.cfg);
        if (!need.any()) {
            if (w.cfg.bios_path == l.cfg.bios_path && w.cfg.mcpx_path == l.cfg.mcpx_path &&
                w.cfg.rc4_key_path == l.cfg.rc4_key_path)
                return true;
            bios_waiting = false;
            boot(w);              // with the files filled in
            return false;
        }
        bios_launch = w;
        bios_waiting = true;
        if (!bios_searched && !need.unsupported) {
            bios_start_search(need.bios, need.rom_or_key);
            return false;
        }
        bios_show_dialog();
        return false;
    }
    // Settings' "Set up BIOS files...": the same search and dialog, no start.
    void bios_setup() {
        bios_launch = Launch{};
        bios_launch.cfg = detected;
        bios_fill(bios_launch.cfg);
        bios_waiting = false;
        bios_setup_mode = true;
        const bool no_bios = bios_launch.cfg.bios_path.empty();
        const bool no_rom_key = bios_launch.cfg.mcpx_path.empty() && bios_launch.cfg.rc4_key_path.empty();
        if (no_bios || no_rom_key) bios_start_search(no_bios, no_rom_key);
        else bios_show_dialog();
    }
    void bios_start_search(bool want_bios, bool want_rom_key) {
            bios_searched = true;
            frontend::SearchPlan plan = frontend::search_plan(
                bios_dir(), frontend::host_folders([](const char* n) { return SDL_getenv(n); }),
#ifdef _WIN32
                frontend::kOsWindows
#elif defined(__APPLE__)
                frontend::kOsMac
#else
                frontend::kOsLinux
#endif
            );
            bios_search_stop = false;
            ui.boot_files.searching = true;
            bios_search = std::async(std::launch::async, [this, plan, want_bios, want_rom_key] {
                const bool wants[frontend::kBootRoles] = { want_bios, want_rom_key, want_rom_key };
                using systems::xbox::KNOWN_IMAGES;
                return frontend::search_boot_files(plan, wants, frontend::SearchLimits{}, KNOWN_IMAGES,
                                                   std::size(KNOWN_IMAGES), [this] { return bios_search_stop.load(); });
            });
    }
    // Each frame: the search's end, then its hits one at a time.
    void bios_poll() {
        if (ui.boot_files.searching && bios_search.valid() &&
            bios_search.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            ui.boot_files.searching = false;
            const frontend::SearchResult r = bios_search.get();
            const std::string line = "[boot] BIOS file search: " + std::to_string(r.files_seen) + " entries looked at" +
                                     (r.cut_short ? " (cut short)" : "");
            log(line.c_str());
            xlog::print(xlog::Level::info, "%s\n", line.c_str());
            for (int role = 0; role < frontend::kBootRoles; ++role)
                if (!r.found[role].path.empty()) bios_found.push_back({ role, r.found[role] });
            // An MCPX ROM or a key will do: one is enough.
            if (!r.found[frontend::kBootMcpxRom].path.empty() && !r.found[frontend::kBootKey].path.empty())
                bios_found.erase(std::remove_if(bios_found.begin(), bios_found.end(),
                                                [](const auto& f) { return f.first == frontend::kBootMcpxRom; }),
                                 bios_found.end());
            bios_next_found();
        }
        if (ui.act.boot_found_yes || ui.act.boot_found_no) {
            if (ui.act.boot_found_yes && !bios_found.empty()) bios_use_found(bios_found.front().first, bios_found.front().second.path);
            if (!bios_found.empty()) bios_found.erase(bios_found.begin());
            ui.boot_files.ask.clear();
            bios_next_found();
        }
        if (ui.act.boot_files_pick >= 0) request_pick(DIALOG_BOOT_FILE + ui.act.boot_files_pick);
        if (ui.act.boot_files_start && bios_waiting) { bios_waiting = false; bios_searched = false; boot(bios_launch); }
        if (ui.act.boot_files_cancel) { bios_waiting = false; bios_searched = false; bios_setup_mode = false; }
    }
    void bios_next_found() {
        while (!bios_found.empty()) {
            const auto& [role, f] = bios_found.front();
            if (settings.use_found_bios_files) {
                log((std::string("[boot] Using the ") + frontend::boot_role_name(role) + " found at " + f.path).c_str());
                bios_use_found(role, f.path);
                bios_found.erase(bios_found.begin());
                continue;
            }
            ui.boot_files.ask = std::string(f.name ? f.name : frontend::boot_role_name(role)) + " at " + f.path;
            return;
        }
        if (bios_setup_mode) { bios_show_dialog(); return; }
        if (!bios_waiting) return;
        // Every hit answered: start, or ask for the rest.
        if (bios_needs(bios_launch.cfg).any()) bios_show_dialog();
        else { bios_waiting = false; bios_searched = false; boot(bios_launch); }
    }
    void bios_use_found(int role, const std::string& path) {
        bios_cfg_path(bios_launch.cfg, role) = path;
        bios_found_setting(role) = path;   // cached: no search while it exists
        save_settings();
    }
    // The guided dialog, with what the start has and lacks.
    void bios_show_dialog() {
        using systems::xbox::KNOWN_IMAGES;
        const frontend::BootNeeds need = bios_needs(bios_launch.cfg);
        frontend::UiState::BootFilesView& v = ui.boot_files;
        for (int r = 0; r < frontend::kBootRoles; ++r) {
            const std::string& p = bios_cfg_path(bios_launch.cfg, r);
            const systems::xbox::KnownImage* k =
                p.empty() ? nullptr : frontend::identify_boot_file(p, KNOWN_IMAGES, std::size(KNOWN_IMAGES));
            v.role_name[r] = frontend::boot_role_name(r);
            const bool lacking = bios_setup_mode ? p.empty() : r == frontend::kBootBios ? need.bios : need.rom_or_key;
            v.missing[r] = lacking;
            v.status[r] = !p.empty() ? (k ? k->name : "a file Xermu does not know")
                        : bios_setup_mode ? "not set"
                        : lacking ? (r == frontend::kBootBios ? "missing" : "missing (this or the other)")
                                  : "not needed";
        }
        v.unsupported = need.unsupported ? need.unsupported : "";
        v.can_start = !need.any();
        v.setup = bios_setup_mode;
        v.open = true;
        xlog::print(xlog::Level::info, "[boot] Asking for the BIOS start's files\n");
    }
    // A file chosen in the dialog: known (or a BIOS, which may be an open
    // one), then copied into the per-user BIOS folder.
    void bios_file_chosen(int role, const std::string& path) {
        using systems::xbox::KNOWN_IMAGES;
        const systems::xbox::KnownImage* k = frontend::identify_boot_file(path, KNOWN_IMAGES, std::size(KNOWN_IMAGES));
        bool supported = true;
        const int kind_role = k ? frontend::boot_kind_role(k->kind, &supported) : -1;
        if (k && kind_role >= 0 && !supported) {
            ui.notify(std::string(k->name) + " is not supported yet");
        } else if (role != frontend::kBootBios && kind_role != role) {
            ui.notify(std::string("That file is not the ") + frontend::boot_role_name(role));
        } else {
            std::string err;
            const std::string dst = bios_dir().empty() ? path : bios_dir() + "/" + frontend::boot_role_file(role);
            if (bios_dir().empty() || frontend::adopt_boot_file(path, bios_dir(), role, err))
                bios_cfg_path(bios_launch.cfg, role) = dst;
            else
                ui.notify(err);
        }
        if (bios_waiting || bios_setup_mode) bios_show_dialog();
    }

    void stop_title(bool relaunch = false) {
        if (!relaunch) end_recording(rec_us(), "no picture");   // ended without its last picture
        log_run_time();
        ui.alerts.clear();
        alert_parked_seen = alert_misses_seen = 0;
        library_over_title = false;
        netplay.reset();   // the next machine's frame count starts over
        background_paused = pad_paused = false;
        capture_mouse(false);
        menu_paused = false;
        pads_wait_release = true;   // the press that got here stays out of the next title
        emu_thread.stop();
        pusher_sync.lag_stop();   // (the render thread, before the RAM goes)
        if (sys.hw || sys.exec->ram) {
            vkDeviceWaitIdle(device);
            nv2a_renderer.attach_guest_ram(nullptr, 0);   // detach before the RAM goes
        }
        gpu_attached = false;
        sys.shutdown();
        // Nothing of this machine outlives it (doc/design/cpu-jit.md, "Machine
        // lifetime"): the renderer was reset above; the pusher hook pointed
        // into the machine; the audio sink drops what the machine queued.
        pusher_sync = systems::xbox::PusherSync();
        if (g_audio_sink) g_audio_sink->reset();
        sys = systems::xbox::XboxSystem();
        title_disk.disk.reset();   // after the machine that read it
        title_disk.file.close();
        title_disk.generated = systems::xbox::XkernelDisk();
        nbox = std::make_unique<systems::xbox::NboxkrnlState>();
        boot_mode = systems::xbox::BootMode::None;
        state = AppState::Menu;
        stop_rumble();
        for (auto& m : mappers) m.reset();
        for (bool& c : port_connected) c = false;
        paused = false;
        media.reset();
        power.reset();
        discs = frontend::DiscSet{};
        ui.power_no_answer = false;
        ui.focus_search = true;
        SDL_SetWindowTitle(window, "Xermu " XERMU_VERSION);
    }

    // Settings that apply when the machine is created (XERMU_DEVICE_THREADS
    // in the environment overrides the device-threads setting).
    void apply_system_settings(systems::xbox::BootConfig& cfg) const {
        // During networked play the fairness-locked settings are at their
        // fair values (settings_class.hpp).
        const frontend::Settings settings = networked_play() ? frontend::fair_settings(this->settings) : this->settings;
        if (!device_threads_env) cfg.options.device_threads = settings.device_threads;
        if (record_wanted()) cfg.options.device_threads = false;   // deterministic: a replay reaches the same point
        if (!network_env)
            cfg.options.network = settings.network_nat ? systems::xbox::NetworkMode::Nat : systems::xbox::NetworkMode::Off;
        if (!title_updates_env)
            cfg.title_updates = settings.title_updates_allow ? xbe::TitleUpdatePolicy::Allow
                                                             : xbe::TitleUpdatePolicy::Block;
        cfg.eeprom_path = settings.eeprom_path;
        if (cfg.hdd_path.empty()) cfg.hdd_path = settings.hdd_image;   // --hdd wins
        cfg.hdd_raw = hdd_format_cli.empty() ? settings.hdd_raw : hdd_format_cli == "raw";
        cfg.hdd_dir = hdd_dir_cli.empty() ? settings.hdd_dir : hdd_dir_cli;
        if (cfg.dashboards.empty()) {   // --dashboard wins
            cfg.dashboards = settings.dashboards;
            cfg.dashboard_choice = settings.dashboard;
        }
        cfg.eeprom_key_path = settings.eeprom_key_path;
        cfg.audio_mode = settings.audio_mode;
        cfg.region_follow_title = settings.region_follow_title;
        cfg.language = frontend::kLanguages[std::max(frontend::language_index(settings.language), 0)].value;
        // Video modes (EEPROM VideoFlags): a dashboard's saved choice wins
        // unless the override is on (load_eeprom; guest kernels read the
        // same EEPROM).
        cfg.video_flags = frontend::video_flags_to_apply(settings.video_modes, settings.video_override);
        cfg.video_flags_override = settings.video_override;
        // The video standard (Auto: the imported EEPROM's, else NTSC-M).
        if (!systems::xbox::video_standard_from_name(settings.video_standard.c_str(), cfg.options.video_standard))
            cfg.options.video_standard = systems::xbox::VideoStandard::Auto;
        cfg.options.pal60 = settings.pal60;
        // Fast disc loading: instant IDE timing, never with the network on
        // (online fairness; xbox_setup forces accurate then as well).
        if (cfg.options.network != systems::xbox::NetworkMode::Off) cfg.options.ide_timing = systems::xbox::IdeTiming::Accurate;
        else if (settings.fast_disc) cfg.options.ide_timing = systems::xbox::IdeTiming::Instant;
        if (cfg.dvd_path.empty()) cfg.dvd_path = settings.dvd_path;   // --dvd wins
        if (frontend::ram_size_supported(settings.ram_mb))
            cfg.options.ram_size = uint32_t(settings.ram_mb) << 20;
        {   // the AV pack in the port (the kernel reads it when it starts)
            const int pack = frontend::av_pack_index(settings.av_pack);
            cfg.options.av_pack = frontend::kAvPacks[pack < 0 ? 0 : pack].smc;
        }
        if (!systems::xbox::parse_board(settings.board.c_str(), cfg.board)) cfg.board = systems::xbox::Board::Auto;
        cfg.options.video_encoder_custom = settings.video_encoder != "board";
        cfg.options.video_encoder = settings.video_encoder == "focus"      ? systems::xbox::VideoEncoder::Focus
                                    : settings.video_encoder == "xcalibur" ? systems::xbox::VideoEncoder::Xcalibur
                                                                           : systems::xbox::VideoEncoder::Conexant;
    }

    // Start the machine set up by boot(): at once when the renderer's
    // pipelines are built, else (a cold driver shader cache) the title
    // waits in AppState::Starting with a progress bar, and the main loop
    // calls this again once they are (or stops the title if one failed).
    void start_emu() {
        if (state != AppState::Starting) gpu_attached = false;
        if (nv2a_renderer.device && sys.hw) {
            // The RAM first: a mirror needs the GLSL parser, whose pipeline
            // build then starts (and is waited for with the others).
#ifdef _WIN32
            const int ram_fd = -1;
            void* const ram_section = sys.exec->fastmem_window.section;   // zero-copy import
#else
            const int ram_fd = sys.exec->fastmem_window.memfd;   // zero-copy import
            void* const ram_section = nullptr;
#endif
            if (state != AppState::Starting) {
                // The push buffer parser setting applies per title.
                if (!nv2a_renderer.pusher_mode_env)
                    systems::xbox::Nv2aVkRenderer::pusher_mode_from_name(settings.pusher.c_str(), nv2a_renderer.pusher_mode);
                gpu_attached = nv2a_renderer.attach_guest_ram(sys.exec->phys, sys.hw->ram_size, ram_fd, ram_section);
                if (gpu_attached) nv2a_renderer.set_ram_watch(systems::xbox::Nv2aTexCache::ram_watch_of(*sys.exec));
                if (gpu_attached && !nv2a_renderer.pipelines_ready()) {
                    log("[ui] Waiting for the GPU shaders to compile");
                    state = AppState::Starting;
                    return;
                }
            }
            if (gpu_attached && !nv2a_renderer.wait_pipelines()) {
                ui.error("The title could not be started",
                         "The graphics driver failed to compile the GPU shaders (see the log).");
                stop_title();
                return;
            }
        }
        state = AppState::Running;
        run_started = std::chrono::steady_clock::now();
        // Controller ports as routed now (before the guest enumerates USB).
        const int npads = int(gamepads.size());
        for (int p = 0; p < device::usb::XBOX_PAD_PORTS; ++p) {
            const frontend::PortRoute r = frontend::route_port(settings.ports[size_t(p)], p, npads);
            systems::xbox::xbox_pad_set_connected(sys.hw, p, r.connected);
            port_connected[p] = r.connected;
        }
        // The GPU renderer's pusher becomes the push buffer's only consumer.
        if (gpu_attached) {
            sys.hw->nv2a.gpu_pusher = true;
            pusher_sync.install(nv2a_renderer, sys.hw->nv2a, &gpu_lock);
            pusher_sync.end_slice_user = sys.exec.get();
            pusher_sync.end_slice = [](void* u) { static_cast<Executor*>(u)->request_exit(); };
            pusher_sync.install_write_flush(*sys.exec);
            pusher_sync.install_lag(sys.hw->events, &sys.hw->device_time);   // (XERMU_GPU_MODEL=sync: off)
        }
        // A read waiting for an archive member's decoding ends at a stop.
        vfs::set_wait_abort([this] { return emu_thread.stopping(); });
        emu_thread.start(&sys, nbox.get(), boot_mode);
    }

    // Run `fn` on the emulation thread between time slices.  A guest
    // kernel's slice can last long while the guest idles (HLT fast-forward
    // advances the device clock inside it), so the slice is ended at once:
    // a button press or a disc swap then reaches the machine without delay.
    void post(std::function<void(systems::xbox::XboxSystem&)> fn) {
        emu_thread.post(std::move(fn));
        end_guest_slice();
    }
    void end_guest_slice() {
        if (boot_mode != systems::xbox::BootMode::Hle && boot_mode != systems::xbox::BootMode::None && sys.exec) sys.exec->request_exit();
    }

    // The Display settings to the renderer's presentation (host-only; at
    // once).  Authentic picks NTSC or PAL looks by the video standard
    // (NTSC until the video standard setting exists).  The Auto aspect of
    // SD modes follows the console's widescreen setting (console_widescreen).
    void apply_display() {
        const bool pal = sys.hw && sys.hw->video_standard == systems::xbox::VideoStandard::PalI;
        nv2a_renderer.set_present_params(systems::xbox::present_params_for(settings.display_preset, settings.display_custom, pal),
                                         console_widescreen);
    }

    void set_paused(bool on) {
        if (state != AppState::Running || on == paused) return;
        paused = on;
        if (on) { emu_thread.pause(); capture_mouse(false); stop_rumble(); }
        else emu_thread.resume();
        log(on ? "[ui] Paused" : "[ui] Resumed");
    }

    // `relaunch`: the title rebooted into another image (l.cfg is complete,
    // settings applied); `last` stays what the user started.
    bool boot(const Launch& l, bool relaunch = false) {
        if (l.kind == Launch::Kind::Lle && !relaunch && !bios_files_ready(l)) return false;   // asks first
        cancel_library_scan();   // the title's disc reads come first
        // A relaunch goes on recording: its guest time counts on from the
        // machine before (as xermu_capture counts it).
        const uint64_t rec_ticks = relaunch && sys.hw ? rec_base_ticks + sys.hw->device_time : 0;
        stop_title(relaunch);
        rec_base_ticks = rec_ticks;
        rec_posted = device::usb::XboxPadInput{};
        if (!relaunch) {
            // A recording's boot time is fixed (XERMU_BOOT_TIME) and in its header.
            if (rec_set_boot_time || (record_wanted() && !getenv("XERMU_BOOT_TIME"))) {
                rec_set_boot_time = record_wanted();
                set_env("XERMU_BOOT_TIME", rec_set_boot_time ? std::to_string(time(nullptr)).c_str() : nullptr);
            }
        }
        const size_t first_line = log_lines.size();
        // A restart starts from the launch's own configuration, so settings
        // changed since (DVD drive, fast disc loading, ...) take effect.
        const systems::xbox::BootConfig base = l.has_base ? l.base : l.cfg;
        systems::xbox::BootConfig cfg = relaunch ? l.cfg : base;
        if (!relaunch) {
            apply_system_settings(cfg);
            blocked_relaunches = 0;
        }
        title_update_blocks_seen = 0;
        // Boot messages also go to the log file / console, when on.
        auto log_fn = [&](const char* msg) { log(msg); xlog::print(xlog::Level::info, "%s\n", msg); };
        bool ok = false;
        switch (l.kind) {
        case Launch::Kind::None: break;
        case Launch::Kind::Hle:
            ok = systems::xbox::boot_hle(sys, cfg, log_fn);
            boot_mode = systems::xbox::BootMode::Hle;
            break;
        case Launch::Kind::Auto:
            boot_mode = systems::xbox::auto_boot(sys, cfg, *nbox, log_fn);
            ok = boot_mode != systems::xbox::BootMode::None;
            break;
        case Launch::Kind::Lle:
            ok = systems::xbox::boot_lle(sys, cfg, log_fn) && attach_hdd(cfg, true, log_fn);
            boot_mode = systems::xbox::BootMode::Lle;
            break;
        case Launch::Kind::LleKernel:
            ok = systems::xbox::boot_xkernel(sys, cfg, log_fn);
            boot_mode = systems::xbox::BootMode::LleKernel;
            // The user's disk image, else a formatted hard disk for the
            // title's drives (E:, the caches), as xermu_capture gives it.
            ok = ok && attach_hdd(cfg, false, log_fn);
            break;
        case Launch::Kind::Nboxkrnl:
            cfg.kernel_path = cfg.nboxkrnl_path;   // boot_nboxkrnl_system loads kernel_path
            ok = systems::xbox::boot_nboxkrnl_system(sys, cfg, *nbox, log_fn);
            boot_mode = systems::xbox::BootMode::Nboxkrnl;
            break;
        }
        if (!ok) {
            // What the boot path logged says why: show its last lines.
            std::string why;
            const size_t from = std::max(std::min(first_line, log_lines.size()),
                                         log_lines.size() > 8 ? log_lines.size() - 8 : size_t(0));
            for (size_t i = from; i < log_lines.size(); ++i) why += log_lines[i] + "\n";
            if (why.empty()) why = "No details were logged.\n";
            const std::string& file = !cfg.xbe_path.empty()  ? cfg.xbe_path
                                      : !cfg.xiso_path.empty() ? cfg.xiso_path
                                      : !cfg.bios_path.empty() ? cfg.bios_path : cfg.kernel_path;
            if (!file.empty()) why = "File: " + file + "\n\n" + why;
            log("[ui] Boot failed (see the log)");
            ui.error("The title could not be started", why);
            stop_title();
            return false;
        }
        if (!relaunch) {
            last = l;
            last.cfg = cfg;   // with the settings it started with (relaunches keep them)
            last.base = base;
            last.has_base = true;
            started_with = settings;   // Restart settings changed from these are pending
        }
        // A modified XBE (patched code) goes online only with a warning:
        // other players run the original (online_session.hpp).
        ui.modified_xbe = false;
        ui.modified_xbe_detail.clear();
        if (l.kind != Launch::Kind::Lle && !cfg.xbe_path.empty() && cfg.xiso_path.empty()) {
            const xbe::XbeIntegrity integrity = xbe::check_xbe_integrity(cfg.xbe_path);
            ui.modified_xbe = integrity.modified;
            ui.modified_xbe_detail = integrity.detail;
            if (integrity.modified && cfg.options.network != systems::xbox::NetworkMode::Off) {
                log(("[ui] Going online with a modified XBE (" + integrity.detail +
                     "): other players run the original game").c_str());
                ui.notify("Modified XBE online: other players may see it misbehave");
            }
        }
        // The disc in the drive and its set (Next disc): under HLE the XISO
        // or the title's folder (D:), else the drive's image.
        disc_path = boot_mode != systems::xbox::BootMode::Hle ? cfg.dvd_path
                    : !cfg.xiso_path.empty()     ? cfg.xiso_path
                    : !cfg.media_dir.empty()     ? cfg.media_dir
                    : cfg.xbe_path.empty()       ? std::string()
                    : frontend::path_to_utf8(frontend::path_from_utf8(cfg.xbe_path).parent_path());
        discs.reset(disc_path);
        if (!discs.empty()) log(("[ui] Disc set: " + discs.label() + ", " + std::to_string(discs.discs.size()) + " discs").c_str());
        // The console's widescreen setting as the title starts with it (the
        // EEPROM's VideoFlags, after the Video modes setting): the Auto
        // display aspect of SD modes.
        {
            uint32_t vf = 0;
            if (boot_mode == systems::xbox::BootMode::Hle && !sys.eeprom.imported) vf = sys.hle_heap.video_flags;
            else if (boot_mode == systems::xbox::BootMode::Hle) memcpy(&vf, sys.eeprom.raw + systems::xbox::XboxEeprom::USER + 0x34, 4);
            else if (sys.hw) memcpy(&vf, sys.hw->smbus.eeprom.data + systems::xbox::XboxEeprom::USER + 0x34, 4);
            console_widescreen = ((vf >> 16) & uint32_t(frontend::kVideoFlagWidescreen)) != 0;
        }
        start_emu();
        apply_display();   // Authentic's NTSC / PAL look follows the standard in effect
        title.clear();
        if (!sys.xbe_info.title.empty()) title = sys.xbe_info.title;
        else if (!cfg.xbe_path.empty()) title = frontend::make_entry(cfg.xbe_path).title;
        else if (!cfg.xiso_path.empty()) title = frontend::make_entry(cfg.xiso_path).title;
        else title = l.kind == Launch::Kind::Lle ? "BIOS" : "Xbox";
        // Recent: an XBE, or an XISO booted directly.
        const std::string recent_path = l.cfg.xiso_path.empty() ? l.cfg.xbe_path
                                        : l.cfg.xbe_path.empty() ? l.cfg.xiso_path : std::string();
        if (!relaunch && !recent_path.empty()) {
            frontend::settings_add_recent(settings, recent_path);
            frontend::settings_played(settings, recent_path, int64_t(std::time(nullptr)));
            play_path = recent_path;
            learn_title(recent_path);
            resolve_recent();
            save_settings();
        }
        if (!relaunch && record_wanted()) start_recording(cfg);
        std::string caption = "Xermu \xe2\x80\x94 " + title;
        if (recorder.on()) caption += " \xe2\x80\x94 recording input (deterministic)";
        SDL_SetWindowTitle(window, caption.c_str());
        log(("[ui] Started " + title).c_str());
        ui.show_settings = false;
        // Fullscreen: the title starts as after a click into it (mouse
        // captured, so the menu bar is hidden).
        if (!relaunch && (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN)) capture_mouse(true);
        // Under HLE the XBE's folder (or media_dir) is D: unless an XISO is.
        {
            const bool folder_is_d = boot_mode == systems::xbox::BootMode::Hle && cfg.xiso_path.empty() && !cfg.xbe_path.empty();
            const std::filesystem::path d = !cfg.media_dir.empty() ? frontend::path_from_utf8(cfg.media_dir)
                                                                   : frontend::path_from_utf8(cfg.xbe_path).parent_path();
            title_watch.reset(folder_is_d, folder_is_d && frontend::folder_has_only_xbes(d));
            watch_dev_based = false;
        }
        return true;
    }

    static void set_env(const char* name, const char* value) {
#ifdef _WIN32
        _putenv_s(name, value ? value : "");
#else
        if (value) setenv(name, value, 1);
        else unsetenv(name);
#endif
    }

    // The xermu_capture options for the settings' video modes ("" with none).
    static std::string video_modes_args(const frontend::Settings& s) {
        std::string a = s.video_modes ? " --video-modes '" + frontend::video_modes_list(s.video_modes) + "'" : std::string();
        return s.video_override ? a + " --video-override" : a;
    }

    // Controller 1's input from now on to a new script (frontend/input_script.hpp):
    // XERMU_INPUT_RECORD's file, else perf/input/<title>.txt in the data
    // folder; a number added rather than a file overwritten.
    void start_recording(const systems::xbox::BootConfig& cfg) {
        const std::string launched = !cfg.xiso_path.empty() ? cfg.xiso_path : cfg.xbe_path;
        std::string stem;
        if (record_env && record_env_value != "1") {
            stem = record_env_value;
            if (stem.size() > 4 && stem.compare(stem.size() - 4, 4, ".txt") == 0) stem.resize(stem.size() - 4);
        } else {
            std::error_code ec;
            std::filesystem::create_directories(frontend::path_from_utf8(frontend::input_record_dir()), ec);
            stem = frontend::input_record_dir() + "/" + frontend::input_record_name(launched);
        }
        const std::string path = frontend::input_record_unused_path(stem);
        char date[32];
        const time_t now = time(nullptr);
        strftime(date, sizeof date, "%Y-%m-%d %H:%M:%S", localtime(&now));
        const char* boot_time = getenv("XERMU_BOOT_TIME");
        const char* gpu_model = getenv("XERMU_GPU_MODEL");
        const char* ide = sys.hw && sys.hw->ide_timing == systems::xbox::IdeTiming::Instant ? "instant" : "accurate";
        const std::string pusher = systems::xbox::Nv2aVkRenderer::pusher_mode_name(nv2a_renderer.pusher_mode);
        std::string h = "# Xermu input recording: controller 1, T:B=V from guest ms T on (frontend/input_script.hpp)\n";
        h += "# title: " + title + " (" + launched + ")\n";
        h += std::string("# xermu: ") + XERMU_VERSION + ", recorded " + date + "\n";
        const std::string ram = std::to_string(sys.hw ? sys.hw->ram_size >> 20 : 64);
        const std::string av = settings.av_pack == "rf" ? "rfu" : settings.av_pack;
        const std::string& board = settings.board;   // (auto resolves the same again)
        h += std::string("# settings: device threads off, GPU model ") + (gpu_model ? gpu_model : "sync") +
             ", pusher " + pusher + ", IDE timing " + ide + ", RAM " + ram + " MB, AV pack " + av +
             ", video standard " + settings.video_standard + ", boot time " + (boot_time ? boot_time : "host") + "\n";
        h += std::string("# replay: XERMU_DEVICE_THREADS=0 XERMU_BOOT_TIME=") + (boot_time ? boot_time : "") +
             (gpu_model ? std::string(" XERMU_GPU_MODEL=") + gpu_model : std::string()) + " XERMU_PUSHER=" + pusher +
             " xermu_capture --step-size 4000000 --ide-timing " + ide + " --ram " + ram + " --board " + board + " --av-pack " + av +
             " --video-standard " + settings.video_standard + video_modes_args(settings) + " --input-script <this file> '" +
             launched + "'\n";
        if (!recorder.open(path, h)) {
            ui.notify("Cannot record input to " + path);
            log(("[ui] Cannot record input to " + path).c_str());
            return;
        }
        ui.notify("Recording controller 1 to " + path + " (device threads off)");
        log(("[ui] Recording controller 1 to " + path + " (device threads off, deterministic)").c_str());
    }

    // A running title that shows nothing, or can't find its data on D:
    // (frontend/title_watch.hpp): tell the user once a boot.  A few relaxed
    // loads a frame on the UI thread; nothing on the emulation side.
    void watch_title() {
        if (!sys.hw || paused) return;
        systems::xbox::XboxHardware& hw = *sys.hw;
        const uint64_t dev = std::atomic_ref<uint64_t>(hw.device_time).load(std::memory_order_relaxed);
        if (!watch_dev_based || dev < watch_dev_base) { watch_dev_base = dev; watch_dev_based = true; }
        const double secs = double(dev - watch_dev_base) / double(systems::xbox::DEVICE_TICKS_PER_SECOND);
        const uint32_t frames = std::atomic_ref<uint32_t>(hw.nv2a.diag_scanouts).load(std::memory_order_relaxed) +
                                std::atomic_ref<uint32_t>(hw.nv2a.diag_overlay_frames).load(std::memory_order_relaxed);
        const uint32_t misses = boot_mode == systems::xbox::BootMode::Hle ? sys.hle_heap.fs.dvd_misses() : 0;
        alert_title(secs, misses);
        switch (title_watch.check(secs, frames, misses)) {
        case frontend::TitleWatch::Notice::None: break;
        case frontend::TitleWatch::Notice::MissingData: {
            const std::string first = sys.hle_heap.fs.first_dvd_miss();
            xlog::print(xlog::Level::warning, "[ui] %s can't find its data: %s and %u other file(s) missing on D:%s\n",
                        title.empty() ? "The title" : title.c_str(), first.c_str(), misses - 1,
                        title_watch.lone_xbe ? " (its folder holds only .xbe files)" : "");
            log(("[ui] Missing on D: " + first).c_str());
            ui.notify("The title can't find " + first + ": load its complete folder or its XISO");
            break;
        }
        case frontend::TitleWatch::Notice::NoPicture: {
            char msg[160];
            snprintf(msg, sizeof msg, "No picture after %.0f s of emulated time: the log may say why",
                     frontend::TitleWatch::kNoPictureSeconds);
            xlog::print(xlog::Level::warning, "[ui] %s: %s (%u scanout/overlay frames)\n",
                        title.empty() ? "The title" : title.c_str(), msg, frames);
            log((std::string("[ui] ") + msg).c_str());
            ui.notify(msg);
            break;
        }
        }
    }

    // What Xermu saw of a title that stopped (frontend/stop_reason.hpp):
    // the files it could not find on D: (its folder as D:), its XBE's
    // digests, how it asked the firmware to stop (HLE), the log file.
    frontend::StopFacts stop_facts() {
        frontend::StopFacts f;
        f.title = title;
        f.eip = emu_thread.halt_eip();
        f.eax = emu_thread.halt_eax();
        f.modified_xbe = ui.modified_xbe;
        f.modified_detail = ui.modified_xbe_detail;
        f.log_path = ui.log_file_path;
        if (boot_mode == systems::xbox::BootMode::Hle) {
            f.firmware_return = sys.hle_heap.relaunch.firmware_return;
            f.failed_opens = sys.hle_heap.fs.recent_failed_opens();
            if (!sys.hle_heap.xbe_digest_failure.empty()) {   // also an XBE in an image or archive
                f.modified_xbe = true;
                f.modified_detail = sys.hle_heap.xbe_digest_failure;
            }
            if ((f.unhandled = sys.hle_heap.seh_parked.fatal.load(std::memory_order_acquire))) {
                const xbe::SehParked::Stop st = sys.hle_heap.seh_parked.first();
                f.exception_code = st.code;
                f.exception_address = st.address;
            }
            if (title_watch.folder_is_d && (f.missing_files = sys.hle_heap.fs.dvd_misses()))
                f.first_missing = sys.hle_heap.fs.first_dvd_miss();
        }
        return f;
    }
    void show_stop(const frontend::StopFacts& f) {
        if (f.missing_files) {
            xlog::print(xlog::Level::warning, "[ui] stopped after %u missing file(s) on D:, first %s\n",
                        f.missing_files, f.first_missing.c_str());
            title_watch.told_missing = title_watch.told_no_picture = true;
        }
        const frontend::StopMessage m = frontend::explain_stop(f);
        std::string flat = m.text;
        for (size_t i; (i = flat.find("\n\n")) != std::string::npos;) flat.replace(i, 2, " | ");
        log(("[ui] " + m.title + ": " + flat).c_str());
        xlog::print(xlog::Level::warning, "[ui] %s: %s\n", m.title.c_str(), flat.c_str());
        ui.error(m.title, m.text);
    }

    // One-line alerts while the title runs (frontend/stop_reason.hpp): a
    // title thread that stopped on what nothing handled (HLE), and, once
    // it has run a while, files it could not open on D:.  What happened
    // only, no guessed cause; dismissible.
    static constexpr double kMissAlertSeconds = 20.0;
    uint32_t alert_parked_seen = 0, alert_misses_seen = 0;
    void alert_title(double secs, uint32_t misses) {
        if (boot_mode != systems::xbox::BootMode::Hle) return;
        const uint32_t parked = sys.hle_heap.seh_parked.count.load(std::memory_order_acquire);
        if (parked > alert_parked_seen) {
            const xbe::SehParked::Stop st = sys.hle_heap.seh_parked.first();
            const std::string line = frontend::parked_thread_line(st.what, st.code, st.address, parked - 1);
            if (alert_parked_seen == 0) {
                log(("[ui] " + line).c_str());
                xlog::print(xlog::Level::warning, "[ui] %s\n", line.c_str());
            }
            ui.alert("thread", line);
            alert_parked_seen = parked;
        }
        if (misses > alert_misses_seen && secs >= kMissAlertSeconds) {
            const std::string line = frontend::missing_files_line(sys.hle_heap.fs.first_dvd_miss(), misses);
            if (alert_misses_seen == 0) {
                log(("[ui] " + line).c_str());
                xlog::print(xlog::Level::warning, "[ui] %s\n", line.c_str());
            }
            ui.alert("missing", line);
            alert_misses_seen = misses;
        }
    }

    // The halted title asked for another image (HalReturnToFirmware with a
    // launch path).  The session is what the user started.
    void relaunch() {
        if (last.kind != Launch::Kind::Hle && last.kind != Launch::Kind::Auto) return;
        // A quick reboot keeps the pages the title persisted and its saved
        // frame buffer (the next title's loading screen), and any reboot the
        // EEPROM's user settings; nothing else.
        systems::xbox::RelaunchPlan plan = systems::xbox::plan_relaunch_carrying(sys.hle_heap, *sys.exec, last.cfg, sys.hw->board);
        sys.hle_heap.relaunch.pending = false;
        log(plan.message.c_str());
        if (!plan.ok) {
            state = AppState::Halted;
            capture_mouse(false);
            frontend::StopFacts f = stop_facts();
            f.kind = frontend::StopFacts::Kind::LaunchMissing;
            f.launch_target = xbe::launch_path_to_nt(sys.hle_heap.relaunch.raw_launch_path());
            show_stop(f);
            return;
        }
        if (plan.blocked) {
            // The disc image may ask again: stop going round.
            if (++blocked_relaunches > 3) {
                log("[ui] The title keeps relaunching into its update: stopped");
                state = AppState::Halted;
                capture_mouse(false);
                ui.error("The title could not restart",
                         "It keeps relaunching into a title update, which is blocked "
                         "(Settings > Patches > Title updates).");
                return;
            }
            ui.notify("Title update blocked: started the disc version");
        } else {
            blocked_relaunches = 0;
        }
        Launch l = last;
        l.kind = Launch::Kind::Hle;
        l.cfg = plan.cfg;
        boot(l, true);
    }

    // An EEPROM dump (or its key) chosen or dropped: set it and say what it is.
    void set_eeprom(const std::string& path, bool key) {
        (key ? settings.eeprom_key_path : settings.eeprom_path) = path;
        save_settings();
        const frontend::EepromSummary e = frontend::describe_eeprom(settings.eeprom_path, settings.eeprom_key_path);
        std::string msg;
        if (key) msg = "EEPROM key set: security section " + e.security;
        else if (!e.loaded) msg = "EEPROM not usable: " + e.error;
        else msg = "EEPROM set: serial " + e.serial + ", MAC " + e.mac +
                   (e.factory_ok && e.user_ok ? ", checksums ok" : ", checksum BAD");
        ui.notify(msg);
        log(("[ui] " + msg).c_str());
    }

    // An XBE, or an XISO booted directly (HLE: its default.xbe with D: on
    // the image, no dashboard).
    // (A disc: an image, an archive, a path inside one, an XBE inside one.)
    bool launch_xbe(const std::string& path) {
        if (vfs::needs_unpack(path)) { start_unpack(path); return true; }
        Launch l;
        l.kind = Launch::Kind::Hle;
        if (vfs::is_disc_path(path)) l.cfg.xiso_path = path;
        else l.cfg.xbe_path = path;
        return boot(l);
    }

    // ----- Unpacking a game in an archive before its first start -----
    // A game folder in a solid archive (an "HDD ready" .7z) would make the
    // boot wait while the whole stream decodes up to default.xbe, with the
    // window frozen, and every large file read later decode it again from
    // the start.  So it is decoded into the disc cache first, in one pass, on
    // a thread of its own, with a progress bar (vfs::unpack); later starts
    // find it there at once.
    struct UnpackJob {
        vfs::UnpackStatus status;
        std::atomic<int>  state{0};   // 0 running, 1 done, 2 failed
        std::string       err;        // set before state
    };
    std::shared_ptr<UnpackJob> unpack_job;
    std::thread                unpack_thread;
    std::string                unpack_path;
    // The last unpacked game's files, still decoding in the background
    // (vfs::UnpackStatus::keep): held until another game is unpacked.
    std::shared_ptr<UnpackJob> unpack_keep;

    void start_unpack(const std::string& path) {
        cancel_library_scan();
        cancel_unpack();
        if (unpack_thread.joinable()) unpack_thread.detach();   // a cancelled one ends at its next file
        unpack_keep.reset();
        unpack_path = path;
        unpack_job = std::make_shared<UnpackJob>();
        ui.unpack = {};
        ui.unpack.active = true;
        ui.unpack.title = path;
        for (const frontend::TitleEntry& e : library)
            if (e.path == path) { ui.unpack.title = e.title; break; }
        log(("[ui] Unpacking " + path + " into the disc cache").c_str());
        unpack_thread = std::thread([job = unpack_job, path] {
            std::string err;
            const bool ok = vfs::unpack(path, job->status, err);
            job->err = err;
            job->state.store(ok ? 1 : 2, std::memory_order_release);
        });
    }
    void cancel_unpack() {
        if (unpack_job) unpack_job->status.cancel = true;
    }
    bool unpack_running() const { return unpack_job && unpack_job->state.load() == 0; }
    void poll_unpack() {
        if (!unpack_job) { ui.unpack.active = false; return; }
        const int st = unpack_job->state.load(std::memory_order_acquire);
        if (st == 0) {
            std::string ident;
            {
                std::lock_guard<std::mutex> lock(unpack_job->status.m);
                ident = unpack_job->status.ident;
            }
            uint64_t done = 0, total = 0;
            if (!ident.empty() && vfs::decode_progress(ident, done, total)) {
                ui.unpack.done = done;
                ui.unpack.total = total;
            }
            ui.unpack.active = !unpack_job->status.cancel.load();
            return;
        }
        if (unpack_thread.joinable()) unpack_thread.join();
        const bool cancelled = unpack_job->status.cancel.load();
        const std::string err = unpack_job->err;
        std::shared_ptr<UnpackJob> job = std::move(unpack_job);
        ui.unpack.active = false;
        if (cancelled) { log("[ui] Unpacking cancelled"); return; }
        if (st == 2) {
            ui.error("The title could not be unpacked", err);
            return;
        }
        Launch l;
        l.kind = Launch::Kind::Hle;
        if (vfs::is_disc_path(unpack_path)) l.cfg.xiso_path = unpack_path;
        else l.cfg.xbe_path = unpack_path;
        boot(l);
        unpack_keep = std::move(job);   // the rest decodes on while the title runs
    }

    // Other boot options from data/ (dashboard, BIOS, LLE kernel, XISO).
    enum ExtraBoot { EXTRA_DASH, EXTRA_XISO, EXTRA_BIOS, EXTRA_DASH_LLE };
    void build_extra_boots() {
        ui.extra_boots.clear();
        extra_boot_ids.clear();
        auto add = [&](const char* label, int id) { ui.extra_boots.push_back(label); extra_boot_ids.push_back(id); };
        if (!detected.xbe_path.empty()) { add("Dashboard (HLE)", EXTRA_DASH); add("Open XISO...", EXTRA_XISO); }
        if (!detected.bios_path.empty()) add("BIOS (LLE)", EXTRA_BIOS);
        if (!detected.kernel_path.empty() && !detected.xbe_path.empty()) add("Dashboard (LLE kernel)", EXTRA_DASH_LLE);
    }
    void extra_boot(int index) {
        if (index < 0 || index >= int(extra_boot_ids.size())) return;
        Launch l;
        switch (extra_boot_ids[size_t(index)]) {
        case EXTRA_DASH:
            l.kind = Launch::Kind::Hle;
            l.cfg.xbe_path = detected.xbe_path;
            boot(l);
            break;
        case EXTRA_XISO:
            request_pick(DIALOG_XISO);
            break;
        case EXTRA_BIOS:
            l.kind = Launch::Kind::Lle;
            l.cfg.bios_path = detected.bios_path;
            l.cfg.mcpx_path = detected.mcpx_path;
            l.cfg.rc4_key_path = detected.rc4_key_path;
            boot(l);
            break;
        case EXTRA_DASH_LLE:
            l.kind = Launch::Kind::LleKernel;
            l.cfg.xbe_path = detected.xbe_path;
            l.cfg.kernel_path = detected.kernel_path;
            boot(l);
            break;
        }
    }

    // ----- Input -----

    void gamepad_added(SDL_JoystickID id) {
        for (SDL_Gamepad* g : gamepads)
            if (SDL_GetGamepadID(g) == id) return;
        if (SDL_Gamepad* g = SDL_OpenGamepad(id)) {
            gamepads.push_back(g);
            const char* name = SDL_GetGamepadName(g);
            log((std::string("[input] gamepad connected: ") + (name ? name : "?")).c_str());
            // The controller a disconnect paused for is back (as many as before).
            if (pad_paused && gamepads.size() >= pad_wait_count) {
                pad_paused = false;
                if (paused && !menu_paused && !background_paused) set_paused(false);
                ui.notify(std::string("Controller connected: ") + (name ? name : "gamepad") + "; going on");
            } else {
                ui.notify(std::string("Controller connected: ") + (name ? name : "gamepad"));
            }
        }
    }
    // A controller that fed a port went away: offline the title pauses until
    // one is back (a player's controller out mid-game); never in networked
    // play.
    bool   pad_paused = false;
    size_t pad_wait_count = 0;            // gamepads connected to go on with
    void gamepad_removed(SDL_JoystickID id) {
        for (size_t i = 0; i < gamepads.size(); ++i)
            if (SDL_GetGamepadID(gamepads[i]) == id) {
                const char* name = SDL_GetGamepadName(gamepads[i]);
                std::string what = std::string("Controller disconnected: ") + (name ? name : "gamepad");
                bool in_use = false;
                for (int p = 0; p < device::usb::XBOX_PAD_PORTS; ++p) in_use = in_use || port_pad[p] == int(i);
                if (in_use && state == AppState::Running && !emu_thread.halted()) {
                    if (networked_play()) {
                        what += " (network play: the title keeps running)";
                    } else {
                        if (!paused) { set_paused(true); pad_paused = true; }
                        if (pad_paused) {
                            pad_wait_count = gamepads.size();
                            what += "; paused until it is back";
                        }
                    }
                }
                ui.notify(what);
                SDL_CloseGamepad(gamepads[i]);
                gamepads.erase(gamepads.begin() + std::ptrdiff_t(i));
                log("[input] gamepad disconnected");
                return;
            }
    }

    // Controller `p`'s state to the guest.  While recording, controller 1's
    // goes in on the emulation thread between time slices, stamped there
    // with the device time: the time a replay applies it at.
    static void copy_pad(const device::usb::XboxPadInput& in, device::usb::XboxPadInput& d) {
        d.buttons = in.buttons;
        memcpy(d.analog, in.analog, sizeof d.analog);
        memcpy(d.thumb, in.thumb, sizeof d.thumb);
    }
    void set_guest_pad(int p, const device::usb::XboxPadInput& in) {
        if (p != 0 || !recorder.on()) { copy_pad(in, sys.hw->pads[p]); return; }
        if (in.buttons == rec_posted.buttons && !memcmp(in.analog, rec_posted.analog, sizeof in.analog) &&
            !memcmp(in.thumb, rec_posted.thumb, sizeof in.thumb))
            return;
        copy_pad(in, rec_posted);
        post([this, in](systems::xbox::XboxSystem& s) {
            if (!s.hw) return;
            copy_pad(in, s.hw->pads[0]);
            recorder.record((rec_base_ticks + s.hw->device_time) * 1'000'000 / systems::xbox::DEVICE_TICKS_PER_SECOND, in);
        });
    }

    // Host input → the controller ports, once per frame.
    void update_input(float dt, bool focused) {
        if (!held_keys.empty() && state == AppState::Running) {
            kbm_allowed = true;
            for (const std::string& k : held_keys) kbm.key(k, true);
        }
        if (!kbm_allowed) kbm.clear();
        if (!mouse_captured) { kbm.mouse_buttons = 0; kbm.mouse_dx = kbm.mouse_dy = kbm.wheel = 0; }

        const int npads = int(std::min<size_t>(gamepads.size(), 8));
        frontend::HostPad hp[8];
        for (int i = 0; i < npads; ++i) {
            SDL_Gamepad* g = gamepads[size_t(i)];
            hp[i].present = true;
            for (int b = 0; b < frontend::kPadButtons; ++b)
                if (SDL_GetGamepadButton(g, SDL_GamepadButton(b))) hp[i].buttons |= 1u << b;
            for (int a = 0; a < frontend::kPadAxes; ++a)
                hp[i].axes[a] = std::max(-1.0f, float(SDL_GetGamepadAxis(g, SDL_GamepadAxis(a))) / 32767.0f);
        }
        bool any_down = false;
        for (int i = 0; i < npads; ++i) {
            if (hp[i].buttons) any_down = true;
            for (int a : {frontend::AXIS_LTRIGGER, frontend::AXIS_RTRIGGER})
                if (hp[i].axes[a] > 0.3f) any_down = true;
        }
        if (!any_down) pads_wait_release = false;
        // Back + Start held on one gamepad: the controller menu.  Until the
        // hold completes the buttons go to the guest as usual.
        bool combo = false;
        for (int i = 0; i < npads; ++i)
            if (frontend::menu_combo_held(hp[i].buttons)) combo = true;
        if (menu_hold.update(focused && !ui.rebind.active && combo, SDL_GetTicks())) toggle_quick_menu();
        const bool pads_allowed = focused && !ui.rebind.active && !ui.show_quick_menu && !pads_wait_release;
        // The UI has the pad while the menu, the settings or the browser
        // are over the title (which is paused then): the mappers still run
        // for the Input tab's preview, the guest gets nothing.
        const bool ui_has_pad = ui.show_quick_menu || ui.show_settings || ui.browser.open || ui.confirm_restart ||
                                ui.show_shortcuts || library_over_title;
        const bool live = state == AppState::Running && sys.hw;
        const uint64_t now = SDL_GetTicks();
        for (int p = 0; p < device::usb::XBOX_PAD_PORTS; ++p) {
            const frontend::PortRoute r = frontend::route_port(settings.ports[size_t(p)], p, npads);
            port_pad[p] = r.pad;
            const frontend::HostKbm* k = r.kbm && kbm_allowed ? &kbm : nullptr;
            const frontend::HostPad* g = r.pad >= 0 && pads_allowed ? &hp[r.pad] : nullptr;
            mappers[p].update(settings.bindings, settings.tuning, k, g, dt, pad_out[p]);
            ui.pad_preview[p] = pad_out[p];
            if (!live) continue;
            if (ui_has_pad) {
                // The title runs on behind the UI during networked play: its
                // pads rest (nothing held down from before the UI came up).
                if (!paused) set_guest_pad(p, device::usb::XboxPadInput{});
                continue;
            }
            if (r.connected != port_connected[p]) {
                port_connected[p] = r.connected;
                const bool c = r.connected;
                post([p, c](systems::xbox::XboxSystem& s) { systems::xbox::xbox_pad_set_connected(s.hw, p, c); });
            }
            set_guest_pad(p, pad_out[p]);
            const device::usb::XboxPadInput& dst = sys.hw->pads[p];
            // Rumble back to the host gamepad (re-sent while on: SDL's is timed).
            if (r.pad >= 0) {
                const uint16_t l = dst.rumble_left, rr = dst.rumble_right;
                const bool on = l || rr;
                if (l != rumble_sent[p][0] || rr != rumble_sent[p][1] || (on && now - rumble_ms[p] > 1000)) {
                    SDL_RumbleGamepad(gamepads[size_t(r.pad)], l, rr, on ? 2000 : 0);
                    rumble_sent[p][0] = l;
                    rumble_sent[p][1] = rr;
                    rumble_ms[p] = now;
                }
            }
        }
        for (int p = 0; p < device::usb::XBOX_PAD_PORTS; ++p) ui.port_connected[p] = port_connected[p];
        kbm.end_frame();
    }

    // Finish a rebind with `src` (hotkeys take keys only).
    bool bind(const frontend::InputSource& src) {
        frontend::RebindRequest& rb = ui.rebind;
        if (rb.hotkey) return false;   // keys with their modifiers: rebind_event
        {
            settings.bindings.map[size_t(rb.target)][size_t(rb.slot)] = src;
        }
        rb.active = false;
        mark_settings();
        return true;
    }

    // Rebind capture: true if the event was used.
    bool rebind_event(const SDL_Event& e) {
        using S = frontend::InputSource;
        switch (e.type) {
        case SDL_EVENT_KEY_DOWN: {
            if (e.key.repeat) return true;
            if (e.key.scancode == SDL_SCANCODE_ESCAPE) { ui.rebind.active = false; return true; }
            const std::string name = SDL_GetScancodeName(e.key.scancode);
            if (ui.rebind.hotkey) {
                // A hotkey: the chord, once its key (not a modifier) is down;
                // modifiers alone are kept for their release (KEY_UP).
                if (frontend::is_modifier_key(name)) { ui.rebind.mods_peak |= key_mods(e.key.mod); return true; }
                const int a = ui.rebind.target;
                if (a >= 0 && a < frontend::kHotkeyCount)
                    settings.hotkeys.bindings[size_t(a)].slot(ui.rebind.slot) = frontend::KeyChord{key_mods(e.key.mod), name};
                ui.rebind.active = false;
                mark_settings();
                return true;
            }
            bind(S::make_key(name));
            return true;
        }
        case SDL_EVENT_KEY_UP: {
            // Modifiers only (Ctrl+Alt): recorded when the last of them is
            // released with no other key pressed; a lone one is not a chord.
            const std::string name = SDL_GetScancodeName(e.key.scancode);
            if (!ui.rebind.hotkey || !frontend::is_modifier_key(name) || key_mods(e.key.mod) != 0) return true;
            const uint8_t peak = ui.rebind.mods_peak;
            ui.rebind.mods_peak = 0;
            if ((peak & (peak - 1)) == 0) return true;   // none or one modifier: keep waiting
            const int a = ui.rebind.target;
            if (a >= 0 && a < frontend::kHotkeyCount)
                settings.hotkeys.bindings[size_t(a)].slot(ui.rebind.slot) = frontend::KeyChord{peak, ""};
            ui.rebind.active = false;
            mark_settings();
            return true;
        }
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
            return bind(S::mouse_button(e.button.button));
        case SDL_EVENT_MOUSE_WHEEL:
            if (e.wheel.y != 0) return bind(S::mouse_wheel(e.wheel.y > 0 ? +1 : -1));
            return false;
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            if (e.gbutton.button < frontend::kPadButtons) bind(S::pad_button(e.gbutton.button));
            return true;
        case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
            const float v = float(e.gaxis.value) / 32767.0f;
            const int a = e.gaxis.axis;
            if (a >= frontend::kPadAxes) return true;
            const bool trigger = a == frontend::AXIS_LTRIGGER || a == frontend::AXIS_RTRIGGER;
            if (trigger && v > 0.6f) bind(S::pad_axis(a, 0));
            else if (!trigger && std::abs(v) > 0.6f) bind(S::pad_axis(a, v > 0 ? +1 : -1));
            return true;
        }
        default:
            return false;
        }
    }

    // Frontend hotkeys: true if the key (with these modifiers) was one.
    bool hotkey(const std::string& key, uint8_t mods, bool& fullscreen) {
        using A = frontend::HotkeyAction;
        const frontend::Hotkeys& h = settings.hotkeys;
        if (h.is(A::ReleaseMouse, key, mods) && mouse_captured) { capture_mouse(false); return true; }
        switch (h.match(key, mods)) {
        case A::Library:   // over a title: the library and back; in the library alone: open a title
            if (state != AppState::Menu) { if (library_over_title) back_to_title(); else show_library(); }
            else if (!ui.show_settings && !ui.browser.open) request_pick(DIALOG_XBE);
            return true;
        case A::Settings:
            ui.show_settings = !ui.show_settings;
            if (ui.show_settings) capture_mouse(false);
            return true;
        case A::Restart: ask_restart(); return true;   // nothing in the library alone
        case A::Fullscreen: fullscreen = true; return true;
        case A::Pause: toggle_pause(); return true;
        case A::Screenshot: screenshot_requested = true; return true;
        case A::Overlay:
            settings.show_overlay = !settings.show_overlay;
            mark_settings();
            return true;
        case A::Eject: eject(); return true;
        case A::NextDisc: next_disc(); return true;
        case A::Power: press_power(); return true;
        case A::Quit: quit_requested = true; return true;
        case A::Shortcuts:
            ui.show_shortcuts = !ui.show_shortcuts;
            if (ui.show_shortcuts) capture_mouse(false);
            return true;
        case A::ReleaseMouse:
        case A::Count: break;
        }
        return false;
    }

    // ----- Front panel -----

    bool panel_live() const { return state == AppState::Running && sys.hw && !emu_thread.halted(); }
    // Guest time in ms (the device clock): the front panel's waits for the
    // kernel's answer, so a host running slower than real time (a loaded
    // machine, a capture) doesn't make them run out early.
    uint64_t guest_ms() const {
        if (!sys.hw) return 0;
        const uint64_t dev = std::atomic_ref<uint64_t>(sys.hw->device_time).load(std::memory_order_relaxed);
        return dev * 1000 / systems::xbox::DEVICE_TICKS_PER_SECOND;
    }
    void eject() {
        if (!panel_live()) return;
        if (auto ev = media.eject(panel, guest_ms(), SDL_GetTicks()); !ev.notice.empty()) ui.notify(ev.notice);
        log("[ui] Eject button");
    }
    void insert_disc(const std::string& path) {
        if (!panel_live()) { ui.notify("Start a title first: the disc goes into its console's drive"); return; }
        log(("[ui] Inserting " + path).c_str());
        media_event(media.swap(panel, path, guest_ms(), SDL_GetTicks()));
    }
    void next_disc() {
        if (discs.empty()) { if (panel_live()) ui.notify("No other disc: this disc is not one of a set"); return; }
        insert_disc(discs.next());
    }
    void press_power() {
        if (!panel_live() || power.pending()) return;
        post([](systems::xbox::XboxSystem& s) { if (s.hw) s.hw->smbus.smc.press_power(); });
        power.press(SDL_GetTicks());
        log("[ui] Power button");
    }
    void media_event(const frontend::MediaControl::Event& ev) {
        if (!ev.notice.empty()) { ui.notify(ev.notice); log(("[ui] " + ev.notice).c_str()); }
        if (ev.inserted.empty()) return;
        disc_path = ev.inserted;
        discs.inserted(ev.inserted);
        // Restart boots the disc in the drive, as the console would.
        if (boot_mode == systems::xbox::BootMode::Hle) {
            std::error_code ec;
            const std::filesystem::path in = frontend::path_from_utf8(ev.inserted);
            if (std::filesystem::is_directory(in, ec)) {          // an extracted disc: its default.xbe
                if (last.cfg.xiso_path.empty() && last.cfg.media_dir.empty())
                    last.cfg.xbe_path = last.base.xbe_path = frontend::path_to_utf8(in / "default.xbe");
            } else if (!last.cfg.xiso_path.empty()) {
                last.cfg.xiso_path = last.base.xiso_path = ev.inserted;
            }
        } else {
            // The drive's disc: the setting's (and what the title started
            // with: not a pending change), or the command line's.
            if (last.cfg.dvd_path == settings.dvd_path) {
                settings.dvd_path = started_with.dvd_path = ev.inserted;
                mark_settings();
            }
            if (!last.base.dvd_path.empty()) last.base.dvd_path = ev.inserted;
            last.cfg.dvd_path = ev.inserted;
        }
        const std::string name = frontend::path_to_utf8(frontend::path_from_utf8(ev.inserted).filename());
        ui.notify(discs.empty() ? "Disc: " + name : discs.label() + ": " + name);
    }
    // Every frame while a title runs: the buttons' answers.
    void tick_front_panel() {
        const uint64_t now = SDL_GetTicks();
        if (state != AppState::Running || !sys.hw) return;
        media_event(media.tick(panel, guest_ms(), paused, now));
        // The kernel's SMC POWER write (any kernel; HLE's shutdown also sets
        // powered_off): shut down -> the library; reset or power cycle (a
        // guest kernel's reboot) -> the title starts again, as the console
        // boots again.
        const uint8_t request = sys.hw->smbus.smc.power_request.load(std::memory_order_acquire);
        if (!(request & chip::pic16lc_smc::POWER_SHUTDOWN) &&
            (request & (chip::pic16lc_smc::POWER_RESET | chip::pic16lc_smc::POWER_CYCLE)) && last.kind != Launch::Kind::None) {
            log("[ui] The console reset (SMC)");
            boot(last);
            return;
        }
        const bool off = (request & chip::pic16lc_smc::POWER_SHUTDOWN) || emu_thread.halted() ||
                         (boot_mode == systems::xbox::BootMode::Hle &&
                          std::atomic_ref<bool>(sys.hle_heap.powered_off).load(std::memory_order_relaxed));
        if ((request & chip::pic16lc_smc::POWER_SHUTDOWN) && !power.pending()) {
            // The guest shut down by itself (a dashboard's power off).
            stop_title();
            log("[ui] Powered off");
            ui.notify("Powered off");
            return;
        }
        switch (power.tick(now, off, paused)) {
        case frontend::PowerWatch::Result::None: break;
        case frontend::PowerWatch::Result::PoweredOff:
            stop_title();
            log("[ui] Powered off");
            ui.notify("Powered off");
            break;
        case frontend::PowerWatch::Result::NoAnswer:
            log("[ui] The kernel did not answer the power button");
            ui.power_no_answer = true;
            capture_mouse(false);
            break;
        }
    }

    // A file or folder dropped on the window: an XBE starts, a folder with
    // a default.xbe starts it, another folder joins the library, an XISO
    // boots directly (its default.xbe; "Open XISO..." boots one through the
    // dashboard).
    void dropped(const std::string& path) {
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path p = frontend::path_from_utf8(path);
        std::string ext = p.extension().string();
        for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
        if (fs::is_directory(p, ec)) {
            const fs::path xbe = p / "default.xbe";
            if (fs::is_regular_file(xbe, ec)) { launch_xbe(frontend::path_to_utf8(xbe)); return; }
            auto& dirs = settings.library_dirs;
            if (std::find(dirs.begin(), dirs.end(), path) == dirs.end()) dirs.push_back(path);
            save_settings();
            rescan_library();
            ui.notify("Added to the library: " + path);
        } else if (ext == ".xbe") {
            launch_xbe(path);
        } else if (frontend::looks_like_eeprom(path)) {
            set_eeprom(path, false);
        } else if (!settings.eeprom_path.empty() && frontend::looks_like_eeprom_key(path)) {
            set_eeprom(path, true);
        } else if (vfs::is_disc_path(path)) {   // a disc image, an archive, a path inside one
            launch_xbe(path);
        } else {
            ui.notify("Not an Xbox title: " + frontend::path_to_utf8(p.filename()));
        }
    }

    // ----- File pickers -----

    // The desktop's file dialog, or with a controller / in Gaming Mode
    // (where a portal dialog may not show, or not take a gamepad) the
    // built-in browser.  The answer comes back through picked().
    void request_pick(int kind) {
        struct Spec { const char* title; const char* filter_name; const char* pattern; std::vector<std::string> exts; };
        Spec sp;
        // Discs: images, archives holding one (or a game folder).
        static const std::vector<std::string> disc_exts = vfs::dialog_extensions({vfs::FORMAT_CAP_VOLUME, vfs::FORMAT_CAP_CONTAINER}),
            title_exts = vfs::dialog_extensions({vfs::FORMAT_CAP_LOADABLE, vfs::FORMAT_CAP_VOLUME, vfs::FORMAT_CAP_CONTAINER});
        static const std::string disc_pat = vfs::dialog_pattern(disc_exts), title_pat = vfs::dialog_pattern(title_exts);
        switch (kind) {
        case DIALOG_XBE:    sp = {"Open a title (.xbe), disc image (.iso) or archive", "Xbox titles", title_pat.c_str(), title_exts}; break;
        case DIALOG_XISO:   sp = {"Open a disc image or archive", "Disc images and archives", disc_pat.c_str(), disc_exts}; break;
        case DIALOG_DVD:    sp = {"Disc for the DVD drive", "Disc images and archives", disc_pat.c_str(), disc_exts}; break;
        case DIALOG_INSERT: sp = {"Insert a disc", "Disc images and archives", disc_pat.c_str(), disc_exts}; break;
        case DIALOG_EEPROM: sp = {"EEPROM image", "Binary files", "bin", {"bin"}}; break;
        case DIALOG_EEPROM_KEY: sp = {"EEPROM key", "Binary files", "bin", {"bin"}}; break;
        case DIALOG_FOLDER: sp = {"Add a library folder", nullptr, nullptr, {}}; break;
        case DIALOG_PATCH_ARCHIVE:
        case DIALOG_DASHBOARD_ARCHIVE: {
            static std::string pat;
            static std::vector<std::string> exts;
            if (exts.empty())
                for (const std::string& e : vfs::archive_extensions()) {
                    const std::string x = e.substr(e.find_first_not_of('.'));
                    pat += (pat.empty() ? "" : ";") + x;
                    exts.push_back(x);
                }
            sp = {kind == DIALOG_PATCH_ARCHIVE ? "Import game patches from an archive" : "Add an archive with dashboards",
                  "Archives", pat.c_str(), exts};
            break;
        }
        case DIALOG_PATCH_FOLDER: sp = {"Import game patches from a folder", nullptr, nullptr, {}}; break;
        case DIALOG_DASHBOARD_FOLDER: sp = {"Add a folder with dashboards", nullptr, nullptr, {}}; break;
        case DIALOG_HDD: sp = {"Hard disk image", "Disk images", "qcow2;img;bin", {"qcow2", "img", "bin"}}; break;
        case DIALOG_HDD_DIR: sp = {"Hard disk folder", nullptr, nullptr, {}}; break;
        case int(DIALOG_BOOT_FILE) + frontend::kBootBios:
        case int(DIALOG_BOOT_FILE) + frontend::kBootMcpxRom:
        case int(DIALOG_BOOT_FILE) + frontend::kBootKey:
            sp = {frontend::boot_role_name(kind - DIALOG_BOOT_FILE), "Binary files", "bin;rom", {"bin", "rom"}};
            break;
        default: return;
        }
        if (!script_picks.empty()) {   // the scripted test answers the dialog
            const std::string path = script_picks.front();
            script_picks.erase(script_picks.begin());
            picked(kind, path);
            return;
        }
        void* tag = reinterpret_cast<void*>(intptr_t(kind));
        if (!ui.gamepad_mode && !ui.gaming_mode) {
            if (folder_dialog(kind)) {
                SDL_ShowOpenFolderDialog(dialog_callback, tag, window, nullptr, false);
            } else {
                SDL_DialogFileFilter filters[] = {{sp.filter_name, sp.pattern}, {"All files", "*"}};
                SDL_ShowOpenFileDialog(dialog_callback, tag, window, filters, 2, nullptr, false);
            }
            return;
        }
        // Start next to the last title, else in the first library folder.
        std::string start;
        if (!settings.recent.empty()) start = frontend::path_to_utf8(frontend::path_from_utf8(settings.recent[0]).parent_path().parent_path());
        else if (!settings.library_dirs.empty()) start = settings.library_dirs[0];
        ui.open_browser(kind, sp.title, sp.exts, folder_dialog(kind), start, home);
    }

    static bool folder_dialog(int kind) {
        return kind == DIALOG_FOLDER || kind == DIALOG_PATCH_FOLDER || kind == DIALOG_DASHBOARD_FOLDER ||
               kind == DIALOG_HDD_DIR;
    }

    // ----- Dashboards (media/dashboard.hpp): their sources scanned in the background -----
    std::future<std::vector<systems::xbox::media::FoundDashboard>> dashboard_scan;
    bool dashboard_rescan = false;   // the list changed while a scan ran
    void scan_dashboards() {
        if (dashboard_scan.valid()) { dashboard_rescan = true; return; }
        ui.dashboards.scanning = true;
        dashboard_scan = std::async(std::launch::async, [sources = settings.dashboards] {
            return systems::xbox::media::find_dashboards(sources);
        });
    }
    void poll_dashboards() {
        if (!dashboard_scan.valid() || dashboard_scan.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        ui.dashboards.found = dashboard_scan.get();
        ui.dashboards.scanning = false;
        if (dashboard_rescan) { dashboard_rescan = false; scan_dashboards(); }
    }

    void picked(int kind, const std::string& path) {
        switch (kind) {
        case DIALOG_XBE:
            dropped(path);   // an XBE starts, a disc image boots directly
            break;
        case DIALOG_XISO: {
            Launch l;
            l.kind = Launch::Kind::Hle;
            l.cfg.xbe_path = detected.xbe_path;   // the dashboard hosts the disc
            l.cfg.xiso_path = path;
            boot(l);
            break;
        }
        case DIALOG_EEPROM:
        case DIALOG_EEPROM_KEY:
            set_eeprom(path, kind == DIALOG_EEPROM_KEY);
            break;
        case int(DIALOG_BOOT_FILE) + frontend::kBootBios:
        case int(DIALOG_BOOT_FILE) + frontend::kBootMcpxRom:
        case int(DIALOG_BOOT_FILE) + frontend::kBootKey:
            bios_file_chosen(kind - DIALOG_BOOT_FILE, path);
            break;
        case DIALOG_DVD:
            settings.dvd_path = path;
            save_settings();
            break;
        case DIALOG_HDD:
            settings.hdd_image = path;
            save_settings();
            break;
        case DIALOG_HDD_DIR:
            settings.hdd_dir = path;
            save_settings();
            break;
        case DIALOG_INSERT:
            insert_disc(path);
            break;
        case DIALOG_PATCH_ARCHIVE:
        case DIALOG_PATCH_FOLDER: {
            std::string err;
            const int n = frontend::patches::import_path(xbe::patches::default_patch_dir(), path, err);
            ui.notify(n >= 0 ? "Imported " + std::to_string(n) + " patches from " + frontend::path_to_utf8(frontend::path_from_utf8(path).filename())
                             : "Patch import failed: " + err);
            ui.patches_db_dirty = true;
            break;
        }
        case DIALOG_DASHBOARD_FOLDER:
        case DIALOG_DASHBOARD_ARCHIVE:
            if (std::find(settings.dashboards.begin(), settings.dashboards.end(), path) == settings.dashboards.end())
                settings.dashboards.push_back(path);
            save_settings();
            scan_dashboards();
            break;
        case DIALOG_FOLDER:
            if (std::find(settings.library_dirs.begin(), settings.library_dirs.end(), path) == settings.library_dirs.end())
                settings.library_dirs.push_back(path);
            save_settings();
            rescan_library();
            break;
        default:
            break;
        }
    }

    // ----- Controller menu -----

    void toggle_quick_menu() {
        if (ui.rebind.active || !ui.error_title.empty()) return;
        ui.show_quick_menu = !ui.show_quick_menu;
        if (ui.show_quick_menu) {
            ui.browser.open = false;
            capture_mouse(false);
            pause_for_ui();
        }
        pads_wait_release = true;   // the combination's release stays out of the guest
    }

    // The menu, the settings or the browser came over the running title:
    // pause it (resumed when they are all closed, unless the user paused it).
    // Never during networked play: the title keeps running behind them.
    void pause_for_ui() {
        if (networked_play()) return;
        if (state == AppState::Running && !paused) { set_paused(true); menu_paused = true; }
    }
};

// Settings' Convert to qcow2: its progress for the UI; when it ends, the
// result as a notice and, if it worked, the qcow2 image in use.
static void poll_hdd_convert(App& app) {
    app.ui.hdd_convert_progress = app.hdd_convert.running() ? app.hdd_convert.progress() : -1.0f;
    frontend::HddConvert::Result r;
    if (!app.hdd_convert.take(r)) return;
    app.ui.notify(r.ok ? r.message : "Convert to qcow2 failed: " + r.message);
    if (!r.ok || app.settings.hdd_image != r.src) return;
    app.settings.hdd_image = r.dst;
    app.mark_settings();
}

// The front panel over the running machine.  The SMC's tray is read as the
// emulation thread leaves it; button presses and the disc swap run there
// between time slices (EmuThread::post).
bool App::FrontPanel::tray_open() const {
    if (!app->sys.hw) return false;
    return std::atomic_ref<bool>(app->sys.hw->smbus.smc.tray_open).load(std::memory_order_relaxed);
}
void App::FrontPanel::press_eject() {
    taken_ms.store(0, std::memory_order_release);
    app->post([this](systems::xbox::XboxSystem& s) {
        if (!s.hw) return;
        s.hw->smbus.smc.press_eject();
        taken_ms.store(s.hw->device_time * 1000 / systems::xbox::DEVICE_TICKS_PER_SECOND + 1, std::memory_order_release);
    });
}
bool App::FrontPanel::insert(const std::string& path, std::string& err) {
    if (!app->sys.hw) { err = "no title is running"; return false; }
    std::error_code ec;
    const bool folder = !vfs::is_archive_path(path) && std::filesystem::is_directory(frontend::path_from_utf8(path), ec);
    if (app->boot_mode == systems::xbox::BootMode::Hle) {
        // The HLE kernel's title media (HleFs; the SMC's disc detection
        // reads it too): an XISO, or an extracted disc's folder (a disc or
        // game folder in an archive is read as an image).
        if (folder) {
            app->post([path](systems::xbox::XboxSystem& s) { s.hle_heap.fs.set_dvd_dir(path); });
            return true;
        }
        auto image = std::make_shared<xbe::XisoImage>();
        if (!image->open(path, err)) return false;
        app->post([image](systems::xbox::XboxSystem& s) { s.hle_heap.fs.set_dvd_image(image); });
        return true;
    }
    // A guest kernel reads the drive (ATAPI): the next command after the
    // tray closes reports the new medium.  A folder (on the host or in an
    // archive) goes in as an XDVDFS image built from it.
    systems::xbox::media::Disc disc;
    if (!systems::xbox::media::open_disc(path, disc, err)) return false;
    // Enabled game patches go in through the drive: it serves the patched
    // XBE bytes from an overlay (the files on disk stay untouched).
    vfs::FilePtr image = systems::xbox::patch_disc_image(disc.image, [](const char* m) {
        xlog::print(xlog::Level::info, "%s\n", m);
    });
    app->post([image](systems::xbox::XboxSystem& s) { if (s.hw) s.hw->ide.dvd.insert_disc(image); });
    return true;
}

// The scripted UI test's actions and checks over the app (ui_script.hpp).
struct ScriptHost : frontend::UiScriptHost {
    App& app;
    explicit ScriptHost(App& a) : app(a) {}
    bool run(const frontend::UiScriptLine& l, bool first, std::string& detail) override {
        if (l.verb == "key") {   // a key or a chord: F5, Ctrl+R
            frontend::KeyChord chord;
            if (!frontend::parse_chord(l.arg, chord)) { detail = "bad chord"; return false; }
            const SDL_Scancode sc = SDL_GetScancodeFromName(chord.key.c_str());
            if (sc == SDL_SCANCODE_UNKNOWN) { detail = "unknown key"; return false; }
            SDL_Keymod mod = SDL_KMOD_NONE;
            if (chord.mods & frontend::kModCtrl) mod |= SDL_KMOD_LCTRL;
            if (chord.mods & frontend::kModAlt) mod |= SDL_KMOD_LALT;
            if (chord.mods & frontend::kModShift) mod |= SDL_KMOD_LSHIFT;
            if (chord.mods & frontend::kModSuper) mod |= SDL_KMOD_LGUI;
            for (bool down : {true, false}) {
                SDL_Event e{};
                e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
                e.key.windowID = SDL_GetWindowID(app.window);
                e.key.scancode = sc;
                e.key.mod = mod;
                e.key.key = SDL_GetKeyFromScancode(sc, mod, false);
                e.key.down = down;
                SDL_PushEvent(&e);
            }
            return true;
        }
        if (l.verb == "click") {
            frontend::ScriptClick& c = frontend::script_click();
            if (first) { c.id = l.arg; c.done = false; }
            if (c.done) { c.done = false; return true; }
            detail = "no enabled widget " + l.arg + " drawn";
            return false;
        }
        if (l.verb == "menu") { app.toggle_quick_menu(); return true; }
        if (l.verb == "settings") { app.ui.show_settings = !app.ui.show_settings; return true; }
        if (l.verb == "pick") { app.script_picks.push_back(l.arg); return true; }
        if (l.verb == "keys") {      // +Name,-Name,...: keys down (+) and up (-) in order, with the modifier state they make
            SDL_Keymod mod = SDL_KMOD_NONE;
            size_t pos = 0;
            while (pos < l.arg.size()) {
                size_t comma = l.arg.find(',', pos);
                if (comma == std::string::npos) comma = l.arg.size();
                const std::string item = l.arg.substr(pos, comma - pos);
                pos = comma + 1;
                if (item.size() < 2 || (item[0] != '+' && item[0] != '-')) { detail = "bad item " + item; return false; }
                const bool down = item[0] == '+';
                const SDL_Scancode sc = SDL_GetScancodeFromName(item.c_str() + 1);
                if (sc == SDL_SCANCODE_UNKNOWN) { detail = "unknown key " + item; return false; }
                SDL_Keymod bit = SDL_KMOD_NONE;
                switch (sc) {
                case SDL_SCANCODE_LCTRL: bit = SDL_KMOD_LCTRL; break;
                case SDL_SCANCODE_RCTRL: bit = SDL_KMOD_RCTRL; break;
                case SDL_SCANCODE_LSHIFT: bit = SDL_KMOD_LSHIFT; break;
                case SDL_SCANCODE_RSHIFT: bit = SDL_KMOD_RSHIFT; break;
                case SDL_SCANCODE_LALT: bit = SDL_KMOD_LALT; break;
                case SDL_SCANCODE_RALT: bit = SDL_KMOD_RALT; break;
                case SDL_SCANCODE_LGUI: bit = SDL_KMOD_LGUI; break;
                case SDL_SCANCODE_RGUI: bit = SDL_KMOD_RGUI; break;
                default: break;
                }
                mod = down ? SDL_Keymod(mod | bit) : SDL_Keymod(mod & ~bit);   // SDL's state includes the key going down
                SDL_Event e{};
                e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
                e.key.windowID = SDL_GetWindowID(app.window);
                e.key.scancode = sc;
                e.key.mod = mod;
                e.key.key = SDL_GetKeyFromScancode(sc, mod, false);
                e.key.down = down;
                SDL_PushEvent(&e);
            }
            return true;
        }
        if (l.verb == "pad") {       // attach | detach: a virtual gamepad (SDL's), as if plugged in / pulled
            if (l.arg == "attach") {
                SDL_VirtualJoystickDesc desc;
                SDL_INIT_INTERFACE(&desc);
                desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
                desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
                desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
                desc.name = "Xermu test pad";
                const SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
                if (!id) { detail = std::string("no virtual gamepad: ") + SDL_GetError(); return false; }
                app.script_pads.push_back(id);
                return true;
            }
            if (app.script_pads.empty()) { detail = "no virtual gamepad attached"; return false; }
            std::istringstream in(l.arg);
            std::string kind, name, value;
            in >> kind >> name >> value;
            if (kind == "button" || kind == "axis") {   // NAME down|up, NAME VALUE: the last pad's
                SDL_Joystick* j = SDL_GetJoystickFromID(app.script_pads.back());
                const bool ok = kind == "button"
                    ? SDL_SetJoystickVirtualButton(j, SDL_GetGamepadButtonFromString(name.c_str()), value == "down")
                    : SDL_SetJoystickVirtualAxis(j, SDL_GetGamepadAxisFromString(name.c_str()), Sint16(atoi(value.c_str())));
                if (!ok) detail = std::string("virtual gamepad: ") + SDL_GetError();
                return ok;
            }
            SDL_DetachVirtualJoystick(app.script_pads.back());
            app.script_pads.pop_back();
            return true;
        }
        if (l.verb == "focus") {     // lost | gained | minimized | restored: the window's state, as SDL reports it
            SDL_Event e{};
            e.type = l.arg == "lost" ? SDL_EVENT_WINDOW_FOCUS_LOST : l.arg == "gained" ? SDL_EVENT_WINDOW_FOCUS_GAINED
                   : l.arg == "minimized" ? SDL_EVENT_WINDOW_MINIMIZED : SDL_EVENT_WINDOW_RESTORED;
            e.window.windowID = SDL_GetWindowID(app.window);
            SDL_PushEvent(&e);
            return true;
        }
        if (l.verb == "netplay") {   // on | off: force networked play; auto: the NIC decides
            app.netplay_forced = l.arg == "on" ? 1 : l.arg == "off" ? 0 : -1;
            return true;
        }
        if (l.verb == "shot") {      // PATH: the window with the UI, as PNG
            if (first) { app.script_shot_path = l.arg; app.script_shot_done = false; }
            if (app.script_shot_done) return true;
            detail = "screenshot not written yet";
            return false;
        }
        if (l.verb == "launch") { app.ui.act.launch = l.arg; return true; }   // as the library does
        // expect WHAT ARGS
        const size_t sp = l.arg.find(' ');
        const std::string what = l.arg.substr(0, sp), arg = sp == std::string::npos ? "" : l.arg.substr(sp + 1);
        if (what == "library") {   // the library over the running title: over | closed
            detail = std::string("library ") + (app.library_over_title ? "over" : "closed");
            return arg == (app.library_over_title ? "over" : "closed");
        }
        if (what == "paused") {   // yes | no: the emulation thread is paused
            detail = std::string("paused ") + (app.paused ? "yes" : "no");
            return arg == (app.paused ? "yes" : "no");
        }
        if (what == "shortcuts") {  // open | closed: the shortcut list
            detail = std::string("shortcuts ") + (app.ui.show_shortcuts ? "open" : "closed");
            return arg == (app.ui.show_shortcuts ? "open" : "closed");
        }
        if (what == "confirm") {  // open | closed: the restart confirmation
            detail = std::string("confirm ") + (app.ui.confirm_restart ? "open" : "closed");
            return arg == (app.ui.confirm_restart ? "open" : "closed");
        }
        if (what == "settings") { // closed | full | side: the settings window, and where
            const float* r = app.ui.settings_rect;
            int ww = 0, wh = 0;
            SDL_GetWindowSize(app.window, &ww, &wh);
            const ImGuiViewport* vp = ImGui::GetMainViewport();
            const char* now = !app.ui.show_settings ? "closed"
                            : r[0] <= vp->WorkPos.x + 1 && r[2] >= vp->WorkSize.x - 1 && app.ui.settings_alpha >= 1.0f ? "full"
                            : std::abs(r[0] + r[2] - (vp->WorkPos.x + vp->WorkSize.x)) <= 1 &&
                                      std::abs(r[2] - vp->WorkSize.x * frontend::kSettingsSideShare) <= 1 && std::abs(r[3] - vp->WorkSize.y) <= 1 &&
                                      std::abs(app.ui.settings_alpha - frontend::kSettingsSideAlpha) < 0.01f ? "side" : "other";
            char d[128];
            snprintf(d, sizeof d, "settings %s (%.0f,%.0f %.0fx%.0f alpha %.2f in %dx%d)", now, r[0], r[1], r[2], r[3],
                     app.ui.settings_alpha, ww, wh);
            detail = d;
            return arg == now;
        }
        if (what == "section") {  // NAME: the settings section shown
            detail = std::string("section ") + frontend::kSettingsSections[app.ui.settings_section].name;
            return app.ui.settings_section == frontend::settings_section_from_name(arg);
        }
        if (what == "page") {   // NAME: the settings page (tab in a section) shown last
            detail = "page " + frontend::settings_page_shown();
            return frontend::settings_page_shown() == arg;
        }
        if (what == "netplay") {  // yes | no (and its badge drawn as well)
            const bool on = app.networked_play() && app.ui.netplay_badge_shown;
            detail = std::string("netplay ") + (app.networked_play() ? "yes" : "no") +
                     (app.ui.netplay_badge_shown ? ", badge shown" : ", no badge");
            return arg == (on ? "yes" : "no") && (on || !app.ui.netplay_badge_shown);
        }
        if (what == "state") {
            const char* now = app.state == AppState::Menu ? "menu" : app.state == AppState::Running ? "running"
                            : app.state == AppState::Starting ? "starting" : "halted";
            detail = std::string("state ") + now;
            return arg == now;
        }
        if (what == "tray") {
            const bool open = app.state == AppState::Running && app.panel.tray_open();
            detail = std::string("tray ") + (open ? "open" : "closed") + (app.media.busy() ? ", moving" : "");
            return !app.media.busy() && arg == (open ? "open" : "closed");
        }
        if (what == "disc") { detail = "disc " + app.disc_path; return app.disc_path.find(arg) != std::string::npos; }
        if (what == "next") {
            detail = "next \"" + app.ui.next_disc + "\"";
            return arg == (app.ui.next_disc.empty() ? std::string("none") : app.ui.next_disc);
        }
        if (what == "error") {   // TEXT: the error dialog shows TEXT (in its title or text); none: no dialog
            const std::string all = app.ui.error_title + "\n" + app.ui.error_text;
            detail = app.ui.error_title.empty() ? "no error dialog" : "error \"" + app.ui.error_title + "\"";
            if (arg == "none") return app.ui.error_title.empty();
            return !app.ui.error_title.empty() && all.find(arg) != std::string::npos;
        }
        if (what == "alert") {   // TEXT: an alert shown (not dismissed) has TEXT; none: no alert shown
            detail = "no alert";
            bool any = false;
            for (const frontend::UiState::Alert& a : app.ui.alerts) {
                if (a.dismissed) continue;
                any = true;
                detail = "alert \"" + a.text + "\"";
                if (arg != "none" && a.text.find(arg) != std::string::npos) return true;
            }
            return arg == "none" && !any;
        }
        if (what == "notice") {
            for (const std::string& n : app.ui.notice_history)
                if (n.find(arg) != std::string::npos) return true;
            detail = app.ui.notice_history.empty() ? "no notices" : "last notice: " + app.ui.notice_history.back();
            return false;
        }
        if (what == "setting") {   // KEY VALUE in the settings file, as saved
            app.save_settings();
            std::ifstream f(frontend::path_from_utf8(app.settings_path));
            std::string line, want = arg;
            const size_t k = want.find(' ');
            if (k != std::string::npos) want = want.substr(0, k) + " = " + want.substr(k + 1);
            while (std::getline(f, line))
                if (line == want) return true;
            detail = "no line \"" + want + "\" in " + app.settings_path;
            return false;
        }
        if (what == "patches") {   // TEXT: the Game patches window's summary has TEXT; closed: no window
            const std::string sum = frontend::patches_window_summary();
            detail = sum.empty() ? "no Game patches window" : "summary \"" + sum + "\"";
            return arg == "closed" ? sum.empty() : !sum.empty() && sum.find(arg) != std::string::npos;
        }
        if (what == "libfirst") {   // TEXT: the Library section's first title (as sorted) has TEXT in its path
            detail = "first \"" + app.ui.lib_first + "\"";
            return !app.ui.lib_first.empty() && app.ui.lib_first.find(arg) != std::string::npos;
        }
        if (what == "libpatches") {   // TEXT: the Library section's first title's Patches cell is TEXT
            detail = "cell \"" + app.ui.lib_first_patches + "\"";
            return app.ui.lib_first_patches == arg;
        }
        if (what == "patchini") {   // LINE in patches.ini (the patch choices), as saved
            std::string text;
            xbe::patches::read_text(xbe::patches::choices_path(xbe::patches::default_patch_dir()), text);
            detail = "no line \"" + arg + "\" in patches.ini";
            return ("\n" + text).find("\n" + arg + "\n") != std::string::npos;
        }
        if (what == "avpack") {
            const unsigned want = unsigned(strtoul(arg.c_str(), nullptr, 16));
            const unsigned now = app.sys.hw ? app.sys.hw->smbus.smc.av_pack : 0xFFu;
            detail = "AV pack " + std::to_string(now);
            return app.sys.hw && now == want;
        }
        if (what == "ide") {   // the running machine's IDE timing (fast disc loading)
            const char* now = !app.sys.hw ? "none" : app.sys.hw->ide_timing == systems::xbox::IdeTiming::Instant ? "instant" : "accurate";
            detail = std::string("IDE timing ") + now;
            return arg == now;
        }
        if (what == "standard") {   // the running machine's video standard (resolved), e.g. "ntsc-m"
            const char* now = app.sys.hw ? systems::xbox::video_standard_name(app.sys.hw->video_standard) : "none";
            detail = std::string("video standard ") + now + (app.sys.hw && app.sys.hw->pal60 ? " pal60" : "");
            return arg == now || arg == std::string(now) + (app.sys.hw && app.sys.hw->pal60 ? " pal60" : "");
        }
        if (what == "present") {   // the renderer's presentation preset / monitor
            const systems::xbox::PresentParams& p = app.nv2a_renderer.present_params();
            const std::string now = std::string(systems::xbox::present_preset_name(p.preset)) + " " + systems::xbox::monitor_preset_name(p.monitor);
            detail = "presentation " + now;
            return now == arg || systems::xbox::present_preset_name(p.preset) == arg;
        }
        if (what == "picture") {   // the title has shown frames (scanouts or overlay)
            uint32_t frames = 0;
            if (app.sys.hw)
                frames = std::atomic_ref<uint32_t>(app.sys.hw->nv2a.diag_scanouts).load(std::memory_order_relaxed) +
                         std::atomic_ref<uint32_t>(app.sys.hw->nv2a.diag_overlay_frames).load(std::memory_order_relaxed);
            detail = std::to_string(frames) + " frames";
            return frames > 0;
        }
        if (what == "uiscale") {   // PERCENT: the UI scale in effect and the font built at it
            const float want = float(atoi(arg.c_str())) / 100.0f;
            const ImFontAtlas* fonts = ImGui::GetIO().Fonts;
            const float font = fonts->Fonts.empty() ? 0.0f : fonts->Fonts[0]->FontSize;
            char d[96];
            snprintf(d, sizeof d, "UI scale %.0f%%, font %.0f px", app.ui.ui_scale * 100.0f, font);
            detail = d;
            return app.ui.ui_scale == want && font == std::floor(13.0f * want) && fonts->IsBuilt();
        }
        if (what == "picture-rect") {   // W H: the picture's size in the window (present_rect)
            int ww = 0, wh = 0;
            SDL_GetWindowSizeInPixels(app.window, &ww, &wh);
            if (!app.nv2a_renderer.state_ptr) { detail = "no renderer"; return false; }
            const systems::xbox::PfifoControlBlock* c = app.nv2a_renderer.ctl();
            const systems::xbox::PresentRect r = systems::xbox::present_rect(app.nv2a_renderer.present_params(), c->display_width,
                                                           c->display_height, uint32_t(ww), uint32_t(wh),
                                                           app.console_widescreen);
            detail = "picture " + std::to_string(r.w) + " " + std::to_string(r.h) + " at " + std::to_string(r.x) +
                     "," + std::to_string(r.y) + " in " + std::to_string(ww) + "x" + std::to_string(wh) + ", frame " +
                     std::to_string(c->display_width) + "x" + std::to_string(c->display_height);
            return arg == std::to_string(r.w) + " " + std::to_string(r.h);
        }
        if (what == "noav") { detail = app.ui.no_av_pack ? "no AV pack" : "an AV pack"; return app.ui.no_av_pack == (arg == "yes"); }
        detail = "unknown check " + what;
        return false;
    }
};

// ---------------------------------------------------------------------------
// Main loop
// ---------------------------------------------------------------------------

int capture_main(int argc, char** argv);      // src/tools/capture.cpp
int input_test_main(int argc, char** argv);   // src/frontend/input_test.cpp

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--version") || !strcmp(argv[i], "-V")) {
            xlog::console("xermu %s\n", XERMU_VERSION);
            return 0;
        }
        if (!strcmp(argv[i], "--vulkan-info"))
            return vulkan_info();
        if (!strcmp(argv[i], "--import-hdd") && i + 1 < argc) {   // <src.qcow2> [<dst.img>]
            const std::string src = argv[i + 1];
            const std::string dst = i + 2 < argc ? argv[i + 2] : vfs::disk_import_path(src);
            std::string err;
            if (!vfs::qcow2_import(src, dst, err)) {
                xlog::console("import failed: %s\n", err.c_str());
                return 1;
            }
            xlog::console("imported to %s\n", dst.c_str());
            return 0;
        }
    }
    // Headless (no window): only on request — --headless, or any of the
    // capture options.  Same renderer and GPU pusher as the window.
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (!strcmp(a, "--input-test"))
            return input_test_main(argc, argv);
        if (!strcmp(a, "--headless") || !strcmp(a, "--capture-at") || !strcmp(a, "--capture-every") ||
            !strcmp(a, "--out") || !strcmp(a, "--ramfb"))
            return capture_main(argc, argv);
    }

    // Command line:
    //   xermu [<game.xbe>]                           library, or auto-detect a boot
    //                                                 mode for the XBE: nboxkrnl → BIOS → HLE
    //   xermu <game.iso>                             HLE: the XISO's default.xbe, D: on the image
    //   xermu --nboxkrnl <nboxkrnl.exe> <game.xbe>   explicit nboxkrnl mode
    //   xermu --kernel <xboxkrnl.exe> <game.xbe>     LLE-kernel mode: the kernel
    //                                                 boots from its entry point
    //   xermu --xkernel <xboxkrnl.exe> [<game.xbe>]  the same, the title optional
    //                                                 (the open kernel, oxkrnl/)
    //   xermu --bios [<bios.bin>] [--mcpx <mcpx.bin>] [--rc4-key <key.bin>] LLE BIOS boot
    //   --dvd <image.iso>                            disc image in the DVD drive
    //                                                 (BIOS and kernel boots)
    //   --log-level off|error|warning|info|debug     overrides [log] level
    //   --log-file <path>                            overrides [log] file
    //   --debug, --log-console                       log to the console as well
    std::string cli_kernel, cli_nboxkrnl, cli_bios, cli_mcpx, cli_rc4_key, cli_hdd, cli_hdd_format, cli_hdd_dir, cli_xbe, cli_xiso, cli_config, cli_tab, cli_dvd;
    std::string cli_ui_script;
    std::vector<std::string> cli_dashboards;   // --dashboard, repeated: dashboard sources
    bool explicit_mode = false, cli_bios_auto = false, cli_xkernel = false;
    int cli_fullscreen = 0;   // +1 --fullscreen, -1 --windowed
    UiScreenshot shot;
    std::vector<std::string> app_held_keys;
    frontend::LogCli log_cli;
    for (int i = 1; i < argc; ++i) {
        std::string flag = argv[i];
        auto value = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (flag == "--nboxkrnl" && i + 1 < argc) { cli_nboxkrnl = value(); explicit_mode = true; }
        else if (flag == "--kernel" && i + 1 < argc) { cli_kernel = value(); explicit_mode = true; }
        else if (flag == "--xkernel" && i + 1 < argc) { cli_kernel = value(); cli_xkernel = explicit_mode = true; }
        else if (flag == "--bios") {
            if (i + 1 < argc && argv[i + 1][0] != '-') cli_bios = value();
            else cli_bios_auto = true;
            explicit_mode = true;
        }
        else if (flag == "--mcpx" && i + 1 < argc) cli_mcpx = value();
        else if (flag == "--rc4-key" && i + 1 < argc) cli_rc4_key = value();
        else if (flag == "--dvd" && i + 1 < argc) cli_dvd = value();
        else if (flag == "--hdd" && i + 1 < argc) cli_hdd = value();
        else if (flag == "--hdd-format" && i + 1 < argc) cli_hdd_format = value();
        else if (flag == "--hdd-dir" && i + 1 < argc) cli_hdd_dir = value();
        else if (flag == "--dashboard" && i + 1 < argc) cli_dashboards.push_back(value());
        else if (flag == "--config" && i + 1 < argc) cli_config = value();
        else if (flag == "--log-level" && i + 1 < argc) log_cli.level = value();
        else if (flag == "--log-file" && i + 1 < argc) log_cli.file = value();
        else if (flag == "--debug" || flag == "--log-console") log_cli.console = true;
        else if (flag == "--screenshot-ui" && i + 1 < argc) shot.path = value();
        else if (flag == "--screenshot-frames" && i + 1 < argc) shot.frames = std::max(1, atoi(value().c_str()));
        else if (flag == "--settings-tab" && i + 1 < argc) cli_tab = value();
        else if (flag == "--ui-script" && i + 1 < argc) cli_ui_script = value();
        else if (flag == "--fullscreen") cli_fullscreen = +1;
        else if (flag == "--windowed") cli_fullscreen = -1;
        else if (flag == "--hold-keys" && i + 1 < argc) {
            const std::string list = value();
            size_t p = 0;
            while (p <= list.size()) {
                size_t q = std::min(list.find(',', p), list.size());
                if (q > p) app_held_keys.push_back(list.substr(p, q - p));
                p = q + 1;
            }
        }
        else if (!flag.empty() && flag[0] != '-') {
            std::string ext = frontend::path_from_utf8(flag).extension().string();
            for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
            if (vfs::is_disc_path(flag)) cli_xiso = flag;   // booted directly (HLE); also an archive, a path inside one
            else if (ext == ".xbe") cli_xbe = flag;
        }
    }

    // Logging (frontend/log_config.hpp): the build's default and the command
    // line until the settings are read.
    frontend::apply_log_config(frontend::resolve_log_config("default", "", log_cli, ""));

    // Init SDL
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        xlog::print(xlog::Level::error, "SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    // SIGTERM, SIGINT, SIGHUP, console close: quit through the cleanup below
    // (after SDL_Init: these replace SDL's handlers). The guard, declared
    // before the App, tells a waiting console handler once the App is gone.
    xermu::install_stop_handlers();
    struct StopFinished { ~StopFinished() { xermu::stop_finished(); } } stop_finished_guard;

    // Settings: the platform's config dir unless --config.
    App app;
    app.panel.app = &app;
    if (char* pref = SDL_GetPrefPath("Xermu", "Xermu")) {
        app.pref_dir = pref;
        SDL_free(pref);
    }
    app.settings_path = cli_config;
    if (app.settings_path.empty() && !app.pref_dir.empty()) app.settings_path = app.pref_dir + "xermu.ini";
    const bool first_run = !frontend::settings_load(app.settings_path, app.settings);
    {
        const char* home = SDL_getenv("HOME");
        if (!home) home = SDL_getenv("USERPROFILE");
        if (home) app.home = home;
    }
    if (first_run) app.settings.library_dirs = frontend::suggested_library_dirs(app.home);

    // The data/ folder (other boot modes): up from the executable, next to
    // an AppImage, or in the per-user data folder.
    std::vector<std::string> data_dirs;
    if (const char* appimage = SDL_getenv("APPIMAGE"))
        data_dirs.push_back(frontend::path_to_utf8(frontend::path_from_utf8(appimage).parent_path() / "data"));
    if (!app.pref_dir.empty()) data_dirs.push_back(app.pref_dir + "data");
    const std::string data_root = find_data_root(argv[0], data_dirs);

    // A Steam Deck or Steam's Gaming Mode: controller first, fullscreen, larger UI.
    const frontend::HostEnv host_env = frontend::detect_host_env([](const char* n) { return SDL_getenv(n); });
    app.ui.gaming_mode = host_env.gaming_mode;
    app.ui.gamepad_mode = host_env.steam_deck || host_env.gaming_mode;
    if (app.ui.gamepad_mode) { app.ui.focus_search = false; app.ui.focus_library = true; }
    auto apply_log_settings = [&] {
        const frontend::LogConfig lc = frontend::resolve_log_config(app.settings.log_level, app.settings.log_file,
                                                                    log_cli, app.pref_dir);
        const bool ok = frontend::apply_log_config(lc);
        if (!ok) xlog::print(xlog::Level::warning, "[log] cannot open the log file %s\n", lc.file.c_str());
        app.ui.log_file_path = ok && (lc.sinks & xlog::SINK_FILE) ? lc.file : std::string();
        app.ui.log_file_default = app.pref_dir.empty() ? std::string() : app.pref_dir + frontend::kLogFileName;
    };
    apply_log_settings();
    app.device_threads_env = SDL_getenv("XERMU_DEVICE_THREADS") != nullptr;
    if (const char* e = SDL_getenv("XERMU_INPUT_RECORD"); e && *e) {
        app.record_env = true;
        app.record_env_value = e;
    }
    app.ui.record_input_env = app.record_env;
    app.network_env = SDL_getenv("XERMU_NET") != nullptr;
    app.hdd_format_cli = cli_hdd_format;
    app.ui.hdd_dir_default = xbe::HleFs::default_hdd_dir();
    app.hdd_dir_cli = cli_hdd_dir;
    app.title_updates_env = SDL_getenv("XERMU_TITLE_UPDATES") != nullptr;
    if (app.network_env) app.ui.network_env_value = SDL_getenv("XERMU_NET");
    if (app.title_updates_env) app.ui.title_updates_env_value = SDL_getenv("XERMU_TITLE_UPDATES");
    app.held_keys = app_held_keys;
    app.ui.settings = &app.settings;
    app.ui.library = &app.library;
    app.ui.log = &app.log_lines;
    app.ui.device_threads_env = app.device_threads_env;
    app.ui.pusher_env = SDL_getenv("XERMU_PUSHER") != nullptr;
    app.ui.network_env = app.network_env;
    app.ui.title_updates_env = app.title_updates_env;
    if (!cli_tab.empty()) {
        app.ui.show_settings = true;
        app.ui.settings_section_pick = frontend::settings_section_from_name(cli_tab);
    }

    // SDL loads the Vulkan library for the window's surface: the same one as
    // the renderer (the bundled MoltenVK on macOS).
    if (xvk::load_library() && xvk::bundled_library())
        SDL_SetHint(SDL_HINT_VULKAN_LIBRARY, xvk::bundled_library());
    // SDL's dummy or offscreen video driver: no display to present to.
    const char* video_driver = SDL_GetCurrentVideoDriver();
    const bool headless = video_driver && (!strcmp(video_driver, "dummy") || !strcmp(video_driver, "offscreen"));
    SDL_WindowFlags window_flags = (headless ? 0 : SDL_WINDOW_VULKAN) | SDL_WINDOW_RESIZABLE;
    if (frontend::start_fullscreen(cli_fullscreen, host_env)) window_flags |= SDL_WINDOW_FULLSCREEN;
    // The window's size from the screen's (two thirds of it), 1280x720
    // without a display (headless: the UI tests' fixed size).
    int window_w = 1280, window_h = 720;
    if (!headless) {
        SDL_Rect bounds{};
        if (SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &bounds))
            frontend::initial_window_size(bounds.w, bounds.h, window_w, window_h);
    }
    SDL_Window* window = SDL_CreateWindow("Xermu " XERMU_VERSION, window_w, window_h, window_flags);
    if (!window) {
        xlog::print(xlog::Level::error, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    app.window = window;
#ifndef __APPLE__
    // The title bar and switcher icon (X11; Windows before the exe's icon
    // resource is used).  macOS shows the bundle's icon in the Dock.
    if (SDL_Surface* icon = SDL_CreateSurfaceFrom(frontend::APP_ICON_SIZE, frontend::APP_ICON_SIZE,
                                                  SDL_PIXELFORMAT_RGBA32,
                                                  const_cast<uint8_t*>(frontend::APP_ICON_RGBA),
                                                  frontend::APP_ICON_SIZE * 4)) {
        SDL_SetWindowIcon(window, icon);
        SDL_DestroySurface(icon);
    }
#endif

    // Init Vulkan
    VulkanContext vk;
    vk.headless = headless;
    if (!init_vulkan(vk, window) || !create_render_pass(vk) || !create_frame_resources(vk)) {
        xlog::print(xlog::Level::error, "Vulkan init failed\n");
        cleanup_vulkan(vk);
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }
    if (!create_swapchain(vk, window)) {
        xlog::print(xlog::Level::error, "Swapchain creation failed\n");
        cleanup_vulkan(vk);
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }
    app.device = vk.device;

    // Init ImGui
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;   // the gamepad's: per frame, below
    io.IniFilename = nullptr;   // layout is fixed; settings live in xermu.ini
    // UI scale: the font rasterised at the size (sharp, unlike a scaled
    // atlas) and the style's sizes with it, from the unscaled style each
    // time.  At start, and again (before a frame) whenever the setting or
    // the display's scale changes: the font texture is then rebuilt.
    auto display_scale = [&] {
#if defined(__APPLE__)
        return 1.0f;   // the window is in points: macOS scales it
#else
        return SDL_GetWindowDisplayScale(window);
#endif
    };
    // The scale's inputs: the settings, the display's scale and size and
    // the window's (window units, as the display scale's).  Per frame:
    // F11, a resize or a move to another display changes them.
    auto ui_scale_want = [&] {
        frontend::UiScaleInput in;
        in.setting_percent = app.settings.ui_scale;
        in.text_size = app.settings.text_size;
        in.display_scale = display_scale();
        SDL_Rect bounds{};
        if (SDL_GetDisplayBounds(SDL_GetDisplayForWindow(window), &bounds))
            in.screen_w = bounds.w, in.screen_h = bounds.h;
        SDL_GetWindowSize(window, &in.window_w, &in.window_h);
        return frontend::ui_scale_for(in, host_env);
    };
    auto set_ui_scale = [&](float scale) {
        app.ui.ui_scale = scale;
        ImGuiStyle& style = ImGui::GetStyle();
        style = ImGuiStyle();
        ImGui::StyleColorsDark();
        style.FrameRounding = 3.0f;
        // The keyboard / controller focus ring: amber, apart from the blue
        // of selected and hovered items.
        style.Colors[ImGuiCol_NavCursor] = ImVec4(1.0f, 0.75f, 0.2f, 1.0f);
        style.ScaleAllSizes(scale);
        io.Fonts->Clear();
        ImFontConfig font;
        font.SizePixels = std::floor(13.0f * scale);
        io.Fonts->AddFontDefault(&font);
    };
    set_ui_scale(ui_scale_want());

    ImGui_ImplSDL3_InitForVulkan(window);
    ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_AutoAll);   // any controller drives the UI

    ImGui_ImplVulkan_InitInfo init_info = {};
    init_info.Instance = vk.instance;
    init_info.PhysicalDevice = vk.physical;
    init_info.Device = vk.device;
    init_info.QueueFamily = vk.queue_family;
    init_info.Queue = vk.queue;
    init_info.DescriptorPool = vk.descriptor_pool;
    init_info.RenderPass = vk.render_pass;
    init_info.MinImageCount = 2;
    init_info.ImageCount = std::max(vk.image_count, VulkanContext::FRAMES);
    init_info.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    ImGui_ImplVulkan_Init(&init_info);

    // NV2A renderer (render scale applies from here on).  First: its
    // pipelines build on background threads from here, while the library
    // is scanned and the user picks a title (see start_emu()).
    app.nv2a_renderer.render_scale = uint32_t(std::clamp(app.settings.render_scale, 1, frontend::kMaxRenderScale));
    systems::xbox::Nv2aVkRenderer::pusher_mode_from_name(app.settings.pusher.c_str(), app.nv2a_renderer.pusher_mode);
    app.nv2a_renderer.cpu_puller = systems::xbox::Nv2aState::gpu_model_lag();
    app.nv2a_renderer.gpu_cost = systems::xbox::Nv2aState::gpu_model_cost();
    if (!vk.caps.supported) {
        xlog::print(xlog::Level::error, "[nv2a_vk] the Vulkan device cannot run the NV2A renderer (see above)\n");
    } else if (!app.nv2a_renderer.init(vk.device, vk.physical, vk.queue, vk.queue_family,
                                       vk.render_pass, vk.caps)) {
        xlog::print(xlog::Level::warning, "[nv2a_vk] Renderer init failed (non-fatal)\n");
    }

    // Boot files in data/ (other boot modes), the library, audio.
    systems::xbox::scan_boot_files(app.detected, data_root);
    app.build_extra_boots();
    // In the background (the window and UI are up meanwhile); not at all
    // when the command line starts a title (then once the library shows).
    if (!cli_xbe.empty() || !cli_xiso.empty() || explicit_mode) app.library_stale = true;
    else app.rescan_library(/*wait=*/!cli_ui_script.empty());
    if (std::string m = audio_settings_changed(app.settings, app.ui); !m.empty()) app.ui.notify(m);
    if (first_run) app.save_settings();
    if (!app.settings.dashboards.empty()) app.scan_dashboards();

    app.apply_display();

    // Command-line boot.
    {
        Launch l;
        l.cfg = app.detected;
        if (!cli_xbe.empty()) l.cfg.xbe_path = cli_xbe;
        l.cfg.dvd_path = cli_dvd;
        l.cfg.hdd_path = cli_hdd;
        l.cfg.dashboards = cli_dashboards;
        if (explicit_mode) {
            if (!cli_bios.empty() || cli_bios_auto) {
                l.kind = Launch::Kind::Lle;
                if (!cli_bios.empty()) l.cfg.bios_path = cli_bios;
                if (!cli_mcpx.empty()) l.cfg.mcpx_path = cli_mcpx;
                if (!cli_rc4_key.empty()) l.cfg.rc4_key_path = cli_rc4_key;
            } else if (!cli_nboxkrnl.empty() && !l.cfg.xbe_path.empty()) {
                l.kind = Launch::Kind::Nboxkrnl;
                l.cfg.nboxkrnl_path = cli_nboxkrnl;
            } else if (!cli_kernel.empty() && (cli_xkernel || !l.cfg.xbe_path.empty())) {
                l.kind = Launch::Kind::LleKernel;
                l.cfg.kernel_path = cli_kernel;
                if (cli_xkernel && cli_xbe.empty()) l.cfg.xbe_path.clear();   // the kernel alone
            }
        } else if (!cli_xbe.empty()) {
            l.kind = Launch::Kind::Auto;   // nboxkrnl → BIOS → HLE, as found in data/
        } else if (!cli_xiso.empty()) {
            l.kind = Launch::Kind::Hle;    // the image's default.xbe, D: on the image
            l.cfg.xbe_path.clear();
            l.cfg.xiso_path = cli_xiso;
        }
        if (l.kind != Launch::Kind::None) app.boot(l);
    }

    // The scripted UI test (--ui-script): its exit code is the result.
    int exit_code = 0;
    ScriptHost script_host(app);
    if (!cli_ui_script.empty()) {
        std::ifstream f(frontend::path_from_utf8(cli_ui_script));
        std::stringstream text;
        text << f.rdbuf();
        std::string err;
        app.script = std::make_unique<frontend::UiScript>();
        if (!f || !app.script->parse(text.str(), err)) {
            xlog::print(xlog::Level::error, "[ui-script] %s: %s\n", cli_ui_script.c_str(), f ? err.c_str() : "can't be read");
            return 2;
        }
    }

    // Main loop
    bool quit = false;
    bool swapchain_stale = false;
    std::string last_window_title;
    uint64_t last_ticks = SDL_GetTicksNS();
    int frame_number = 0;
    uint64_t stats_start = 0, stats_dev = 0;   // overlay
    int stats_frames = 0;
    ActivityTotals stats_act;
    auto activity_totals = [&app] {
        ActivityTotals t;
        t.paced_ns = app.emu_thread.paced_ns();
        for (const S0Counter& c : app.nv2a_renderer.s0_submit_gpu_ns) t.gpu_ns += c.get();
        t.apu_ns = app.sys.hw ? app.sys.hw->apu.busy_ns.get() : 0;
        t.dvd = systems::xbox::io_activity::dvd_read.get();
        t.hdd_read = systems::xbox::io_activity::hdd_read.get();
        t.hdd_write = systems::xbox::io_activity::hdd_write.get();
        return t;
    };
    UiScreenshot user_shot;                    // the screenshot hotkey
    UiScreenshot script_shot;                  // the scripted test's "shot PATH" (the window with the UI)
    // While recording input, a request that ends the title (another title,
    // stop, restart) waits a frame: that frame, without the UI, is saved
    // next to the recording as the title's last picture (quitting saves the
    // frame it quits in), with a "# end:" line in the recording.  Other
    // ends (a power-off, a reset, a quit with no frame drawn) write the line
    // without a picture (App::stop_title, the cleanup).
    UiScreenshot end_shot;
    std::optional<frontend::UiState::Actions> end_act;   // the request, carried out once the picture is taken
    bool end_taken = false;
    uint64_t end_us = 0;                                  // its guest time
    auto end_line = [&](const std::string& what) { app.end_recording(end_us, what); };
    auto defer_end = [&](const frontend::UiState::Actions& a) {
        if (end_act || !app.recorder.on() || app.state == AppState::Menu) return false;
        if (a.launch.empty() && a.extra_boot < 0 && !a.stop_title && !a.force_stop && !a.restart &&
            a.picked_kind != DIALOG_XBE && a.picked_kind != DIALOG_XISO)
            return false;
        end_act = a;
        return true;
    };
    while (!quit) {
        bool want_fullscreen = false;
        const bool focused = (SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS) != 0;
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            bool used = false;   // not for ImGui
            switch (event.type) {
            case SDL_EVENT_QUIT:
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                quit = true;
                break;
            case SDL_EVENT_WINDOW_FOCUS_LOST:
                app.capture_mouse(false);
                app.kbm.clear();
                app.window_focused = false;
                app.window_state_changed();
                break;
            case SDL_EVENT_WINDOW_FOCUS_GAINED:
                app.window_focused = true;
                app.window_state_changed();
                break;
            case SDL_EVENT_WINDOW_MINIMIZED:
                app.window_minimized = true;
                app.window_state_changed();
                break;
            case SDL_EVENT_WINDOW_RESTORED:
            case SDL_EVENT_WINDOW_MAXIMIZED:
                app.window_minimized = false;
                app.window_state_changed();
                break;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
                swapchain_stale = true;
                break;
            case SDL_EVENT_GAMEPAD_ADDED:
                app.gamepad_added(event.gdevice.which);
                break;
            // Audio devices came, went or changed format: what the chosen
            // device can service again (the sink is reopened if that changed).
            case SDL_EVENT_AUDIO_DEVICE_ADDED:
            case SDL_EVENT_AUDIO_DEVICE_REMOVED:
            case SDL_EVENT_AUDIO_DEVICE_FORMAT_CHANGED:
                if (!event.adevice.recording)
                    if (std::string m = audio_settings_changed(app.settings, app.ui, true); !m.empty())
                        app.ui.notify(m);
                break;
            case SDL_EVENT_GAMEPAD_REMOVED:
                app.gamepad_removed(event.gdevice.which);
                break;
            case SDL_EVENT_DROP_FILE:
                if (event.drop.data) {
                    frontend::UiState::Actions a;   // (picked as an XBE is a drop)
                    a.picked_kind = DIALOG_XBE;
                    a.picked_path = event.drop.data;
                    if (!defer_end(a)) app.dropped(event.drop.data);
                }
                break;
            // The last input decides how the UI presents itself (frontend/ui.hpp).
            case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
                if (!app.ui.gamepad_mode) { app.ui.gamepad_mode = true; app.ui.focus_library = true; }
                break;
            case SDL_EVENT_GAMEPAD_AXIS_MOTION:
                if (!app.ui.gamepad_mode && std::abs(int(event.gaxis.value)) > 16000) {
                    app.ui.gamepad_mode = true;
                    app.ui.focus_library = true;
                }
                break;
            case SDL_EVENT_KEY_DOWN:
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            case SDL_EVENT_MOUSE_WHEEL:
                app.ui.gamepad_mode = false;
                break;
            case SDL_EVENT_MOUSE_MOTION:
                if (!app.mouse_captured && std::abs(event.motion.xrel) + std::abs(event.motion.yrel) > 4)
                    app.ui.gamepad_mode = false;
                break;
            default:
                break;
            }
            if (app.ui.rebind.active && app.rebind_event(event)) continue;
            // The controller menu: Guide at once (Back + Start held: update_input).
            if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && event.gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE) {
                app.toggle_quick_menu();
                continue;
            }
            switch (event.type) {
            case SDL_EVENT_KEY_DOWN: {
                const std::string key = SDL_GetScancodeName(event.key.scancode);
                const uint8_t mods = key_mods(event.key.mod);
                // The library over the title: F1 or Esc go back to it (before
                // the search box, which has the keyboard there).
                if (app.library_over_title && !event.key.repeat &&
                    (app.settings.hotkeys.is(frontend::HotkeyAction::Library, key, mods) || (key == "Escape" && !mods)) &&
                    !app.ui.show_settings && !app.ui.show_quick_menu && !app.ui.browser.open && !app.ui.unpack.active &&
                    !app.ui.confirm_restart && !app.ui.show_shortcuts) {
                    app.back_to_title();
                    used = true;
                    break;
                }
                // While a text field has the keyboard (the library's search
                // box) only chords that type nothing act: F-keys, Ctrl / Alt
                // / Super combinations.
                const bool typing = io.WantTextInput && !app.mouse_captured &&
                                    !frontend::chord_works_while_typing(frontend::KeyChord{mods, key});
                if (!event.key.repeat && !typing && app.hotkey(key, mods, want_fullscreen)) {
                    used = true;
                    break;
                }
                if (app.kbm_allowed) app.kbm.key(key, true);
                used = app.mouse_captured;
                break;
            }
            case SDL_EVENT_KEY_UP:
                app.kbm.key(SDL_GetScancodeName(event.key.scancode), false);
                used = app.mouse_captured;
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
                if (app.mouse_captured) { app.kbm.button(event.button.button, true); used = true; }
                else if (app.state == AppState::Running && !io.WantCaptureMouse && !app.ui.show_settings &&
                         !app.ui.show_quick_menu && !app.ui.browser.open && !app.ui.confirm_restart &&
                         !app.ui.show_shortcuts) {
                    app.capture_mouse(true);   // this click only captures
                    used = true;
                }
                break;
            case SDL_EVENT_MOUSE_BUTTON_UP:
                app.kbm.button(event.button.button, false);
                used = app.mouse_captured;
                break;
            case SDL_EVENT_MOUSE_MOTION:
                if (app.mouse_captured) { app.kbm.mouse_dx += event.motion.xrel; app.kbm.mouse_dy += event.motion.yrel; used = true; }
                break;
            case SDL_EVENT_MOUSE_WHEEL:
                if (app.mouse_captured) { app.kbm.wheel += event.wheel.y; used = true; }
                break;
            default:
                break;
            }
            if (!used) ImGui_ImplSDL3_ProcessEvent(&event);
        }

        // File dialog results.
        {
            int kind = 0;
            std::string path;
            {
                std::lock_guard<std::mutex> lock(g_dialog.m);
                std::swap(kind, g_dialog.kind);
                path.swap(g_dialog.path);
            }
            frontend::UiState::Actions a;
            a.picked_kind = kind;
            a.picked_path = path;
            if (kind && !defer_end(a)) app.picked(kind, path);
        }

        // A title waiting for the renderer's pipelines: start it once they are.
        if (app.state == AppState::Starting && app.nv2a_renderer.pipelines_ready()) app.start_emu();

        // A title rebooting into another image (XLaunchNewImage): boot it,
        // or the disc image when it is a blocked title update.
        if (app.state == AppState::Running && app.emu_thread.halted() &&
            app.boot_mode == systems::xbox::BootMode::Hle && app.sys.hle_heap.relaunch.pending)
            app.relaunch();

        // A title update the file system kept out: say so once a title.
        if (app.state == AppState::Running && app.boot_mode == systems::xbox::BootMode::Hle) {
            const uint32_t blocks = app.sys.hle_heap.fs.title_update_blocks();
            if (blocks > app.title_update_blocks_seen) {
                if (app.title_update_blocks_seen == 0) {
                    app.log("[ui] Title update blocked (Settings > Patches > Title updates)");
                    app.ui.notify("Title update blocked (Settings > Patches)");
                }
                app.title_update_blocks_seen = blocks;
            }
        }

        if (app.state == AppState::Running && !app.emu_thread.halted()) app.watch_title();
        app.tick_front_panel();   // before the halt check: a power-off halts too

        // Check if emulation thread reported a halt
        if (app.state == AppState::Running && app.emu_thread.halted()) {
            app.state = AppState::Halted;
            app.capture_mouse(false);
            char msg[128];
            snprintf(msg, sizeof(msg), "[emu] Halted: EIP=0x%08X EAX=0x%08X",
                     app.emu_thread.halt_eip(), app.emu_thread.halt_eax());
            app.log(msg);
            app.show_stop(app.stop_facts());
        }

        // Update window title when runtime XBE metadata arrives (I/O read interception).
        if (app.state == AppState::Running
            && app.nbox->io.xbe_title_ready.load(std::memory_order_acquire)
            && last_window_title != app.nbox->io.xbe_title) {
            last_window_title = app.nbox->io.xbe_title;
            app.title = last_window_title;
            std::string caption = "Xermu \xe2\x80\x94 " + last_window_title;
            SDL_SetWindowTitle(window, caption.c_str());
        }

        // Input: keys reach the guest while a title runs, the window has
        // focus and no ImGui widget wants them; the mouse only when captured.
        const uint64_t ticks = SDL_GetTicksNS();
        const float dt = std::clamp(float(double(ticks - last_ticks) * 1e-9), 1e-4f, 0.1f);
        // The UI thread held up (a blocking call on it): say so, it shows as
        // a frozen window.  Not for the first frames (the window comes up).
        if (frame_number > 2 && ticks - last_ticks > 250'000'000ull) {
            char msg[96];
            snprintf(msg, sizeof msg, "[ui] the window did not update for %.0f ms",
                     double(ticks - last_ticks) * 1e-6);
            app.log(msg);
            xlog::print(xlog::Level::warning, "%s\n", msg);
        }
        last_ticks = ticks;
        // (The scripted test's gamepads: by its focus lines, SDL's dummy
        // video driver gives the window no input focus.)
        app.update_input(dt, focused || (app.script && app.window_focused));

        // A gamepad drives ImGui's nav while the UI is in front: the
        // library, the controller menu, the settings, the browser, an error.
        // Not while a binding is captured or a press the UI acted on is held.
        // Over a running title the UI pauses it and has the pad
        // (update_input), however it was opened (pad, F2, the menu bar).
        {
            const bool over = app.ui.show_quick_menu || app.ui.show_settings || app.ui.browser.open || app.library_over_title ||
                              app.ui.confirm_restart || app.ui.show_shortcuts;
            if (over && !app.ui_over_title) app.pause_for_ui();
            app.ui_over_title = over;
            if (app.ui.rebind.active) app.pads_wait_release = true;
            const frontend::UiState& u = app.ui;
            const bool ui_front = app.state == AppState::Menu || app.library_over_title || u.show_quick_menu || u.show_settings ||
                                  u.browser.open || !u.error_title.empty() || u.confirm_restart || u.show_shortcuts;
            if (ui_front && !u.rebind.active && !app.pads_wait_release)
                io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
            else
                io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;
        }

        // The UI scale's inputs changed (settings, display, window size): the new
        // font texture (the backend's upload waits for the queue: under the
        // GPU lock, as the emulation thread's submissions).
        if (const float want = ui_scale_want();
            want != app.ui.ui_scale) {
            set_ui_scale(want);
            systems::xbox::RendererLock g(&app.gpu_lock);
            ImGui_ImplVulkan_CreateFontsTexture();
        }

        // UI
        ImGui_ImplVulkan_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        // Overlay numbers, over half-second windows: frames presented, the
        // device clock against the wall clock (1 = real-time speed), and the
        // activity (ActivityTotals).
        {
            const uint64_t dev = app.state == AppState::Running && app.sys.hw
                ? std::atomic_ref<uint64_t>(app.sys.hw->device_time).load(std::memory_order_relaxed) : 0;
            if (stats_start == 0 || dev < stats_dev) {
                stats_start = ticks; stats_dev = dev; stats_frames = 0; stats_act = activity_totals();
            }
            ++stats_frames;
            const double secs = double(ticks - stats_start) * 1e-9;
            if (secs >= 0.5) {
                app.ui.host_fps = float(stats_frames / secs);
                app.ui.emu_speed = dev && !app.paused ? float(double(dev - stats_dev) / systems::xbox::DEVICE_TICKS_PER_SECOND / secs) : 0.0f;
                const ActivityTotals now = activity_totals();
                activity_rates(app.ui, stats_act, now, secs, app.paused || !dev);
                stats_start = ticks; stats_dev = dev; stats_frames = 0; stats_act = now;
            }
        }

        frontend::UiState& ui = app.ui;
        ui.begin_frame();
        ui.running = app.state != AppState::Menu;
        ui.library_over_title = app.library_over_title;
        app.update_netplay();
        ui.networked_play = app.networked_play();
        ui.started_with = app.state != AppState::Menu ? &app.started_with : nullptr;
        app.poll_library_scan();
        app.poll_unpack();
        ui.halted = app.state == AppState::Halted;
        ui.paused = app.paused;
        ui.menu_paused = app.menu_paused;
        ui.shader_progress = app.state == AppState::Starting ? app.nv2a_renderer.pipeline_progress() : -1.0f;
        ui.shader_seconds = float(app.nv2a_renderer.pipeline_build_seconds());
        ui.tray_open = app.state == AppState::Running && app.panel.tray_open();
        ui.tray_busy = app.media.busy();
        {
            frontend::DiscSet next = app.discs;
            next.current = next.empty() ? -1 : (next.current + 1) % int(next.discs.size());
            ui.next_disc = next.label();
        }
        ui.power_pending = app.power.pending();
        ui.fast_disc_effect = app.state == AppState::Menu || !app.sys.hw ? -1
                              : app.sys.hw->ide_timing == systems::xbox::IdeTiming::Instant ? 1 : 0;
        ui.video_standard_now.clear();
        if (app.state != AppState::Menu && app.sys.hw) {
            const int vi = frontend::video_standard_index(systems::xbox::video_standard_name(app.sys.hw->video_standard));
            if (vi > 0) ui.video_standard_now = frontend::kVideoStandards[vi].label;
        }
        ui.network_on = (app.network_env ? systems::xbox::network_mode_from_env() != systems::xbox::NetworkMode::Off
                                         : app.settings.network_nat) ||
                        systems::xbox::online_session_active();
        ui.no_av_pack = app.state != AppState::Menu && app.sys.hw &&
                        app.sys.hw->smbus.smc.av_pack == chip::pic16lc_smc::AVPACK_NONE;
        ui.mouse_captured = app.mouse_captured;
        ui.title = app.title;
        ui.board_running = app.state != AppState::Menu && app.sys.hw ? int(app.sys.hw->board.board) : -1;
        ui.status = app.status;
        // The Network section's status line and restart hint (only while it can show).
        if (ui.show_settings) {
            ui.net_status = {};
            if (ui.running && app.sys.hw) {
                systems::xbox::XboxHardware& hw = *app.sys.hw;
                ui.net_status.nat = hw.net != nullptr;
                ui.net_status.link_up =
                    (std::atomic_ref<uint16_t>(hw.nvnet.phy[systems::xbox::nvnet::MII_BMSR]).load(std::memory_order_relaxed) &
                     systems::xbox::nvnet::BMSR_LINK) != 0;
                if (hw.net) {
                    const systems::xbox::NetBackend::Status st = hw.net->status();
                    ui.net_status.dhcp_leased = st.dhcp_leased;
                    ui.net_status.dns_answered = st.dns_answered;
                    ui.net_status.dns_failed = st.dns_failed;
                    ui.net_status.udp_in = st.udp_in;
                    ui.net_status.udp_out = st.udp_out;
                    ui.net_status.tcp_connects = st.tcp_connects;
                    ui.net_status.last_error = st.last_error;
                }
            }
        }
        ui.gamepads.clear();
        for (SDL_Gamepad* g : app.gamepads) {
            const char* n = SDL_GetGamepadName(g);
            ui.gamepads.push_back(n ? n : "Gamepad");
        }
        if (app.script && app.script->status() == frontend::UiScript::Status::Running) {
            const frontend::UiScriptLine* at = app.script->current();
            const int line = at ? at->number : 0;
            switch (app.script->tick(script_host, SDL_GetTicks())) {
            case frontend::UiScript::Status::Running:
                if (const frontend::UiScriptLine* now = app.script->current(); now && now->number != line)
                    xlog::print(xlog::Level::info, "[ui-script] line %d: %s %s\n", now->number, now->verb.c_str(), now->arg.c_str());
                break;
            case frontend::UiScript::Status::Passed:
                xlog::print(xlog::Level::info, "[ui-script] PASS (%s)\n", app.script->message().c_str());
                quit = true;
                break;
            case frontend::UiScript::Status::Failed:
                xlog::print(xlog::Level::error, "[ui-script] FAIL %s\n", app.script->message().c_str());
                // What the frontend saw last (its log lines), for the failure.
                xlog::print(xlog::Level::error, "[ui-script] state %s; the frontend's last log lines:\n",
                            app.state == AppState::Menu ? "menu" : app.state == AppState::Running ? "running"
                            : app.state == AppState::Starting ? "starting" : "halted");
                for (size_t i = app.log_lines.size() > 12 ? app.log_lines.size() - 12 : 0; i < app.log_lines.size(); ++i)
                    xlog::print(xlog::Level::error, "[ui-script]   %s\n", app.log_lines[i].c_str());
                exit_code = 1;
                quit = true;
                break;
            }
        }
        if (app.state == AppState::Menu || app.library_over_title) frontend::draw_library(ui);
        else frontend::draw_running_bar(ui);
        frontend::draw_settings(ui);
        frontend::draw_patches(ui);
        frontend::draw_log_window(ui);
        frontend::draw_overlay(ui);
        frontend::draw_quick_menu(ui);
        frontend::draw_file_browser(ui);
        frontend::draw_toasts(ui);
        frontend::draw_alerts(ui);
        frontend::draw_error(ui);
        frontend::draw_shortcuts(ui);
        frontend::draw_restart_confirm(ui);
        frontend::draw_boot_files(ui);
        ImGui::Render();

        app.kbm_allowed = app.state == AppState::Running && !app.library_over_title && focused && !ui.rebind.active &&
                          (app.mouse_captured || !io.WantCaptureKeyboard);

        // Requests from the UI (one that ends a recorded title after its last picture).
        if (end_act && end_taken) { ui.act = std::move(*end_act); end_act.reset(); end_taken = false; }
        else if (defer_end(ui.act)) ui.act = {};
        const auto& act = ui.act;
        if (act.settings_changed) app.mark_settings();
        audio_machine_notices(ui);
        if (act.audio_changed)
            if (std::string m = audio_settings_changed(app.settings, ui); !m.empty()) ui.notify(m);
        if (act.log_changed) apply_log_settings();
        if (act.open_log_folder && !ui.log_file_path.empty()) {
            // file:// URL of the folder (forward slashes, a leading / before a drive letter).
            std::string dir = frontend::path_to_utf8(frontend::path_from_utf8(ui.log_file_path).parent_path());
            for (char& c : dir) if (c == '\\') c = '/';
            if (dir.empty() || dir[0] != '/') dir = "/" + dir;
            std::string url = "file://";
            for (char c : dir) url += c == ' ' ? std::string("%20") : c == '%' ? std::string("%25") : c == '#' ? std::string("%23") : std::string(1, c);
            if (!SDL_OpenURL(url.c_str()))
                xlog::print(xlog::Level::warning, "[log] cannot open %s: %s\n", dir.c_str(), SDL_GetError());
        }
        if (act.remove_stale) app.remove_stale();
        if (act.library_changed || act.rescan) { app.save_settings(); app.rescan_library(); }
        if (act.open_xbe) app.request_pick(DIALOG_XBE);
        if (act.browse_eeprom) app.request_pick(DIALOG_EEPROM);
        if (act.browse_eeprom_key) app.request_pick(DIALOG_EEPROM_KEY);
        if (act.browse_dvd) app.request_pick(DIALOG_DVD);
        if (act.browse_hdd) app.request_pick(DIALOG_HDD);
        if (act.browse_hdd_dir) app.request_pick(DIALOG_HDD_DIR);
        if (act.convert_hdd && !app.ui.running)
            app.hdd_convert.start(app.settings.hdd_image, frontend::qcow2_path_for(app.settings.hdd_image),
                                  app.ui.hdd_convert_delete);
        poll_hdd_convert(app);
        if (act.setup_bios_files) app.bios_setup();
        if (act.import_patch_archive) app.request_pick(DIALOG_PATCH_ARCHIVE);
        if (act.import_patch_folder) app.request_pick(DIALOG_PATCH_FOLDER);
        if (act.browse_folder) app.request_pick(DIALOG_FOLDER);
        if (act.browse_dashboard_folder) app.request_pick(DIALOG_DASHBOARD_FOLDER);
        if (act.browse_dashboard_archive) app.request_pick(DIALOG_DASHBOARD_ARCHIVE);
        if (act.dashboards_changed) app.scan_dashboards();
        app.poll_dashboards();
        if (act.picked_kind) { app.picked(act.picked_kind, act.picked_path); app.pads_wait_release = true; }
        app.bios_poll();
        if (act.quit || app.quit_requested || xermu::stop_requested()) quit = true;
        if (act.fullscreen) want_fullscreen = true;
        if (act.pause) app.toggle_pause();
        if (act.menu_pause) {
            // From the controller menu (which holds the title while open):
            // Pause keeps it paused once the menu closes, Resume lets it go.
            if (app.paused && app.menu_paused) app.menu_paused = false;
            else if (app.paused) { app.background_paused = app.pad_paused = false; app.menu_paused = true; }
            else app.toggle_pause();
        }
        if (act.screenshot) app.screenshot_requested = true;
        if (act.library && app.state != AppState::Menu) app.show_library();
        if (act.back_to_title) app.back_to_title();
        if (act.stop_title && app.state != AppState::Menu) { app.stop_title(); app.log("[ui] Stopped the title"); }
        if (act.restart && app.state != AppState::Menu && app.last.kind != Launch::Kind::None) app.boot(app.last);
        if (act.extra_boot >= 0) app.extra_boot(act.extra_boot);
        if (act.eject) app.eject();
        if (act.next_disc) app.next_disc();
        if (act.insert_disc) app.request_pick(DIALOG_INSERT);
        if (act.power) app.press_power();
        if (act.force_stop && app.state != AppState::Menu) { app.stop_title(); app.log("[ui] Stopped (no power-off answer)"); }
        if (act.keep_waiting) app.power.keep_waiting(SDL_GetTicks());
        if (act.display_changed) app.apply_display();
        if (act.av_pack_changed && app.state == AppState::Running && app.sys.hw) {
            // A cable swap: the SMC reports it; the title keeps its mode.
            const int pack = std::max(frontend::av_pack_index(app.settings.av_pack), 0);
            const uint8_t smc = frontend::kAvPacks[pack].smc;
            app.post([smc](systems::xbox::XboxSystem& s) { if (s.hw) s.hw->smbus.smc.set_av_pack(smc); });
            ui.notify(std::string("AV pack: ") + frontend::kAvPacks[pack].label + " (the title keeps its video mode until it restarts)");
        }
        if (act.cancel_unpack) app.cancel_unpack();
        if (!act.launch.empty()) app.launch_xbe(act.launch);
        if (want_fullscreen) {
            const bool fs = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
            SDL_SetWindowFullscreen(window, !fs);
        }
        // The controller menu paused the title: resume once the menu and
        // what it opened (settings, browser) are closed.
        if (app.menu_paused && !ui.show_quick_menu && !ui.show_settings && !ui.browser.open && !app.library_over_title &&
            !ui.confirm_restart && !ui.show_shortcuts) {
            app.menu_paused = false;
            app.set_paused(false);
            app.pads_wait_release = true;
        }
        if (app.settings_dirty && SDL_GetTicks() - app.settings_dirty_ms > 500) app.save_settings();

        // Vulkan rendering
        if (swapchain_stale) {
            if (!create_swapchain(vk, window)) { SDL_Delay(16); continue; }   // minimized
            swapchain_stale = false;
        }
        // A lost device (gpu/gpu_fault.hpp): nothing can be drawn any more.
        // Say so once in a desktop message box (ImGui needs the GPU), then
        // only keep the window responsive until it is closed.
        if (systems::xbox::gpu_fault::take_notice()) {
            app.set_paused(true);
            const std::string text = systems::xbox::gpu_fault::notice_text();
            app.log("[ui] Vulkan device lost (see the log)");
            ui.error("The GPU driver reset the device", text);
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Xermu: GPU device lost", text.c_str(), window);
        }
        if (systems::xbox::gpu_fault::device_lost()) { SDL_Delay(16); continue; }
        uint32_t fi = vk.current_frame;
        // Bounded waits (2 s slices): a lost device ends them.
        {
            VkResult wr;
            for (uint32_t slice = 1; (wr = vkWaitForFences(vk.device, 1, &vk.in_flight[fi], VK_TRUE,
                                                           2'000'000'000ull)) == VK_TIMEOUT; ++slice) {
                systems::xbox::gpu_fault::report_fence_timeout("presenter fence", 2.0 * slice);
                if (systems::xbox::gpu_fault::fence_wait_gives_up("the presenter's vkWaitForFences", 2.0 * slice)) break;
            }
            if (wr == VK_TIMEOUT) continue;   // (gave up: the device counts as lost)
            if (wr == VK_ERROR_DEVICE_LOST) { systems::xbox::gpu_fault::report_device_lost("the presenter's vkWaitForFences"); continue; }
        }

        uint32_t img_idx;
        VkResult acq = VK_SUCCESS;
        if (vk.headless) img_idx = fi % vk.image_count;
        else acq = vkAcquireNextImageKHR(vk.device, vk.swapchain, UINT64_MAX,
                                         vk.image_available[fi], VK_NULL_HANDLE, &img_idx);
        if (acq == VK_ERROR_DEVICE_LOST) { systems::xbox::gpu_fault::report_device_lost("vkAcquireNextImageKHR"); continue; }
        if (acq == VK_ERROR_OUT_OF_DATE_KHR) {
            swapchain_stale = true;
            continue;
        }
        if (acq == VK_SUBOPTIMAL_KHR) swapchain_stale = true;
        vkResetFences(vk.device, 1, &vk.in_flight[fi]);

        VkCommandBuffer cmd = vk.cmd_buffers[fi];
        vkResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo begin = {};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &begin);

        // NV2A: the GPU pusher consumes the pending push buffer (and draws
        // what it finds); scanout below reads the framebuffer from RAM.
        const bool has_display = app.state != AppState::Menu && app.sys.hw && app.nv2a_renderer.guest_ram;
        // The pusher runs on the emulation thread (EmuThread::request_gpu_pusher).
        if (has_display && app.state == AppState::Running) {
            // (A guest kernel idling in a long slice does not wait for it:
            // its HLT runs the pusher, Nv2aState::sync_for_halt.)
            const bool on_emu_thread = app.emu_thread.request_gpu_pusher();
            app.pusher_sync.prepare_display();
            systems::xbox::RendererLock g(&app.gpu_lock);
            if (!on_emu_thread && !app.sys.hw->nv2a.pusher_input) {   // (the lag model runs it at kicks)
                app.sys.hw->nv2a.s0.runs_by_cause[systems::xbox::Nv2aS0Stats::UI_FRAME].add();
                systems::xbox::run_gpu_pusher(app.nv2a_renderer, app.sys.hw->nv2a);
            }
            systems::xbox::update_display(app.nv2a_renderer, app.sys.hw->nv2a);
            app.nv2a_renderer.sync_ram_to_gpu();
        }

        VkClearValue clear = {{{0.1f, 0.1f, 0.12f, 1.0f}}};
        VkRenderPassBeginInfo rp_begin = {};
        rp_begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rp_begin.renderPass = vk.render_pass;
        rp_begin.framebuffer = vk.framebuffers[img_idx];
        rp_begin.renderArea.extent = vk.swapchain_extent;
        rp_begin.clearValueCount = 1;
        rp_begin.pClearValues = &clear;
        vkCmdBeginRenderPass(cmd, &rp_begin, VK_SUBPASS_CONTENTS_INLINE);

        // NV2A: scanout Xbox framebuffer to swapchain (inside render pass).
        if (has_display && !ui.no_av_pack)   // no cable: no picture
            app.nv2a_renderer.scanout(cmd, vk.swapchain_extent);

        // The screenshot hotkey captures the title's picture alone: this
        // frame goes out without the UI.
        bool user_shot_now = false;
        if (app.screenshot_requested) {
            app.screenshot_requested = false;
            if (!has_display) ui.notify("Start a title to take a screenshot");
            else if (!vk.swapchain_readable) ui.notify("Screenshots are not possible on this display");
            else if (!user_shot.buffer) user_shot_now = true;
        }

        bool end_now = false;
        if (!end_taken && (end_act || quit)) {
            end_taken = true;
            end_now = app.recorder.on() && app.state != AppState::Menu;
        }

        // ImGui overlay on top of scanout.
        if (!user_shot_now && !end_now) ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cmd);

        vkCmdEndRenderPass(cmd);
        ++frame_number;
        const bool take_shot = !shot.path.empty() && frame_number >= shot.frames && !shot.recorded;
        if (take_shot && !(vk.swapchain_readable && record_screenshot(vk, shot, cmd, img_idx))) {
            xlog::print(xlog::Level::error, "[ui] screenshot not possible on this swapchain\n");
            quit = true;
        }
        if (!app.script_shot_path.empty() && !user_shot_now && !script_shot.recorded) {
            script_shot.path = app.script_shot_path;
            app.script_shot_path.clear();
            if (!(vk.swapchain_readable && record_screenshot(vk, script_shot, cmd, img_idx))) {
                discard_screenshot(vk, script_shot);
                xlog::print(xlog::Level::error, "[ui-script] screenshot not possible on this swapchain\n");
            }
        }
        if (user_shot_now) {
            user_shot.path = screenshot_path(app.pref_dir, app.title);
            if (user_shot.path.empty() || !record_screenshot(vk, user_shot, cmd, img_idx)) {
                discard_screenshot(vk, user_shot);
                ui.notify("Screenshot failed: cannot create the screenshots folder or buffer");
            }
        }
        if (end_now) {
            end_us = app.rec_us();
            std::string png = app.recorder.path();
            if (png.size() > 4 && png.compare(png.size() - 4, 4, ".txt") == 0) png.resize(png.size() - 4);
            end_shot.path = png + ".png";
            if (!(has_display && vk.swapchain_readable && record_screenshot(vk, end_shot, cmd, img_idx))) {
                discard_screenshot(vk, end_shot);
                end_line("no picture");
            }
        }
        vkEndCommandBuffer(cmd);

        VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo submit = {};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.waitSemaphoreCount = vk.headless ? 0 : 1;
        submit.pWaitSemaphores = &vk.image_available[fi];
        submit.pWaitDstStageMask = &wait_stage;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        submit.signalSemaphoreCount = vk.headless ? 0 : 1;
        submit.pSignalSemaphores = vk.headless ? nullptr : &vk.render_finished[img_idx];
        systems::xbox::RendererLock queue_lock(&app.gpu_lock);
        if (vkQueueSubmit(vk.queue, 1, &submit, vk.in_flight[fi]) == VK_ERROR_DEVICE_LOST) {
            queue_lock.unlock();
            systems::xbox::gpu_fault::report_device_lost("the presenter's vkQueueSubmit");
            continue;
        }

        if (vk.headless) {   // nothing to present; about 60 frames a second
            queue_lock.unlock();
            SDL_Delay(16);
        }
        VkPresentInfoKHR present = {};
        present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        present.waitSemaphoreCount = 1;
        present.pWaitSemaphores = &vk.render_finished[img_idx];
        present.swapchainCount = 1;
        present.pSwapchains = &vk.swapchain;
        present.pImageIndices = &img_idx;
        VkResult pres = vk.headless ? VK_SUCCESS : vkQueuePresentKHR(vk.queue, &present);
        if (!vk.headless) queue_lock.unlock();
        if (pres == VK_ERROR_DEVICE_LOST) { systems::xbox::gpu_fault::report_device_lost("vkQueuePresentKHR"); continue; }
        if (pres == VK_ERROR_OUT_OF_DATE_KHR || pres == VK_SUBOPTIMAL_KHR) swapchain_stale = true;

        if (shot.recorded && shot.buffer) {
            const bool ok = write_screenshot(vk, shot);
            // --screenshot-ui: the result is the output asked for.
            xlog::console("[ui] screenshot %s: %s (%ux%u)\n", ok ? "written" : "FAILED", shot.path.c_str(),
                          vk.swapchain_extent.width, vk.swapchain_extent.height);
            quit = true;
        }
        if (script_shot.recorded && script_shot.buffer) {
            bool ok;
            {
                systems::xbox::RendererLock g(&app.gpu_lock);
                ok = write_screenshot(vk, script_shot);
            }
            xlog::print(xlog::Level::info, "[ui-script] screenshot %s: %s (%ux%u)\n", ok ? "written" : "FAILED",
                        script_shot.path.c_str(), vk.swapchain_extent.width, vk.swapchain_extent.height);
            script_shot.recorded = false;
            app.script_shot_done = ok;
        }
        if (user_shot.recorded && user_shot.buffer) {
            bool ok;
            {
                systems::xbox::RendererLock g(&app.gpu_lock);   // the queue is shared with the pusher
                ok = write_screenshot(vk, user_shot);
            }
            app.log(((ok ? "[ui] Screenshot saved: " : "[ui] Screenshot FAILED: ") + user_shot.path).c_str());
            ui.notify(ok ? "Screenshot saved: " + user_shot.path : "Screenshot failed: " + user_shot.path);
            user_shot.recorded = false;
        }
        if (end_shot.recorded && end_shot.buffer) {
            bool ok;
            {
                systems::xbox::RendererLock g(&app.gpu_lock);
                ok = write_screenshot(vk, end_shot);
            }
            end_shot.recorded = false;
            end_line(ok ? frontend::path_to_utf8(frontend::path_from_utf8(end_shot.path).filename()) : "no picture");
            app.log(((ok ? "[ui] The title's last picture: " : "[ui] The title's last picture FAILED: ") + end_shot.path).c_str());
        }

        vk.current_frame = (fi + 1) % VulkanContext::FRAMES;
    }

    // Cleanup
    xermu::log_stop_request();
    app.end_recording(app.rec_us(), "no picture");   // a quit that drew no last frame
    app.library_scan.cancel();   // ends at its next archive
    app.cancel_unpack();         // ends at its next file
    if (app.settings_dirty) app.save_settings();
    app.log_run_time();
    app.emu_thread.stop();
    app.pusher_sync.lag_stop();   // (the render thread)
    audio_shutdown();
    app.stop_rumble();
    for (SDL_Gamepad* g : app.gamepads) SDL_CloseGamepad(g);
    app.gamepads.clear();
    vkDeviceWaitIdle(vk.device);
    app.nv2a_renderer.destroy();
    // The machine, then its hard disk (a qcow2 image writes what it gathered
    // and returns its reservation): before the early exit below can skip it.
    app.sys.shutdown();
    app.title_disk.disk.reset();
    app.title_disk.file.close();
    ImGui_ImplVulkan_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    cleanup_vulkan(vk);
    SDL_DestroyWindow(window);
    SDL_Quit();
    // A library scan still in an archive (a solid one can take minutes):
    // end the process now rather than wait, or run the static destructors
    // under it.  What it scanned so far is in the cache already.
    // So does an unpack still decoding a file.
    if (!app.library_scan.wait(500) || app.unpack_running() || app.unpack_thread.joinable()) {
        std::fflush(nullptr);
        xermu::stop_finished();
        std::_Exit(exit_code);
    }
    return exit_code;
}
