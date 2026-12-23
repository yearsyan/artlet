#pragma once

#include "guest/ndk/vulkan_dispatch.hpp"

#include <vector>

namespace artlet::guest::vk {

// One set of ordinary device-local images and a persistent, CPU-visible
// transfer buffer per swapchain. The compositor copies the pixels on publish.
class SwapchainImages {
public:
    SwapchainImages(VkDevice device, VkPhysicalDevice gpu);
    ~SwapchainImages();
    SwapchainImages(const SwapchainImages&) = delete;
    SwapchainImages& operator=(const SwapchainImages&) = delete;

    VkResult create(const VkSwapchainCreateInfoKHR& info);
    VkResult enumerate_images(uint32_t* count, VkImage* out) const;
    VkResult readback(VkQueue queue,
                      uint32_t family,
                      uint32_t index,
                      uint32_t wait_count,
                      const VkSemaphore* waits);
    const uint8_t* pixels() const { return static_cast<const uint8_t*>(mapped_); }

private:
    VkResult allocate(const VkMemoryRequirements& requirements,
                      VkMemoryPropertyFlags required,
                      VkMemoryPropertyFlags preferred,
                      VkDeviceMemory* memory);
    VkResult record(uint32_t family, uint32_t index);
    VkDevice device_;
    VkPhysicalDeviceMemoryProperties properties_{};
    VkExtent2D extent_{};
    std::vector<VkImage> images_;
    std::vector<VkDeviceMemory> backing_;
    VkBuffer buffer_ = VK_NULL_HANDLE;
    VkDeviceMemory memory_ = VK_NULL_HANDLE;
    void* mapped_ = nullptr;
    VkFence fence_ = VK_NULL_HANDLE;
    uint32_t family_ = VK_QUEUE_FAMILY_IGNORED;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    std::vector<VkCommandBuffer> copies_;
    bool bgra_ = false;
    bool opaque_ = false;
};

}  // namespace artlet::guest::vk
