#include "guest/ndk/vulkan_transfer.hpp"

#include <cstdio>

namespace artlet::guest::vk {
namespace {

// Our images are not WSI objects on the host. Keep the guest presentation
// layout in GENERAL between frames, including implicit render pass transitions.
VkImageLayout layout(VkImageLayout value) {
    return value == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR ? VK_IMAGE_LAYOUT_GENERAL : value;
}

const VkImageMemoryBarrier* translate(const VkImageMemoryBarrier* barriers,
                                      uint32_t count,
                                      std::vector<VkImageMemoryBarrier>& scratch) {
    for (uint32_t i = 0; i < count; ++i) {
        if (layout(barriers[i].oldLayout) == barriers[i].oldLayout &&
            layout(barriers[i].newLayout) == barriers[i].newLayout)
            continue;
        if (scratch.empty()) scratch.assign(barriers, barriers + count);
        scratch[i].oldLayout = layout(barriers[i].oldLayout);
        scratch[i].newLayout = layout(barriers[i].newLayout);
    }
    return scratch.empty() ? barriers : scratch.data();
}

}  // namespace

VkResult vkCreateRenderPass(VkDevice device,
                            const VkRenderPassCreateInfo* info,
                            const VkAllocationCallbacks*,
                            VkRenderPass* out) {
    auto copy = *info;
    std::vector<VkAttachmentDescription> attachments;
    if (info->attachmentCount) {
        attachments.assign(info->pAttachments, info->pAttachments + info->attachmentCount);
        for (auto& a : attachments) {
            a.initialLayout = layout(a.initialLayout);
            a.finalLayout = layout(a.finalLayout);
        }
        copy.pAttachments = attachments.data();
    }
    return driver().vkCreateRenderPass(device, &copy, nullptr, out);
}

void vkCmdPipelineBarrier(VkCommandBuffer cmd,
                          VkPipelineStageFlags src,
                          VkPipelineStageFlags dst,
                          VkDependencyFlags flags,
                          uint32_t n,
                          const VkMemoryBarrier* memory,
                          uint32_t nb,
                          const VkBufferMemoryBarrier* buffers,
                          uint32_t ni,
                          const VkImageMemoryBarrier* images) {
    std::vector<VkImageMemoryBarrier> scratch;
    driver().vkCmdPipelineBarrier(cmd, src, dst, flags, n, memory, nb, buffers, ni,
                                  translate(images, ni, scratch));
}

void vkCmdWaitEvents(VkCommandBuffer cmd,
                     uint32_t count,
                     const VkEvent* events,
                     VkPipelineStageFlags src,
                     VkPipelineStageFlags dst,
                     uint32_t n,
                     const VkMemoryBarrier* memory,
                     uint32_t nb,
                     const VkBufferMemoryBarrier* buffers,
                     uint32_t ni,
                     const VkImageMemoryBarrier* images) {
    std::vector<VkImageMemoryBarrier> scratch;
    driver().vkCmdWaitEvents(cmd, count, events, src, dst, n, memory, nb, buffers, ni,
                             translate(images, ni, scratch));
}

SwapchainImages::SwapchainImages(VkDevice device, VkPhysicalDevice gpu)
    : device_(device), gpu_(gpu) {
    driver().vkGetPhysicalDeviceMemoryProperties(gpu, &properties_);
}

SwapchainImages::~SwapchainImages() {
    destroy();
}

void SwapchainImages::destroy() {
    if (!device_) return;
    const auto& vk = driver();
    for (auto& copy : copies_) {
        if (copy.pool) vk.vkDestroyCommandPool(device_, copy.pool, nullptr);
        if (copy.fence) vk.vkDestroyFence(device_, copy.fence, nullptr);
    }
    copies_.clear();
    destroy_staging();
    for (auto image : images_)
        if (image) vk.vkDestroyImage(device_, image, nullptr);
    for (auto mem : backing_)
        if (mem) vk.vkFreeMemory(device_, mem, nullptr);
    device_ = VK_NULL_HANDLE;
}

VkResult SwapchainImages::allocate(const VkMemoryRequirements& requirements,
                                   VkMemoryPropertyFlags required,
                                   VkMemoryPropertyFlags preferred,
                                   VkDeviceMemory* memory, const void* next) {
    VkMemoryAllocateInfo alloc{};
    alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc.pNext = next;
    alloc.allocationSize = requirements.size;
    alloc.memoryTypeIndex = UINT32_MAX;
    for (uint32_t i = 0; i < properties_.memoryTypeCount; ++i) {
        if (!(requirements.memoryTypeBits & (1u << i))) continue;
        auto flags = properties_.memoryTypes[i].propertyFlags;
        if ((flags & required) != required || (flags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT))
            continue;
        alloc.memoryTypeIndex = i;
        if ((flags & preferred) == preferred) break;
    }
    if (alloc.memoryTypeIndex == UINT32_MAX) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    return driver().vkAllocateMemory(device_, &alloc, nullptr, memory);
}

VkResult SwapchainImages::create(const VkSwapchainCreateInfoKHR& info, bool export_images) {
    const auto& vk = driver();
    extent_ = info.imageExtent;
    opaque_ = info.compositeAlpha == VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    bgra_ =
        info.imageFormat == VK_FORMAT_B8G8R8A8_UNORM || info.imageFormat == VK_FORMAT_B8G8R8A8_SRGB;
    if (!export_images) export_fallback_ = "export_extensions_unavailable";
    else if (!supports_export(gpu_, info)) export_fallback_ = "image_format_unsupported";
    images_.resize(info.minImageCount);
    backing_.resize(info.minImageCount);
    copies_.resize(info.minImageCount);

    VkImageCreateInfo image{};
    image.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = info.imageFormat;
    image.extent = {extent_.width, extent_.height, 1};
    image.mipLevels = image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = info.imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    image.sharingMode = info.imageSharingMode;
    image.queueFamilyIndexCount = info.queueFamilyIndexCount;
    image.pQueueFamilyIndices = info.pQueueFamilyIndices;
    VkMemoryRequirements req{};
    for (uint32_t i = 0; i < info.minImageCount; ++i) {
        auto status = vk.vkCreateImage(device_, &image, nullptr, &images_[i]);
        if (status != VK_SUCCESS) return status;
        vk.vkGetImageMemoryRequirements(device_, images_[i], &req);
        status = allocate(req, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &backing_[i]);
        if (status != VK_SUCCESS) return status;
        status = vk.vkBindImageMemory(device_, images_[i], backing_[i], 0);
        if (status != VK_SUCCESS) return status;
    }

    VkFenceCreateInfo fence{};
    fence.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    for (auto& copy : copies_) {
        auto status = vk.vkCreateFence(device_, &fence, nullptr, &copy.fence);
        if (status != VK_SUCCESS) return status;
    }
    return VK_SUCCESS;
}

void SwapchainImages::destroy_staging() {
    const auto& vk = driver();
    if (mapped_) vk.vkUnmapMemory(device_, memory_);
    if (buffer_) vk.vkDestroyBuffer(device_, buffer_, nullptr);
    if (memory_) vk.vkFreeMemory(device_, memory_, nullptr);
    mapped_ = nullptr;
    buffer_ = VK_NULL_HANDLE;
    memory_ = VK_NULL_HANDLE;
}

VkResult SwapchainImages::create_staging() {
    const auto& vk = driver();
    VkMemoryRequirements req{};
    VkBufferCreateInfo buffer{};
    buffer.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    buffer.size = VkDeviceSize(extent_.width) * extent_.height * 4;
    buffer.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    auto status = vk.vkCreateBuffer(device_, &buffer, nullptr, &buffer_);
    if (status != VK_SUCCESS) return status;
    vk.vkGetBufferMemoryRequirements(device_, buffer_, &req);
    status = allocate(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                      VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                      &memory_);
    if (status != VK_SUCCESS) return status;
    status = vk.vkBindBufferMemory(device_, buffer_, memory_, 0);
    if (status != VK_SUCCESS) return status;
    return vk.vkMapMemory(device_, memory_, 0, VK_WHOLE_SIZE, 0, &mapped_);
}

VkResult SwapchainImages::enumerate_images(uint32_t* count, VkImage* out) const {
    return enumerate(count, out, images_.data(), images_.size());
}

VkResult SwapchainImages::record(uint32_t family, uint32_t index, VkImage target) {
    const auto& vk = driver();
    // Other images can still be executing on a different queue family.
    auto& copy = copies_[index];
    if (copy.family != family) {
        if (copy.pool) vk.vkDestroyCommandPool(device_, copy.pool, nullptr);
        copy.pool = VK_NULL_HANDLE;
        copy.family = VK_QUEUE_FAMILY_IGNORED;
        copy.command = VK_NULL_HANDLE;
        copy.staging_recorded = false;
        VkCommandPoolCreateInfo pool{};
        pool.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pool.queueFamilyIndex = family;
        pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        auto status = vk.vkCreateCommandPool(device_, &pool, nullptr, &copy.pool);
        if (status != VK_SUCCESS) return status;
        copy.family = family;
    }
    // Staging destinations are fixed and their commands can be replayed.
    // Exported destinations change with every presentation.
    if (!target && copy.staging_recorded) return VK_SUCCESS;
    copy.staging_recorded = false;
    auto& cmd = copy.command;
    VkResult status;
    if (!cmd) {
        VkCommandBufferAllocateInfo alloc{};
        alloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        alloc.commandPool = copy.pool;
        alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        alloc.commandBufferCount = 1;
        status = vk.vkAllocateCommandBuffers(device_, &alloc, &cmd);
    } else {
        status = vk.vkResetCommandBuffer(cmd, 0);
    }
    if (status != VK_SUCCESS) return status;
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    status = vk.vkBeginCommandBuffer(cmd, &begin);
    if (status != VK_SUCCESS) return status;

    VkImageMemoryBarrier barriers[2]{};
    auto& src = barriers[0];
    src.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    src.srcQueueFamilyIndex = src.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    src.image = images_[index];
    src.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    src.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    src.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    src.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    src.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    auto& dst = barriers[1];
    dst = src;
    dst.image = target;
    dst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    dst.srcAccessMask = 0;
    dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            0, 0, nullptr, 0, nullptr, target ? 2 : 1, barriers);
    const VkImageSubresourceLayers color{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    const VkExtent3D size{extent_.width, extent_.height, 1};
    if (target) {
        if (bgra_) {
            const VkOffset3D end{int32_t(size.width), int32_t(size.height), 1};
            const VkImageBlit blit{color, {{}, end}, color, {{}, end}};
            vk.vkCmdBlitImage(cmd, src.image, src.newLayout, target, dst.newLayout, 1, &blit,
                              VK_FILTER_NEAREST);
        } else {
            const VkImageCopy region{color, {}, color, {}, size};
            vk.vkCmdCopyImage(cmd, src.image, src.newLayout, target, dst.newLayout, 1, &region);
        }
        dst.oldLayout = dst.newLayout;
        dst.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        dst.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        dst.dstAccessMask = 0;
#ifndef __APPLE__
        dst.srcQueueFamilyIndex = family;
        dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
#endif
    } else {
        VkBufferImageCopy region{};
        region.imageSubresource = color;
        region.imageExtent = size;
        vk.vkCmdCopyImageToBuffer(cmd, src.image, src.newLayout, buffer_, 1, &region);
    }
    std::swap(src.oldLayout, src.newLayout);
    src.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    src.dstAccessMask = 0;
    VkMemoryBarrier host{};
    host.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            target ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_HOST_BIT,
                            0, target ? 0 : 1, &host, 0, nullptr, target ? 2 : 1, barriers);
    status = vk.vkEndCommandBuffer(cmd);
    copy.staging_recorded = status == VK_SUCCESS && !target;
    return status;
}

VkResult SwapchainImages::submit(VkQueue queue, uint32_t family, uint32_t index,
                                 uint32_t wait_count, const VkSemaphore* waits, bool layer,
                                 Frame& frame) {
    const auto& vk = driver();
    auto& copy = copies_[index];
    std::unique_ptr<Export> dst;
    // Negotiate before submitting. A failed import must not consume a binary
    // semaphore twice or require the guest to submit another frame.
    if (layer && !export_fallback_) {
        dst = std::make_unique<Export>();
        dst->device = device_;
        frame = export_image(*dst);
        if (!frame) {
            dst.reset();
            export_fallback_ = "image_export_failed";
            std::fprintf(stderr, "[Artlet][Vulkan] image export unavailable, using staging\n");
        }
    }
    if (!frame && !mapped_) {
        auto status = create_staging();
        if (status != VK_SUCCESS) {
            destroy_staging();
            return status;
        }
    }
    auto status = record(family, index, dst ? dst->image : VK_NULL_HANDLE);
    if (status != VK_SUCCESS) return status;
    status = vk.vkResetFences(device_, 1, &copy.fence);
    if (status != VK_SUCCESS) return status;
    std::vector<VkPipelineStageFlags> stages(wait_count, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.waitSemaphoreCount = wait_count;
    submit.pWaitSemaphores = waits;
    submit.pWaitDstStageMask = stages.data();
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &copy.command;
    // Use the same short queue lock as guest submissions and acquire signals.
    status = vkQueueSubmit(queue, 1, &submit, copy.fence);
    if (status == VK_SUCCESS) copy.target = std::move(dst);
    return status;
}

VkResult SwapchainImages::complete(uint32_t index, bool layer, Frame& frame) {
    const auto& vk = driver();
    auto& copy = copies_[index];
    VkResult status;
    do {
        status = vk.vkWaitForFences(device_, 1, &copy.fence, VK_TRUE, UINT64_MAX);
    } while (status == VK_TIMEOUT);
    if (status != VK_SUCCESS) return status;
    // The fence covers the guest waits, copy and release. The imported EGL
    // image now owns its storage independently of this queue and device.
    if (frame) {
        copy.target.reset();
        return VK_SUCCESS;
    }
    VkMappedMemoryRange range{};
    range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
    range.memory = memory_;
    range.size = VK_WHOLE_SIZE;
    status = vk.vkInvalidateMappedMemoryRanges(device_, 1, &range);
    if (status != VK_SUCCESS) return status;
    if (bgra_) {
        auto* p = static_cast<uint8_t*>(mapped_);
        for (size_t i = 0; i < size_t(extent_.width) * extent_.height; ++i, p += 4)
            std::swap(p[0], p[2]);
    }
    if (layer) frame = raster_frame();
    if (!frame && opaque_) {
        auto* p = static_cast<uint8_t*>(mapped_);
        for (size_t i = 0; i < size_t(extent_.width) * extent_.height; ++i) p[4 * i + 3] = 255;
    }
    return VK_SUCCESS;
}

}  // namespace artlet::guest::vk
