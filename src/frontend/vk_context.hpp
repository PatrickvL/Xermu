// vk_context.hpp — the frontend window's Vulkan: a minimal single-queue
// setup for the UI, its swapchain (or images of its own without a display),
// the UI screenshots and `xermu --vulkan-info` (vk_context.cpp).
#pragma once

#include "gpu/nv2a_vk_renderer.hpp"

#include <volk.h>

#include <mutex>
#include <string>
#include <vector>

struct SDL_Window;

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
    bool                     fse_control    = false;   // VK_EXT_full_screen_exclusive on (Windows; create_swapchain)
    uint32_t                 image_count    = 0;
    // No display (SDL's dummy / offscreen video driver, the scripted UI
    // test): no surface or swapchain; the frames go to images of our own.
    bool                     headless       = false;
    std::vector<VkDeviceMemory> headless_memory;

    // Frames in flight.
    static constexpr uint32_t FRAMES = 2;
    VkCommandPool            cmd_pool       = VK_NULL_HANDLE;
    VkCommandBuffer          cmd_buffers[FRAMES] = {};
    // A swapchain image acquired with a fence the window thread waits for,
    // not a semaphore its submission waits for: the queue is the NV2A
    // renderer's too, and a GPU-side wait for the presentation engine held
    // the guest's GPU work behind it (until the window's focus changed).
    VkFence                  image_acquired[FRAMES] = {};
    int                      acquired_image[FRAMES] = {-1, -1};   // acquired, its fence not yet seen (-1: none)
    VkFence                  in_flight[FRAMES] = {};
    uint32_t                 current_frame  = 0;
    systems::xbox::Nv2aVkRenderer::Capabilities caps;           // NV2A renderer paths (prepare_device)
    // The queue's lock, shared with the NV2A renderer (Nv2aVkRenderer::
    // queue_m): held around each use of `queue` here (submit, present,
    // waits for the device), never across a wait for the renderer's lock.
    std::mutex*              queue_lock     = nullptr;
};

// `vk.queue_lock` held (when set) for the scope.
struct QueueLock {
    std::unique_lock<std::mutex> g;
    explicit QueueLock(const VulkanContext& vk) { if (vk.queue_lock) g = std::unique_lock<std::mutex>(*vk.queue_lock); }
    void unlock() { if (g.owns_lock()) g.unlock(); }
};

// --screenshot-ui: copy a swapchain image (after the frame's render pass)
// to a host buffer, then to PNG.
struct UiScreenshot {
    std::string    path;
    int            frames = 10;      // frames to render first
    VkBuffer       buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    bool           recorded = false;
};

bool init_vulkan(VulkanContext& vk, SDL_Window* window);
bool create_render_pass(VulkanContext& vk);
bool create_frame_resources(VulkanContext& vk);
bool create_swapchain(VulkanContext& vk, SDL_Window* window);
void cleanup_vulkan(VulkanContext& vk);
bool record_screenshot(VulkanContext& vk, UiScreenshot& shot, VkCommandBuffer cmd, uint32_t img);
bool write_screenshot(VulkanContext& vk, UiScreenshot& shot);
void discard_screenshot(VulkanContext& vk, UiScreenshot& shot);
// The recorded picture's pixels (B G R x rows), then freed as discard_screenshot.
bool read_screenshot(VulkanContext& vk, UiScreenshot& shot, std::vector<uint8_t>& bgrx, uint32_t& w, uint32_t& h);
std::string screenshot_path(const std::string& pref_dir, const std::string& title);
int vulkan_info();
