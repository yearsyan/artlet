#include "guest/ndk/vulkan_transfer.hpp"

#include <cstring>
#include <unistd.h>

namespace artlet::guest::vk {
namespace {

constexpr VkFormat kExportFormat = VK_FORMAT_R8G8B8A8_UNORM;
constexpr VkImageUsageFlags kExportUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;

}  // namespace

bool SwapchainImages::supports_export(VkPhysicalDevice gpu, const VkSwapchainCreateInfoKHR& info) {
    const auto& vk = driver();
    // Copy RGBA (including encoded sRGB) verbatim. A BGRA blit can swizzle
    // UNORM channels, but blitting sRGB into UNORM would linearize the colors.
    if (info.imageFormat == VK_FORMAT_B8G8R8A8_SRGB) return false;
    const bool blit = info.imageFormat == VK_FORMAT_B8G8R8A8_UNORM;
    if (blit) {
        VkFormatProperties src{};
        vk.vkGetPhysicalDeviceFormatProperties(gpu, info.imageFormat, &src);
        if (!(src.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) return false;
    }
#ifdef __APPLE__
    VkFormatProperties dst{};
    vk.vkGetPhysicalDeviceFormatProperties(gpu, kExportFormat, &dst);
    return !blit || (dst.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT);
#else
    if (!vk.vkGetPhysicalDeviceFormatProperties2 || !vk.vkGetPhysicalDeviceImageFormatProperties2)
        return false;
    VkDrmFormatModifierPropertiesListEXT list{};
    list.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;
    VkFormatProperties2 props{};
    props.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
    props.pNext = &list;
    vk.vkGetPhysicalDeviceFormatProperties2(gpu, kExportFormat, &props);
    std::vector<VkDrmFormatModifierPropertiesEXT> mods(list.drmFormatModifierCount);
    list.pDrmFormatModifierProperties = mods.data();
    vk.vkGetPhysicalDeviceFormatProperties2(gpu, kExportFormat, &props);
    if (std::none_of(mods.begin(), mods.end(), [blit](const auto& m) {
            return m.drmFormatModifier == 0 && m.drmFormatModifierPlaneCount == 1 &&
                   (!blit || (m.drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT));
        })) return false;
    VkPhysicalDeviceImageDrmFormatModifierInfoEXT linear{};
    linear.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT;
    linear.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkPhysicalDeviceExternalImageFormatInfo external{};
    external.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO;
    external.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    external.pNext = &linear;
    VkPhysicalDeviceImageFormatInfo2 query{};
    query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
    query.pNext = &external;
    query.format = kExportFormat;
    query.type = VK_IMAGE_TYPE_2D;
    query.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    query.usage = kExportUsage;
    VkExternalImageFormatProperties memory{};
    memory.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
    VkImageFormatProperties2 out{};
    out.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
    out.pNext = &memory;
    return vk.vkGetPhysicalDeviceImageFormatProperties2(gpu, &query, &out) == VK_SUCCESS &&
           out.imageFormatProperties.maxExtent.width >= info.imageExtent.width &&
           out.imageFormatProperties.maxExtent.height >= info.imageExtent.height &&
           (memory.externalMemoryProperties.externalMemoryFeatures &
            VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT);
#endif
}

SwapchainImages::Export::~Export() {
    if (image) driver().vkDestroyImage(device, image, nullptr);
    if (memory) driver().vkFreeMemory(device, memory, nullptr);
}

SwapchainImages::Frame SwapchainImages::export_image(Export& dst) {
    const auto& vk = driver();
    VkImageCreateInfo image{};
    image.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = kExportFormat;
    image.extent = {extent_.width, extent_.height, 1};
    image.mipLevels = image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.usage = kExportUsage;
    const void* allocation = nullptr;
#ifdef __APPLE__
    auto export_metal = reinterpret_cast<PFN_vkExportMetalObjectsEXT>(
        vk.vkGetDeviceProcAddr(device_, "vkExportMetalObjectsEXT"));
    if (!export_metal) return {};
    VkExportMetalObjectCreateInfoEXT metal{};
    metal.sType = VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECT_CREATE_INFO_EXT;
    metal.exportObjectType = VK_EXPORT_METAL_OBJECT_TYPE_METAL_TEXTURE_BIT_EXT;
    image.pNext = &metal;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
#else
    auto get_fd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(
        vk.vkGetDeviceProcAddr(device_, "vkGetMemoryFdKHR"));
    if (!get_fd) return {};
    // Only offer DRM_FORMAT_MOD_LINEAR. Never guess an opaque ICD's pitch.
    const uint64_t linear = 0;
    VkImageDrmFormatModifierListCreateInfoEXT modifiers{};
    modifiers.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT;
    modifiers.drmFormatModifierCount = 1;
    modifiers.pDrmFormatModifiers = &linear;
    VkExternalMemoryImageCreateInfo external{};
    external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    external.pNext = &modifiers;
    image.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    image.pNext = &external;
    VkMemoryDedicatedAllocateInfo dedicated{};
    dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    VkExportMemoryAllocateInfo memory{};
    memory.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
    memory.handleTypes = external.handleTypes;
    memory.pNext = &dedicated;
    allocation = &memory;
#endif
    if (vk.vkCreateImage(device_, &image, nullptr, &dst.image) != VK_SUCCESS) return {};
#ifndef __APPLE__
    dedicated.image = dst.image;
#endif
    VkMemoryRequirements req{};
    vk.vkGetImageMemoryRequirements(device_, dst.image, &req);
    if (allocate(req, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &dst.memory, allocation) != VK_SUCCESS ||
        vk.vkBindImageMemory(device_, dst.image, dst.memory, 0) != VK_SUCCESS) return {};

    gfx::ahb::ExternalImage source{extent_.width, extent_.height};
#ifdef __APPLE__
    VkExportMetalTextureInfoEXT texture{};
    texture.sType = VK_STRUCTURE_TYPE_EXPORT_METAL_TEXTURE_INFO_EXT;
    texture.image = dst.image;
    texture.plane = VK_IMAGE_ASPECT_COLOR_BIT;
    VkExportMetalObjectsInfoEXT objects{};
    objects.sType = VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECTS_INFO_EXT;
    objects.pNext = &texture;
    export_metal(device_, &objects);
    source.metal_texture = texture.mtlTexture;
#else
    VkSubresourceLayout layout{};
    const VkImageSubresource plane{VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0};
    vk.vkGetImageSubresourceLayout(device_, dst.image, &plane, &layout);
    if (!layout.rowPitch || layout.rowPitch > INT32_MAX || layout.offset > INT32_MAX) return {};
    source.stride = layout.rowPitch;
    source.offset = layout.offset;
    VkMemoryGetFdInfoKHR fd{};
    fd.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
    fd.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    fd.memory = dst.memory;
    if (get_fd(device_, &fd, &source.fd) != VK_SUCCESS) return {};
#endif
    auto* buffer = gfx::ahb::import_image(source);
    if (source.fd >= 0) close(source.fd);
    return buffer ? Frame(buffer, gfx::ahb::release) : Frame{};
}

SwapchainImages::Frame SwapchainImages::raster_frame() {
    // Keep both the latest scene snapshot and older display lists immutable.
    Frame frame;
    for (const auto& entry : raster_pool_) {
        if (entry.use_count() == 1 && gfx::ahb::is_uniquely_owned(entry.get())) {
            frame = entry;
            break;
        }
    }
    if (!frame) {
        gfx::ahb::Buffer* b = nullptr;
        // RGBA_8888, CPU_READ_OFTEN | CPU_WRITE_OFTEN.
        const gfx::ahb::Desc desc{extent_.width, extent_.height, 1, 1, 0x33, 0, 0, 0};
        if (gfx::ahb::allocate(&desc, &b)) return {};
        frame.reset(b, gfx::ahb::release);
        if (raster_pool_.size() < 3) raster_pool_.push_back(frame);
    }
    void* pixels = nullptr;
    if (gfx::ahb::lock(frame.get(), 0x30, -1, nullptr, &pixels)) return {};
    std::memcpy(pixels, mapped_, size_t(extent_.width) * extent_.height * 4);
    if (gfx::ahb::unlock(frame.get(), nullptr)) return {};
    return frame;
}

}  // namespace artlet::guest::vk
