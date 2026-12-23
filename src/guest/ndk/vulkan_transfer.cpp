#include "guest/ndk/vulkan_transfer.hpp"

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

SwapchainImages::SwapchainImages(VkDevice device, VkPhysicalDevice gpu) : device_(device) {
    driver().vkGetPhysicalDeviceMemoryProperties(gpu, &properties_);
}

SwapchainImages::~SwapchainImages() {
    const auto& vk = driver();
    if (pool_) vk.vkDestroyCommandPool(device_, pool_, nullptr);
    if (fence_) vk.vkDestroyFence(device_, fence_, nullptr);
    if (mapped_) vk.vkUnmapMemory(device_, memory_);
    if (buffer_) vk.vkDestroyBuffer(device_, buffer_, nullptr);
    if (memory_) vk.vkFreeMemory(device_, memory_, nullptr);
    for (auto image : images_)
        if (image) vk.vkDestroyImage(device_, image, nullptr);
    for (auto mem : backing_)
        if (mem) vk.vkFreeMemory(device_, mem, nullptr);
}

VkResult SwapchainImages::allocate(const VkMemoryRequirements& requirements,
                                   VkMemoryPropertyFlags required,
                                   VkMemoryPropertyFlags preferred,
                                   VkDeviceMemory* memory) {
    VkMemoryAllocateInfo alloc{};
    alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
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

VkResult SwapchainImages::create(const VkSwapchainCreateInfoKHR& info) {
    const auto& vk = driver();
    extent_ = info.imageExtent;
    opaque_ = info.compositeAlpha == VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    bgra_ =
        info.imageFormat == VK_FORMAT_B8G8R8A8_UNORM || info.imageFormat == VK_FORMAT_B8G8R8A8_SRGB;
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
    status = vk.vkMapMemory(device_, memory_, 0, VK_WHOLE_SIZE, 0, &mapped_);
    if (status != VK_SUCCESS) return status;
    VkFenceCreateInfo fence{};
    fence.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    return vk.vkCreateFence(device_, &fence, nullptr, &fence_);
}

VkResult SwapchainImages::enumerate_images(uint32_t* count, VkImage* out) const {
    return enumerate(count, out, images_.data(), images_.size());
}

VkResult SwapchainImages::record(uint32_t family, uint32_t index) {
    const auto& vk = driver();
    if (family_ != family) {
        if (pool_) vk.vkDestroyCommandPool(device_, pool_, nullptr);
        pool_ = VK_NULL_HANDLE;
        family_ = VK_QUEUE_FAMILY_IGNORED;
        std::fill(copies_.begin(), copies_.end(), VK_NULL_HANDLE);
        VkCommandPoolCreateInfo pool{};
        pool.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pool.queueFamilyIndex = family;
        auto status = vk.vkCreateCommandPool(device_, &pool, nullptr, &pool_);
        if (status != VK_SUCCESS) return status;
        family_ = family;
    }
    if (copies_[index]) return VK_SUCCESS;
    VkCommandBufferAllocateInfo alloc{};
    alloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    alloc.commandPool = pool_;
    alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc.commandBufferCount = 1;
    VkCommandBuffer cmd{};
    auto status = vk.vkAllocateCommandBuffers(device_, &alloc, &cmd);
    if (status != VK_SUCCESS) return status;
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    status = vk.vkBeginCommandBuffer(cmd, &begin);
    if (status != VK_SUCCESS) return status;

    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = images_[index];
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            0, 0, nullptr, 0, nullptr, 1, &barrier);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {extent_.width, extent_.height, 1};
    vk.vkCmdCopyImageToBuffer(cmd, images_[index], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer_, 1,
                              &region);
    std::swap(barrier.oldLayout, barrier.newLayout);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.dstAccessMask = 0;
    VkMemoryBarrier host{};
    host.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
                            &host, 0, nullptr, 1, &barrier);
    status = vk.vkEndCommandBuffer(cmd);
    if (status == VK_SUCCESS) copies_[index] = cmd;
    return status;
}

VkResult SwapchainImages::readback(
    VkQueue queue, uint32_t family, uint32_t index, uint32_t wait_count, const VkSemaphore* waits) {
    const auto& vk = driver();
    auto status = record(family, index);
    if (status != VK_SUCCESS) return status;
    status = vk.vkResetFences(device_, 1, &fence_);
    if (status != VK_SUCCESS) return status;
    std::vector<VkPipelineStageFlags> stages(wait_count, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.waitSemaphoreCount = wait_count;
    submit.pWaitSemaphores = waits;
    submit.pWaitDstStageMask = stages.data();
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &copies_[index];
    status = vk.vkQueueSubmit(queue, 1, &submit, fence_);
    if (status != VK_SUCCESS) return status;
    status = vk.vkWaitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX);
    if (status != VK_SUCCESS) return status;
    VkMappedMemoryRange range{};
    range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
    range.memory = memory_;
    range.size = VK_WHOLE_SIZE;
    status = vk.vkInvalidateMappedMemoryRanges(device_, 1, &range);
    if (status != VK_SUCCESS) return status;
    if (bgra_ || opaque_) {
        auto* p = static_cast<uint8_t*>(mapped_);
        for (size_t i = 0; i < size_t(extent_.width) * extent_.height; ++i, p += 4) {
            if (bgra_) std::swap(p[0], p[2]);
            if (opaque_) p[3] = 255;
        }
    }
    return VK_SUCCESS;
}

}  // namespace artlet::guest::vk
