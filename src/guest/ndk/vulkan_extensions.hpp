#pragma once

#include "guest/ndk/vulkan_dispatch.hpp"

#include <vector>

namespace artlet::guest::vk {

#ifdef __APPLE__
inline constexpr const char* sharing_extensions[] = {VK_EXT_METAL_OBJECTS_EXTENSION_NAME};
#else
inline constexpr const char* sharing_extensions[] = {
    VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
    VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME};
#endif

// These bits track guest enablement only. Host presentation extensions never
// contribute to the masks returned by the Vulkan procedure queries.
enum Extension : uint64_t {
    SurfaceExt = 1ull << 0, AndroidSurface = 1ull << 1, Surface2 = 1ull << 2,
    Properties2 = 1ull << 3, GroupCreation = 1ull << 4, MemoryCaps = 1ull << 5,
    FenceCaps = 1ull << 6, SemaphoreCaps = 1ull << 7,
    Swapchain = 1ull << 8, Bind2 = 1ull << 9, Requirements2 = 1ull << 10,
    Maintenance1 = 1ull << 11, Maintenance2 = 1ull << 12, Maintenance3 = 1ull << 13,
    Ycbcr = 1ull << 14, DescriptorTemplate = 1ull << 15, Group = 1ull << 16,
    Dedicated = 1ull << 17, DrawParameters = 1ull << 18, Multiview = 1ull << 19,
    Storage16 = 1ull << 20, StorageClass = 1ull << 21, VariablePointers = 1ull << 22,
    RelaxedLayout = 1ull << 23, ExternalMemory = 1ull << 24, ExternalFence = 1ull << 25,
    ExternalSemaphore = 1ull << 26, ImageFormatList = 1ull << 27, MemoryBudget = 1ull << 28,
    MirrorClamp = 1ull << 29, Float16Int8 = 1ull << 30,
    ScalarLayout = 1ull << 31, ViewportLayer = 1ull << 32, AtomicInt64 = 1ull << 33,
    AstcHdr = 1ull << 34, AstcDecode = 1ull << 35, DriverProperties = 1ull << 36,
};

struct Extensions {
    enum class Scope { Instance, Device } scope;
    uint64_t available = 0;
    std::vector<VkExtensionProperties> properties;
    std::vector<const char*> host_names;
    bool export_images = false;
};

Extensions instance_extensions(uint32_t version);
Extensions device_extensions(VkPhysicalDevice gpu);
VkResult enable_extensions(Extensions& extensions, uint32_t count, const char* const* names,
                           Enabled& enabled);
VkResult validate_device_chain(const VkDeviceCreateInfo& info, VkPhysicalDevice gpu, Enabled enabled);
uint32_t device_version(VkPhysicalDevice gpu);
bool trace_vulkan();

}  // namespace artlet::guest::vk
