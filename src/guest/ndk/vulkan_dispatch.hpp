#pragma once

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
    bool available = false;
#if defined(__linux__)
    PFN_vkGetPhysicalDeviceImageFormatProperties2 image_format = nullptr;
    PFN_vkGetPhysicalDeviceFormatProperties2 format = nullptr;
#endif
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

const Driver& driver();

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

void add_device(VkPhysicalDevice gpu,
                VkDevice device,
                const VkDeviceCreateInfo& info,
                bool swapchain);
void remove_device(VkDevice device);
bool has_swapchain(VkDevice device);
bool has_android_surface(VkInstance instance);

}  // namespace artlet::guest::vk
