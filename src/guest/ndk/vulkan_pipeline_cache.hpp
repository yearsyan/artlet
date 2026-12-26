#pragma once

#include "guest/ndk/vulkan_dispatch.hpp"

#include <future>
#include <memory>
#include <mutex>
#include <shared_mutex>

namespace artlet::guest::vk {

// Track one ordinary transient cache per device. Never persist a guest's
// serialized cache in the host cache directory.
class PipelineCache {
public:
    bool start_import(VkPhysicalDevice gpu, VkDevice device, const VkPipelineCacheCreateInfo& info,
                      VkPipelineCache* out);
    void track(VkPipelineCache cache);
    bool read_snapshot(VkPipelineCache cache, size_t* size, void* data, VkResult& result);
    void forget(VkPipelineCache cache, bool merge_source = false);
    void release(VkDevice device, VkPipelineCache cache);
    VkPipelineCache get(VkPhysicalDevice gpu, VkDevice device, VkPipelineCache guest,
                        std::shared_lock<std::shared_mutex>& use);
    void flush(VkDevice device, bool destroy);

private:
    void finish_import(VkPipelineCache cache, bool merge_source = false);
    void clear_import_locked();
    std::mutex mutex_;
    std::shared_mutex import_access_;
    VkPipelineCache importing_ = VK_NULL_HANDLE;
    std::shared_future<void> import_;
    struct Snapshot {
        std::shared_ptr<const uint8_t[]> bytes;
        size_t size = 0;
        bool visible = false;
    } snapshot_;
    VkPipelineCache owned_ = VK_NULL_HANDLE;
    VkPipelineCache transient_ = VK_NULL_HANDLE;
    bool initialized_ = false;
    bool populated_ = false;
    bool dirty_ = false;
    uint32_t version_ = 0;
};

}  // namespace artlet::guest::vk
