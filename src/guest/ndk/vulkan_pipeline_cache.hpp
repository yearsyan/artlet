#pragma once

#include "guest/ndk/vulkan_dispatch.hpp"

#include <mutex>

namespace artlet::guest::vk {

// Track one ordinary transient cache per device. Applications supplying
// serialized data, querying or merging their own caches retain full control.
class PipelineCache {
public:
    void track(VkPipelineCache cache);
    void forget(VkPipelineCache cache);
    void release(VkDevice device, VkPipelineCache cache);
    VkPipelineCache get(VkPhysicalDevice gpu, VkDevice device, VkPipelineCache guest);
    void flush(VkDevice device, bool destroy);

private:
    std::mutex mutex_;
    VkPipelineCache owned_ = VK_NULL_HANDLE;
    VkPipelineCache transient_ = VK_NULL_HANDLE;
    bool initialized_ = false;
    bool populated_ = false;
    bool dirty_ = false;
    uint32_t version_ = 0;
};

}  // namespace artlet::guest::vk
