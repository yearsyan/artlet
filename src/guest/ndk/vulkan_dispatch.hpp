#pragma once

#include "graphics/vulkan_capabilities.hpp"

#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_ANDROID_KHR
#ifdef __APPLE__
#define VK_USE_PLATFORM_METAL_EXT
#endif
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdint>
#include <type_traits>

namespace artlet::guest::vk {

// Keep host driver entry points private. Android WSI handles are never passed
// to the desktop loader, even if it happens to export the same symbols.
struct Driver {
    const char* error = "loader_unavailable";
    uint32_t api_version = VK_API_VERSION_1_0;
#define ARTLET_VK_Core(name) PFN_##name name = nullptr;
#define ARTLET_VK_Bridge(name) ARTLET_VK_Core(name)
#define ARTLET_VK_Local(name)
#define ARTLET_VK(scope, kind, name) ARTLET_VK_##kind(name)
#include "guest/ndk/vulkan_commands.inc"
#undef ARTLET_VK
#undef ARTLET_VK_Core
#undef ARTLET_VK_Bridge
#undef ARTLET_VK_Local
};

ARTLET_GFX_API const Driver& driver();
ARTLET_GFX_API VkResult create_host_instance(VkApplicationInfo app, VkInstance* out);
ARTLET_GFX_API const char* device_type(VkPhysicalDeviceType type);
ARTLET_GFX_API gfx::VulkanCapabilities inspect_devices(const Driver& vk, VkInstance instance);

#define ARTLET_VK_Core(name)
#define ARTLET_VK_Bridge(name) std::remove_pointer_t<PFN_##name> name;
#define ARTLET_VK_Local(name) ARTLET_VK_Bridge(name)
#define ARTLET_VK(scope, kind, name) ARTLET_VK_##kind(name)
#include "guest/ndk/vulkan_commands.inc"
#undef ARTLET_VK
#undef ARTLET_VK_Core
#undef ARTLET_VK_Bridge
#undef ARTLET_VK_Local

template <class T>
VkResult enumerate(uint32_t* count, T* out, const T* items, uint32_t size) {
    if (!count) return VK_ERROR_INITIALIZATION_FAILED;
    if (!out) {
        *count = size;
        return VK_SUCCESS;
    }
    *count = std::min(*count, size);
    if (*count) std::copy_n(items, *count, out);
    return *count < size ? VK_INCOMPLETE : VK_SUCCESS;
}

struct Enabled {
    uint32_t version = 0;
    uint64_t extensions = 0;
};

void add_device(VkPhysicalDevice gpu,
                VkDevice device,
                const VkDeviceCreateInfo& info,
                Enabled enabled,
                bool export_images);
void remove_device(VkDevice device);
Enabled device_enabled(VkDevice device);
bool has_android_surface(VkInstance instance);

}  // namespace artlet::guest::vk
