#pragma once

#include "guest/ndk/vulkan_dispatch.hpp"
#include "graphics/hardware_buffer.hpp"

#include <memory>
#include <vector>

namespace artlet::guest::vk {

// The guest can reuse an image after its copy completes. HWUI can replay
// the independent snapshot for an arbitrary time.
class SwapchainImages {
public:
    SwapchainImages(VkDevice device, VkPhysicalDevice gpu);
    ~SwapchainImages();
    SwapchainImages(const SwapchainImages&) = delete;
    SwapchainImages& operator=(const SwapchainImages&) = delete;

    VkResult create(const VkSwapchainCreateInfoKHR& info, bool export_images);
    void destroy();
    VkResult enumerate_images(uint32_t* count, VkImage* out) const;
    using Frame = std::shared_ptr<gfx::ahb::Buffer>;
    // A non-null frame is an imported GPU snapshot, ready only after complete().
    // The single mapped staging destination is submitted and completed inline.
    VkResult submit(VkQueue queue, uint32_t family, uint32_t index, uint32_t wait_count,
                    const VkSemaphore* waits, bool layer, Frame& frame);
    VkResult complete(uint32_t index, bool layer, Frame& frame);
    bool opaque() const { return opaque_; }
    const char* export_fallback() const { return export_fallback_; }
    const uint8_t* pixels() const { return static_cast<const uint8_t*>(mapped_); }

private:
    VkResult allocate(const VkMemoryRequirements& requirements,
                      VkMemoryPropertyFlags required,
                      VkMemoryPropertyFlags preferred,
                      VkDeviceMemory* memory, const void* next = nullptr);
    struct Export {
        VkDevice device;
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        ~Export();
    };
    struct Copy {
        VkFence fence = VK_NULL_HANDLE;
        uint32_t family = VK_QUEUE_FAMILY_IGNORED;
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer command = VK_NULL_HANDLE;
        bool staging_recorded = false;
        std::unique_ptr<Export> target;
    };
    static bool supports_export(VkPhysicalDevice gpu, const VkSwapchainCreateInfoKHR& info);
    Frame export_image(Export& dst);
    Frame raster_frame();
    VkResult create_staging();
    void destroy_staging();
    VkResult record(uint32_t family, uint32_t index, VkImage target);
    VkDevice device_;
    VkPhysicalDevice gpu_;
    VkPhysicalDeviceMemoryProperties properties_{};
    VkExtent2D extent_{};
    std::vector<VkImage> images_;
    std::vector<VkDeviceMemory> backing_;
    VkBuffer buffer_ = VK_NULL_HANDLE;
    VkDeviceMemory memory_ = VK_NULL_HANDLE;
    void* mapped_ = nullptr;
    std::vector<Copy> copies_;
    std::vector<Frame> raster_pool_;
    const char* export_fallback_ = nullptr;
    bool bgra_ = false;
    bool opaque_ = false;
};

}  // namespace artlet::guest::vk
