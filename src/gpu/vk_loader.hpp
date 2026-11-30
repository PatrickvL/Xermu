#pragma once
// ---------------------------------------------------------------------------
// vk_loader.hpp — load the Vulkan library and create the instance the same
// way in the frontend and in headless capture.
//
// macOS has no system Vulkan: the app bundle carries MoltenVK
// (Contents/Frameworks/libMoltenVK.dylib), loaded first, then whatever volk
// finds (a Vulkan SDK or Homebrew loader).  MoltenVK is a "portability"
// implementation: behind a Vulkan loader its devices are listed only when
// the instance enables VK_KHR_portability_enumeration with the matching
// create flag, and a device that has VK_KHR_portability_subset must have it
// enabled (Nv2aVkRenderer::prepare_device does that).
// ---------------------------------------------------------------------------

#include <volk.h>
#include <cstring>
#include <vector>
#ifdef __APPLE__
#  include <dlfcn.h>
#endif

namespace xvk {

// The library load_library() took from the app bundle (or from next to
// the executable), for SDL to create its Metal surface with the same one
// (SDL_HINT_VULKAN_LIBRARY); nullptr when volk found the library itself.
inline const char*& bundled_library() {
    static const char* path = nullptr;
    return path;
}

// Load Vulkan once.  False when there is no Vulkan library at all.
inline bool load_library() {
    static int state = -1;
    if (state >= 0) return state == 1;
#ifdef __APPLE__
    static const char* const candidates[] = {
        "@executable_path/../Frameworks/libMoltenVK.dylib",   // Xermu.app
        "@executable_path/libMoltenVK.dylib",                 // build tree
    };
    for (const char* c : candidates) {
        void* lib = dlopen(c, RTLD_NOW | RTLD_LOCAL);
        if (!lib) continue;
        auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
        if (!gipa) { dlclose(lib); continue; }
        volkInitializeCustom(gipa);
        bundled_library() = c;
        state = 1;
        return true;
    }
#endif
    state = volkInitialize() == VK_SUCCESS ? 1 : 0;
    return state == 1;
}

inline bool instance_extension_available(const char* name) {
    uint32_t n = 0;
    if (vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr) != VK_SUCCESS) return false;
    std::vector<VkExtensionProperties> exts(n);
    vkEnumerateInstanceExtensionProperties(nullptr, &n, exts.data());
    for (const auto& e : exts)
        if (strcmp(e.extensionName, name) == 0) return true;
    return false;
}

// Instance extensions: `required` (e.g. SDL's surface extensions), plus on
// macOS VK_KHR_portability_enumeration when available (elsewhere it would
// only add non-conformant devices to the choice).  `flags` gets the
// enumerate-portability bit whenever that extension is in the list (SDL's
// Cocoa list has it).
inline std::vector<const char*> instance_extensions(const char* const* required, uint32_t count,
                                                    VkInstanceCreateFlags& flags) {
    std::vector<const char*> out(required, required + count);
    const char* portability = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
    bool listed = false;
    for (const char* e : out) listed = listed || strcmp(e, portability) == 0;
#ifdef __APPLE__
    if (!listed && instance_extension_available(portability)) {
        out.push_back(portability);
        listed = true;
    }
#endif
    if (listed) flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    return out;
}

} // namespace xvk
