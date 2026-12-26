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
    VkResult forget(VkPipelineCache cache, bool merge_source = false);
    VkResult merge(VkDevice device, VkPipelineCache dst, uint32_t count, const VkPipelineCache* src);
    void release(VkDevice device, VkPipelineCache cache);
    VkPipelineCache get(VkPhysicalDevice gpu, VkDevice device, VkPipelineCache guest,
                        std::shared_lock<std::shared_mutex>& use);
    void flush(VkDevice device, bool destroy);

private:
    VkResult wait_import(std::unique_lock<std::mutex>& lock, VkPipelineCache cache);
    void clear_import_locked();
    std::mutex mutex_;
    // Acquire mutex_ before access_ when both are needed. The import worker
    // and explicit driver merge never acquire mutex_ while holding access_.
    std::shared_mutex access_;
    bool stopping_ = false;
    VkPipelineCache importing_ = VK_NULL_HANDLE;
    std::shared_future<VkResult> import_;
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
