#include "guest/ndk/vulkan_transfer.hpp"
#include "guest/ndk/vulkan_extensions.hpp"

#include "graphics/host_egl.hpp"
#include "graphics/host_surface_registry.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <unordered_map>

extern "C" void bionic_ANativeWindow_acquire(void*);
extern "C" void bionic_ANativeWindow_release(void*);

namespace artlet::guest::vk {
namespace {

struct Surface {
    uint64_t id;
    ANativeWindow* window;
    Surface(uint64_t id, ANativeWindow* window) : id(id), window(window) {
        bionic_ANativeWindow_acquire(window);
    }
    ~Surface() { bionic_ANativeWindow_release(window); }

    bool size(VkExtent2D& extent) const {
        auto& registry = gfx::HostSurfaceRegistry::instance();
        int32_t w = 0, h = 0;
        if (!registry.is_surface_valid(id) ||
            (!registry.get_consumer_size(window, &w, &h) &&
             !registry.get_surface_size(id, &w, &h)) ||
            w <= 0 || h <= 0)
            return false;
        extent = {uint32_t(w), uint32_t(h)};
        return true;
    }
};

struct Queue {
    VkDevice device;
    VkQueue handle;
    uint32_t family;
    bool graphics;
    // Acquire may signal a semaphore on this queue from a different thread.
    // Serialize internal submits with guest queue operations.
    std::mutex mutex;
};

struct Device {
    VkPhysicalDevice gpu;
    Enabled enabled;
    bool export_images;
    std::shared_ptr<Queue> signal;
};

struct Chain {
    VkDevice device;
    std::shared_ptr<Surface> surface;
    VkExtent2D extent;
    VkExtent2D window_size;
    SwapchainImages images;
    std::mutex mutex;
    std::condition_variable available;
    bool retired = false;
    std::vector<bool> acquired;
    uint32_t next = 0;
    std::mutex transfer;
    std::shared_ptr<gfx::HostEglLayer::SwapState> pacing =
        std::make_shared<gfx::HostEglLayer::SwapState>();

    Chain(VkDevice device,
          VkPhysicalDevice gpu,
          std::shared_ptr<Surface> surface,
          const VkSwapchainCreateInfoKHR& info,
          VkExtent2D size)
        : device(device), surface(std::move(surface)), extent(info.imageExtent), window_size(size),
          images(device, gpu), acquired(info.minImageCount) {}

    ~Chain() { gfx::HostSurfaceRegistry::instance().replace_producer(surface->id, this, nullptr); }

    VkResult check_size() const {
        VkExtent2D current;
        if (!surface->size(current)) return VK_ERROR_SURFACE_LOST_KHR;
        if (current.width != window_size.width || current.height != window_size.height)
            return VK_ERROR_OUT_OF_DATE_KHR;
        return VK_SUCCESS;
    }

    bool retire() {
        std::lock_guard lock(mutex);
        if (retired) return false;
        retired = true;
        available.notify_all();
        gfx::HostEglLayer::instance().cancel_swap(pacing);
        return true;
    }

    void release(uint32_t index) {
        std::lock_guard lock(mutex);
        acquired[index] = false;
        available.notify_one();
    }
};

// Object ownership is independent of the registry lock. Never hold it across
// driver waits, ANativeWindow release or a callback into the compositor.
struct Objects {
    std::mutex mutex;
    std::unordered_map<VkSurfaceKHR, std::shared_ptr<Surface>> surfaces;
    std::unordered_map<VkSwapchainKHR, std::shared_ptr<Chain>> chains;
    std::unordered_map<VkDevice, std::shared_ptr<Device>> devices;
    std::unordered_map<VkQueue, std::shared_ptr<Queue>> queues;

    template <class Map, class Handle>
    typename Map::mapped_type get(const Map& map, Handle key) {
        std::lock_guard lock(mutex);
        auto it = map.find(key);
        return it == map.end() ? nullptr : it->second;
    }
};

Objects& objects() {
    static auto* registry = new Objects;
    return *registry;
}

std::shared_ptr<Surface> surface_for(VkSurfaceKHR handle) {
    return objects().get(objects().surfaces, handle);
}
std::shared_ptr<Chain> chain_for(VkSwapchainKHR handle) {
    return objects().get(objects().chains, handle);
}
std::shared_ptr<Device> device_for(VkDevice handle) {
    return objects().get(objects().devices, handle);
}
std::shared_ptr<Queue> queue_for(VkQueue handle) {
    return objects().get(objects().queues, handle);
}

std::vector<VkQueueFamilyProperties> families(VkPhysicalDevice gpu) {
    uint32_t count = 0;
    driver().vkGetPhysicalDeviceQueueFamilyProperties(gpu, &count, nullptr);
    std::vector<VkQueueFamilyProperties> result(count);
    driver().vkGetPhysicalDeviceQueueFamilyProperties(gpu, &count, result.data());
    return result;
}

constexpr VkSurfaceFormatKHR formats[] = {
    {VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
    {VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
    {VK_FORMAT_R8G8B8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
    {VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
};
constexpr VkPresentModeKHR modes[] = {VK_PRESENT_MODE_FIFO_KHR};

bool valid_surface(VkSurfaceKHR surface) {
    auto target = surface_for(surface);
    VkExtent2D size;
    return target && target->size(size);
}

}  // namespace

void add_device(VkPhysicalDevice gpu,
                VkDevice device,
                const VkDeviceCreateInfo& info,
                Enabled enabled,
                bool export_images) {
    auto state = std::make_shared<Device>();
    state->gpu = gpu;
    state->enabled = enabled;
    state->export_images = export_images;
    auto props = families(gpu);
    auto& registry = objects();
    for (uint32_t i = 0; i < info.queueCreateInfoCount; ++i) {
        const auto& q = info.pQueueCreateInfos[i];
        for (uint32_t j = 0; j < q.queueCount; ++j) {
            auto queue = std::make_shared<Queue>();
            queue->device = device;
            queue->family = q.queueFamilyIndex;
            queue->graphics = props[queue->family].queueFlags & VK_QUEUE_GRAPHICS_BIT;
            if (q.flags) {
                VkDeviceQueueInfo2 query{VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2, nullptr,
                                         q.flags, queue->family, j};
                driver().vkGetDeviceQueue2(device, &query, &queue->handle);
            } else {
                driver().vkGetDeviceQueue(device, queue->family, j, &queue->handle);
            }
            if (!state->signal && queue->graphics && !q.flags) state->signal = queue;
            std::lock_guard lock(registry.mutex);
            registry.queues.emplace(queue->handle, queue);
        }
    }
    std::lock_guard lock(registry.mutex);
    registry.devices.emplace(device, state);
}

void remove_device(VkDevice device) {
    auto& registry = objects();
    std::lock_guard lock(registry.mutex);
    std::erase_if(registry.queues,
                  [device](const auto& pair) { return pair.second->device == device; });
    registry.devices.erase(device);
}

Enabled device_enabled(VkDevice device) {
    auto state = device_for(device);
    return state ? state->enabled : Enabled{};
}

VkResult vkQueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence) {
    auto q = queue_for(queue);
    if (!q) return VK_ERROR_DEVICE_LOST;
    std::lock_guard lock(q->mutex);
    return driver().vkQueueSubmit(queue, count, submits, fence);
}

VkResult
vkQueueBindSparse(VkQueue queue, uint32_t count, const VkBindSparseInfo* binds, VkFence fence) {
    auto q = queue_for(queue);
    if (!q) return VK_ERROR_DEVICE_LOST;
    std::lock_guard lock(q->mutex);
    return driver().vkQueueBindSparse(queue, count, binds, fence);
}

VkResult vkQueueWaitIdle(VkQueue queue) {
    auto q = queue_for(queue);
    if (!q) return VK_ERROR_DEVICE_LOST;
    std::lock_guard lock(q->mutex);
    return driver().vkQueueWaitIdle(queue);
}

VkResult vkDeviceWaitIdle(VkDevice device) {
    auto state = device_for(device);
    if (!state) return VK_ERROR_DEVICE_LOST;
    std::unique_lock<std::mutex> lock;
    if (state->signal) lock = std::unique_lock(state->signal->mutex);
    return driver().vkDeviceWaitIdle(device);
}

VkResult vkCreateAndroidSurfaceKHR(VkInstance instance,
                                   const VkAndroidSurfaceCreateInfoKHR* info,
                                   const VkAllocationCallbacks*,
                                   VkSurfaceKHR* out) {
    if (!has_android_surface(instance)) return VK_ERROR_EXTENSION_NOT_PRESENT;
    if (!info || !info->window || !out) return VK_ERROR_SURFACE_LOST_KHR;
    auto& registry = gfx::HostSurfaceRegistry::instance();
    auto id = registry.find_surface_id_by_window(info->window);
    if (!id || !registry.is_surface_valid(id)) return VK_ERROR_SURFACE_LOST_KHR;
    auto surface = std::make_shared<Surface>(id, info->window);
    *out = reinterpret_cast<VkSurfaceKHR>(surface.get());
    std::lock_guard lock(objects().mutex);
    objects().surfaces.emplace(*out, surface);
    return VK_SUCCESS;
}

void vkDestroySurfaceKHR(VkInstance, VkSurfaceKHR surface, const VkAllocationCallbacks*) {
    auto& registry = objects();
    decltype(registry.surfaces)::node_type removed;
    std::lock_guard lock(registry.mutex);
    removed = registry.surfaces.extract(surface);
}

VkResult vkGetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice gpu,
                                              uint32_t family,
                                              VkSurfaceKHR surface,
                                              VkBool32* out) {
    if (!valid_surface(surface)) return VK_ERROR_SURFACE_LOST_KHR;
    auto props = families(gpu);
    *out = family < props.size() && (props[family].queueFlags & VK_QUEUE_GRAPHICS_BIT);
    return VK_SUCCESS;
}

VkResult vkGetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice gpu,
                                                   VkSurfaceKHR surface,
                                                   VkSurfaceCapabilitiesKHR* out) {
    auto target = surface_for(surface);
    *out = {};
    if (!target || !target->size(out->currentExtent)) return VK_ERROR_SURFACE_LOST_KHR;
    VkPhysicalDeviceProperties props{};
    driver().vkGetPhysicalDeviceProperties(gpu, &props);
    out->minImageCount = 2;
    out->maxImageCount = 4;
    out->minImageExtent = {1, 1};
    out->maxImageExtent = {props.limits.maxImageDimension2D, props.limits.maxImageDimension2D};
    out->maxImageArrayLayers = 1;
    out->supportedTransforms = out->currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    out->supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR |
                                   VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR |
                                   VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    out->supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                               VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
    return VK_SUCCESS;
}

VkResult vkGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice gpu,
                                              VkSurfaceKHR surface,
                                              uint32_t* count,
                                              VkSurfaceFormatKHR* out) {
    if (!valid_surface(surface)) return VK_ERROR_SURFACE_LOST_KHR;
    VkSurfaceFormatKHR supported[std::size(formats)];
    uint32_t n = 0;
    for (const auto& f : formats) {
        VkFormatProperties props{};
        driver().vkGetPhysicalDeviceFormatProperties(gpu, f.format, &props);
        if (props.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)
            supported[n++] = f;
    }
    return enumerate(count, out, supported, n);
}

VkResult vkGetPhysicalDeviceSurfacePresentModesKHR(VkPhysicalDevice,
                                                   VkSurfaceKHR surface,
                                                   uint32_t* count,
                                                   VkPresentModeKHR* out) {
    if (!valid_surface(surface)) return VK_ERROR_SURFACE_LOST_KHR;
    return enumerate(count, out, modes, std::size(modes));
}

VkResult vkGetPhysicalDeviceSurfaceCapabilities2KHR(VkPhysicalDevice gpu,
        const VkPhysicalDeviceSurfaceInfo2KHR* info, VkSurfaceCapabilities2KHR* out) {
    if (!info || !out) return VK_ERROR_INITIALIZATION_FAILED;
    return vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu, info->surface, &out->surfaceCapabilities);
}

VkResult vkGetPhysicalDeviceSurfaceFormats2KHR(VkPhysicalDevice gpu,
        const VkPhysicalDeviceSurfaceInfo2KHR* info, uint32_t* count, VkSurfaceFormat2KHR* out) {
    if (!info || !count) return VK_ERROR_INITIALIZATION_FAILED;
    VkSurfaceFormatKHR tmp[std::size(formats)];
    auto result = vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, info->surface, count, out ? tmp : nullptr);
    if (out && (result == VK_SUCCESS || result == VK_INCOMPLETE))
        for (uint32_t i = 0; i < *count; ++i) out[i].surfaceFormat = tmp[i];
    return result;
}

VkResult vkGetPhysicalDevicePresentRectanglesKHR(VkPhysicalDevice, VkSurfaceKHR surface,
                                                 uint32_t* count, VkRect2D* out) {
    auto target = surface_for(surface);
    VkRect2D rect{};
    if (!target || !target->size(rect.extent)) return VK_ERROR_SURFACE_LOST_KHR;
    return enumerate(count, out, &rect, 1);
}

VkResult vkGetDeviceGroupPresentCapabilitiesKHR(VkDevice device,
                                                VkDeviceGroupPresentCapabilitiesKHR* out) {
    if (!device_for(device)) return VK_ERROR_DEVICE_LOST;
    std::fill_n(out->presentMask, VK_MAX_DEVICE_GROUP_SIZE, 0);
    out->presentMask[0] = 1;
    out->modes = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR;
    return VK_SUCCESS;
}

VkResult vkGetDeviceGroupSurfacePresentModesKHR(VkDevice device, VkSurfaceKHR surface,
                                                VkDeviceGroupPresentModeFlagsKHR* out) {
    if (!device_for(device)) return VK_ERROR_DEVICE_LOST;
    if (!valid_surface(surface)) return VK_ERROR_SURFACE_LOST_KHR;
    *out = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR;
    return VK_SUCCESS;
}

VkResult vkCreateSwapchainKHR(VkDevice device,
                              const VkSwapchainCreateInfoKHR* info,
                              const VkAllocationCallbacks*,
                              VkSwapchainKHR* out) {
    auto state = device_for(device);
    if (!state || !(state->enabled.extensions & Swapchain) || !state->signal || !info || !out)
        return VK_ERROR_INITIALIZATION_FAILED;
    *out = VK_NULL_HANDLE;
    auto surface = surface_for(info->surface);
    if (!surface) return VK_ERROR_SURFACE_LOST_KHR;
    if (info->flags) return VK_ERROR_FEATURE_NOT_PRESENT;
    for (auto* p = static_cast<const VkBaseInStructure*>(info->pNext); p; p = p->pNext) {
        if (p->sType != VK_STRUCTURE_TYPE_DEVICE_GROUP_SWAPCHAIN_CREATE_INFO_KHR ||
            reinterpret_cast<const VkDeviceGroupSwapchainCreateInfoKHR*>(p)->modes !=
                VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR)
            return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    auto previous = chain_for(info->oldSwapchain);
    if (info->oldSwapchain) {
        if (!previous || previous->device != device || previous->surface != surface)
            return VK_ERROR_INITIALIZATION_FAILED;
        if (!previous->retire()) return VK_ERROR_OUT_OF_DATE_KHR;
    }
    VkSurfaceCapabilitiesKHR caps{};
    auto status = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(state->gpu, info->surface, &caps);
    if (status != VK_SUCCESS) return status;
    const auto extent = info->imageExtent;
    if (info->minImageCount < caps.minImageCount || info->minImageCount > caps.maxImageCount ||
        info->imageArrayLayers != 1 || info->presentMode != VK_PRESENT_MODE_FIFO_KHR ||
        info->preTransform != caps.currentTransform ||
        !(caps.supportedCompositeAlpha & info->compositeAlpha) ||
        (info->imageUsage & ~caps.supportedUsageFlags) || !extent.width || !extent.height ||
        extent.width > caps.maxImageExtent.width || extent.height > caps.maxImageExtent.height ||
        info->flags)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (std::none_of(std::begin(formats), std::end(formats), [info](const auto& f) {
            return f.format == info->imageFormat && f.colorSpace == info->imageColorSpace;
        }))
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    auto chain = std::make_shared<Chain>(device, state->gpu, surface, *info, caps.currentExtent);
    if (!gfx::HostSurfaceRegistry::instance().replace_producer(surface->id, previous.get(),
                                                               chain.get()))
        return VK_ERROR_NATIVE_WINDOW_IN_USE_KHR;
    status = chain->images.create(*info, state->export_images);
    if (status != VK_SUCCESS) return status;
    *out = reinterpret_cast<VkSwapchainKHR>(chain.get());
    {
        std::lock_guard lock(objects().mutex);
        objects().chains.emplace(*out, chain);
    }
    VkPhysicalDeviceProperties props{};
    driver().vkGetPhysicalDeviceProperties(state->gpu, &props);
    gfx::HostSurfaceRegistry::instance().record_vulkan_device(props.deviceName,
                                                              device_type(props.deviceType));
    std::fprintf(stderr, "[Artlet][Vulkan] %s: %ux%u, %u images, FIFO, surface=%llu\n",
                 props.deviceName, extent.width, extent.height, info->minImageCount,
                 static_cast<unsigned long long>(surface->id));
    return VK_SUCCESS;
}

void vkDestroySwapchainKHR(VkDevice device,
                           VkSwapchainKHR swapchain,
                           const VkAllocationCallbacks*) {
    auto chain = chain_for(swapchain);
    if (!chain || chain->device != device) return;
    chain->retire();
    std::lock_guard lock(objects().mutex);
    objects().chains.erase(swapchain);
}

VkResult
vkGetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR swapchain, uint32_t* count, VkImage* out) {
    auto chain = chain_for(swapchain);
    if (!chain || chain->device != device) return VK_ERROR_OUT_OF_DATE_KHR;
    return chain->images.enumerate_images(count, out);
}

VkResult vkAcquireNextImageKHR(VkDevice device,
                               VkSwapchainKHR swapchain,
                               uint64_t timeout,
                               VkSemaphore semaphore,
                               VkFence fence,
                               uint32_t* out) {
    auto chain = chain_for(swapchain);
    auto state = device_for(device);
    if (!chain || chain->device != device || !state) return VK_ERROR_OUT_OF_DATE_KHR;
    auto status = chain->check_size();
    if (status != VK_SUCCESS) return status;
    std::unique_lock lock(chain->mutex);
    auto ready = [&] {
        return chain->retired || std::find(chain->acquired.begin(), chain->acquired.end(), false) !=
                                     chain->acquired.end();
    };
    if (!ready()) {
        if (!timeout) return VK_NOT_READY;
        if (timeout == UINT64_MAX)
            chain->available.wait(lock, ready);
        else if (!chain->available.wait_for(
                     lock, std::chrono::nanoseconds(std::min<uint64_t>(timeout, INT64_MAX / 2)),
                     ready))
            return VK_TIMEOUT;
    }
    if (chain->retired) return VK_ERROR_OUT_OF_DATE_KHR;
    while (chain->acquired[chain->next])
        chain->next = (chain->next + 1) % chain->acquired.size();
    uint32_t index = chain->next;
    chain->next = (index + 1) % chain->acquired.size();
    chain->acquired[index] = true;
    lock.unlock();

    // The previous presentation completed before release(). An empty queue
    // submission provides the same binary semaphore/fence contract as WSI.
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.signalSemaphoreCount = semaphore ? 1 : 0;
    submit.pSignalSemaphores = &semaphore;
    status = vkQueueSubmit(state->signal->handle, 1, &submit, fence);
    if (status == VK_SUCCESS)
        *out = index;
    else
        chain->release(index);
    return status;
}

VkResult vkAcquireNextImage2KHR(VkDevice device, const VkAcquireNextImageInfoKHR* info,
                                uint32_t* out) {
    if (!info || !out || info->deviceMask != 1) return VK_ERROR_INITIALIZATION_FAILED;
    return vkAcquireNextImageKHR(device, info->swapchain, info->timeout,
                                 info->semaphore, info->fence, out);
}

VkResult vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* info) {
    auto q = queue_for(queue);
    if (!q || !q->graphics || !info) return VK_ERROR_DEVICE_LOST;
    for (auto* p = static_cast<const VkBaseInStructure*>(info->pNext); p; p = p->pNext) {
        if (p->sType != VK_STRUCTURE_TYPE_DEVICE_GROUP_PRESENT_INFO_KHR) continue;
        auto& group = *reinterpret_cast<const VkDeviceGroupPresentInfoKHR*>(p);
        if (group.mode != VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR ||
            group.swapchainCount != info->swapchainCount) return VK_ERROR_FEATURE_NOT_PRESENT;
        for (uint32_t i = 0; i < group.swapchainCount; ++i)
            if (group.pDeviceMasks[i] != 1) return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    auto result = VK_SUCCESS;
    uint32_t wait_count = info->waitSemaphoreCount;
    std::shared_ptr<gfx::HostEglLayer::SwapState> pacing;
    for (uint32_t i = 0; i < info->swapchainCount; ++i) {
        auto chain = chain_for(info->pSwapchains[i]);
        auto index = info->pImageIndices[i];
        if (!chain || chain->device != q->device) return VK_ERROR_OUT_OF_DATE_KHR;
        {
            std::lock_guard lock(chain->mutex);
            if (index >= chain->acquired.size() || !chain->acquired[index])
                return VK_ERROR_OUT_OF_DATE_KHR;
        }
        // The first copy waits on the entire batch. Later copies are ordered
        // on the same queue. Consume waits even when a window has resized.
        std::lock_guard transfer(chain->transfer);
        VkResult status;
        auto& registry = gfx::HostSurfaceRegistry::instance();
        const auto id = chain->surface->id;
        const auto* fallback = registry.layer_fallback(id, gfx::BufferProducer::Vulkan);
        std::shared_ptr<gfx::ahb::Buffer> frame;
        {
            std::lock_guard lock(q->mutex);
            status = chain->images.present(queue, q->family, index, wait_count,
                                            info->pWaitSemaphores, !fallback, frame);
        }
        wait_count = 0;
        if (status != VK_SUCCESS) {
            chain->release(index);
            return status;
        }
        status = chain->check_size();
        if (status == VK_SUCCESS) {
            auto [w, h] = chain->extent;
            if (!fallback) fallback = chain->images.export_fallback();
            const bool staged = fallback && frame;
            bool published = frame
                ? registry.publish_buffer(id, std::move(frame), chain->images.opaque(),
                                          gfx::BufferProducer::Vulkan)
                : registry.publish_rgba(id, chain->images.pixels(), w, h, w * 4);
            if (!published) {
                status = VK_ERROR_SURFACE_LOST_KHR;
            } else {
                if (fallback) registry.record_vulkan_readback(staged, fallback);
                if (!pacing) pacing = chain->pacing;
            }
        }
        chain->release(index);
        if (info->pResults) info->pResults[i] = status;
        if (status == VK_ERROR_SURFACE_LOST_KHR || result == VK_SUCCESS) result = status;
    }
    if (pacing) gfx::HostEglLayer::instance().pace_swap(*pacing, 1);
    return result;
}

}  // namespace artlet::guest::vk
