#include "guest/ndk/vulkan_transfer.hpp"
#include "guest/ndk/vulkan_extensions.hpp"
#include "guest/ndk/vulkan_pipeline_cache.hpp"
#include "guest/ndk/ndk_apis.hpp"

#include "graphics/host_egl.hpp"
#include "graphics/host_surface_registry.hpp"
#include "platform/pal.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <jni.h>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <unordered_map>

extern "C" void bionic_ANativeWindow_acquire(void*);
extern "C" void bionic_ANativeWindow_release(void*);

namespace artlet::guest::vk {
namespace {

void trace_gap(const char* phase, int64_t start, int64_t end) {
    if (start > 0 && end - start >= 50'000'000)
        std::fprintf(stderr, "[Artlet][Vulkan] %s gap_us=%lld end_ns=%lld\n", phase,
                     static_cast<long long>((end - start) / 1000), static_cast<long long>(end));
}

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
            (!registry.get_default_buffer_size(id, w, h) &&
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
    PipelineCache pipelines;
};

struct Chain {
    enum class State { Available, Acquired, Pending };
    struct Present {
        VkQueue queue;
        uint32_t index;
        SwapchainImages::Frame frame;
    };

    VkDevice device;
    std::shared_ptr<Surface> surface;
    VkExtent2D extent;
    VkExtent2D window_size;
    SwapchainImages images;
    std::mutex mutex;
    std::condition_variable available;
    bool retired = false;
    VkResult error = VK_SUCCESS;
    std::vector<State> slots;
    uint32_t next = 0;
    // Every queued copy owns a distinct image until publication. Preallocate
    // the FIFO so enqueue cannot fail after consuming the guest semaphores.
    std::vector<Present> fifo;
    uint64_t submitted = 0;
    uint64_t completed = 0;
    std::condition_variable work;
    std::thread worker;
    bool inline_only = false;
    std::mutex transfer;
    int64_t last_present_ns = 0;  // Protected by transfer.
    std::shared_ptr<gfx::HostEglLayer::SwapState> pacing =
        std::make_shared<gfx::HostEglLayer::SwapState>();

    Chain(VkDevice device,
          VkPhysicalDevice gpu,
          std::shared_ptr<Surface> surface,
          const VkSwapchainCreateInfoKHR& info,
          VkExtent2D size)
        : device(device), surface(std::move(surface)), extent(info.imageExtent), window_size(size),
          images(device, gpu), slots(info.minImageCount), fifo(info.minImageCount) {}

    ~Chain() { disconnect(); }

    void disconnect() {
        retire();
        // Idle waits and VM shutdown can retain a registry snapshot. Release
        // driver objects before vkDestroyDevice, independent of that lifetime.
        images.destroy();
        gfx::HostSurfaceRegistry::instance().replace_producer(surface->id, this, nullptr);
    }

    VkResult check_size() const {
        VkExtent2D current;
        if (!surface->size(current)) return VK_ERROR_SURFACE_LOST_KHR;
        if (current.width != window_size.width || current.height != window_size.height)
            return VK_ERROR_OUT_OF_DATE_KHR;
        return VK_SUCCESS;
    }

    bool retire() {
        std::lock_guard submit(transfer);
        {
            std::lock_guard lock(mutex);
            if (retired) return false;
            retired = true;
        }
        available.notify_all();
        work.notify_one();
        gfx::HostEglLayer::instance().cancel_swap(pacing);
        // Drain before replacing the producer or destroying any driver object.
        if (worker.joinable()) worker.join();
        return true;
    }

    uint64_t release(uint32_t index, VkResult result = VK_SUCCESS, bool queued = false) {
        uint64_t depth;
        {
            std::lock_guard lock(mutex);
            if (error == VK_SUCCESS) error = result;
            slots[index] = State::Available;
            depth = submitted - completed;
            if (queued) ++completed;
        }
        available.notify_all();
        return depth;
    }

    VkResult drain(VkQueue queue = VK_NULL_HANDLE) {
        std::unique_lock lock(mutex);
        // Snapshot the last matching submission. Later presents on other
        // queues must not extend the wait indefinitely.
        uint64_t end = submitted;
        while (end > completed && queue && fifo[(end - 1) % fifo.size()].queue != queue) --end;
        available.wait(lock, [&] { return completed >= end; });
        return error;
    }

    VkResult publish(SwapchainImages::Frame frame, const char* fallback);
    VkResult present(const Queue& q, uint32_t index, uint32_t count, const VkSemaphore* waits);
    void run();
};

VkResult Chain::publish(SwapchainImages::Frame frame, const char* fallback) {
    auto status = check_size();
    if (status != VK_SUCCESS) return status;
    auto& registry = gfx::HostSurfaceRegistry::instance();
    const auto id = surface->id;
    const bool staged = fallback && frame;
    const auto [w, h] = extent;
    bool published = frame
        ? registry.publish_buffer(id, std::move(frame), images.opaque(), gfx::BufferProducer::Vulkan)
        : registry.publish_rgba(id, images.pixels(), w, h, w * 4);
    if (!published) return VK_ERROR_SURFACE_LOST_KHR;
    if (fallback) registry.record_vulkan_readback(staged, fallback);
    return VK_SUCCESS;
}

VkResult Chain::present(const Queue& q, uint32_t index, uint32_t count, const VkSemaphore* waits) {
    std::lock_guard submit(transfer);
    if (trace_vulkan()) {
        const auto now = pal::host_monotonic_ns();
        trace_gap("queue-present", last_present_ns, now);
        last_present_ns = now;
    }
    VkResult previous;
    {
        std::lock_guard lock(mutex);
        if (index >= slots.size() || slots[index] != State::Acquired)
            return VK_ERROR_OUT_OF_DATE_KHR;
        slots[index] = State::Pending;
        previous = retired ? VK_ERROR_OUT_OF_DATE_KHR : error;
    }
    // A resized window still consumes the batch's binary semaphore waits.
    auto& registry = gfx::HostSurfaceRegistry::instance();
    auto* fallback = registry.layer_fallback(surface->id, gfx::BufferProducer::Vulkan);
    SwapchainImages::Frame frame;
    auto status = images.submit(q.handle, q.family, index, count, waits, !fallback, frame);
    if (status != VK_SUCCESS) {
        release(index);
        return status;
    }
    if (frame && !inline_only && previous == VK_SUCCESS) {
        if (!worker.joinable()) {
            try {
                worker = std::thread(&Chain::run, this);
            } catch (const std::system_error&) {
                inline_only = true;
                std::fprintf(stderr, "[Artlet][Vulkan] using inline presentation\n");
            }
        }
        if (worker.joinable()) {
            status = check_size();
            {
                std::lock_guard lock(mutex);
                fifo[submitted++ % fifo.size()] = {q.handle, index, std::move(frame)};
                if (status == VK_SUCCESS) status = error;
            }
            work.notify_one();
            return status;
        }
    }

    // CPU readback and native-window hooks retain their calling thread.
    // An export failure must not let a staged frame overtake a GPU frame.
    status = images.complete(index, !fallback, frame);
    if (status == VK_SUCCESS) status = previous;
    if (status == VK_SUCCESS) status = drain();
    if (status == VK_SUCCESS)
        status = publish(std::move(frame), fallback ? fallback : images.export_fallback());
    release(index, status);
    return status;
}

void Chain::run() {
    // Attach once for synchronous fallback when no Looper wake FD is available.
    auto* vm = static_cast<JavaVM*>(ndk_host_java_vm());
    JNIEnv* env = nullptr;
    char name[] = "VulkanPresent";
    JavaVMAttachArgs args{JNI_VERSION_1_6, name, nullptr};
    const bool attached = vm &&
        vm->AttachCurrentThreadAsDaemon(reinterpret_cast<void**>(&env), &args) == JNI_OK;
    const bool trace = trace_vulkan();
    uint64_t peak = 0;
    int64_t elapsed = 0;
    for (;;) {
        Present* task;
        VkResult status;
        {
            std::unique_lock lock(mutex);
            work.wait(lock, [&] { return retired || submitted != completed; });
            if (submitted == completed) break;
            // The slot stays Pending, so no producer can wrap the ring onto
            // this entry. Its queue remains visible to vkQueueWaitIdle.
            task = &fifo[completed % fifo.size()];
            status = error;
        }
        const auto start = trace ? pal::host_monotonic_ns() : 0;
        auto result = images.complete(task->index, true, task->frame);
        const auto ready = trace ? pal::host_monotonic_ns() : 0;
        if (result == VK_SUCCESS && status == VK_SUCCESS)
            result = publish(std::move(task->frame), nullptr);
        task->frame.reset();
        auto depth = release(task->index, result, true);
        if (!trace) continue;
        elapsed += ready - start;
        trace_gap("gpu-completion", start, ready);
        trace_gap("surface-publish", ready, pal::host_monotonic_ns());
        peak = std::max(peak, depth);
        if (completed % 240 == 0) {
            std::fprintf(stderr, "[Artlet][Vulkan] async frames=%llu peak=%llu completion_us=%lld\n",
                         static_cast<unsigned long long>(completed),
                         static_cast<unsigned long long>(peak),
                         static_cast<long long>(elapsed / 240000));
            peak = 0;
            elapsed = {};
        }
    }
    if (attached) vm->DetachCurrentThread();
}

// Object ownership is independent of the registry lock. Never hold it across
// driver waits, ANativeWindow release or a callback into the compositor.
struct Objects {
    std::mutex mutex;
    bool stopping = false;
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
std::shared_ptr<Device> device_for(VkDevice handle, bool require_running = false) {
    auto& registry = objects();
    std::lock_guard lock(registry.mutex);
    if (require_running && registry.stopping) return nullptr;
    auto it = registry.devices.find(handle);
    return it == registry.devices.end() ? nullptr : it->second;
}
std::shared_ptr<Queue> queue_for(VkQueue handle) {
    return objects().get(objects().queues, handle);
}

std::vector<std::shared_ptr<Chain>> chains_for(VkDevice device) {
    std::vector<std::shared_ptr<Chain>> pending;
    std::lock_guard lock(objects().mutex);
    for (const auto& [_, chain] : objects().chains)
        if (!device || chain->device == device) pending.push_back(chain);
    return pending;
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

void shutdown_presenters() {
    std::vector<std::pair<VkDevice, std::shared_ptr<Device>>> devices;
    {
        std::lock_guard lock(objects().mutex);
        objects().stopping = true;
        for (const auto& item : objects().devices) devices.push_back(item);
    }
    for (const auto& chain : chains_for(VK_NULL_HANDLE)) chain->retire();
    // Games can exit without calling vkDestroyDevice. Snapshot the cache with
    // the device still alive and never call the driver under the registry lock.
    for (const auto& [device, state] : devices) state->pipelines.flush(device, false);
}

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
    if (auto state = device_for(device)) state->pipelines.flush(device, true);
    for (const auto& chain : chains_for(device))
        vkDestroySwapchainKHR(device, reinterpret_cast<VkSwapchainKHR>(chain.get()), nullptr);
    std::lock_guard lock(registry.mutex);
    std::erase_if(registry.queues,
                  [device](const auto& pair) { return pair.second->device == device; });
    registry.devices.erase(device);
}

Enabled device_enabled(VkDevice device) {
    auto state = device_for(device);
    return state ? state->enabled : Enabled{};
}

VkResult vkCreatePipelineCache(VkDevice device, const VkPipelineCacheCreateInfo* info,
                               const VkAllocationCallbacks*, VkPipelineCache* out) {
    const auto start = trace_vulkan() ? pal::host_monotonic_ns() : 0;
    bool staged = false;
    // Devices registered after the shutdown snapshot must not start work.
    const auto state = device_for(device, true);
#if defined(__APPLE__)
    if (state && info->initialDataSize)
        staged = state->pipelines.start_import(state->gpu, device, *info, out);
#endif
    auto result = staged ? VK_SUCCESS : driver().vkCreatePipelineCache(device, info, nullptr, out);
    if (state && result == VK_SUCCESS && !info->flags && !info->pNext && !info->initialDataSize)
        state->pipelines.track(*out);
    if (trace_vulkan())
        std::fprintf(stderr, "[Artlet][Vulkan] guest pipeline cache initial=%zu time_us=%lld status=%d async=%d\n",
                     info->initialDataSize, static_cast<long long>((pal::host_monotonic_ns() - start) / 1000),
                     result, staged);
    return result;
}

void vkDestroyPipelineCache(VkDevice device, VkPipelineCache cache, const VkAllocationCallbacks*) {
    if (auto state = device_for(device)) state->pipelines.release(device, cache);
    driver().vkDestroyPipelineCache(device, cache, nullptr);
}

VkResult vkGetPipelineCacheData(VkDevice device, VkPipelineCache cache, size_t* size, void* data) {
    const auto start = trace_vulkan() ? pal::host_monotonic_ns() : 0;
    auto state = device_for(device);
    VkResult status = VK_SUCCESS;
    const bool snapshot = state && state->pipelines.read_snapshot(cache, size, data, status);
    if (!snapshot) {
        if (state) status = state->pipelines.forget(cache);
        if (status == VK_SUCCESS)
            status = driver().vkGetPipelineCacheData(device, cache, size, data);
    }
    if (start)
        std::fprintf(stderr, "[Artlet][Vulkan] cache %s size=%zu time_us=%lld status=%d snapshot=%d\n",
                     data ? "export" : "query", status == VK_SUCCESS || status == VK_INCOMPLETE ? *size : 0,
                     static_cast<long long>((pal::host_monotonic_ns() - start) / 1000), status, snapshot);
    return status;
}

VkResult vkMergePipelineCaches(VkDevice device, VkPipelineCache dst, uint32_t count,
                               const VkPipelineCache* src) {
    if (auto state = device_for(device))
        return state->pipelines.merge(device, dst, count, src);
    return driver().vkMergePipelineCaches(device, dst, count, src);
}

namespace {
template<class Info, class Create>
VkResult create_pipelines(Create create, VkDevice device, VkPipelineCache cache,
                          uint32_t count, const Info* infos, VkPipeline* out) {
    const bool guest = cache != VK_NULL_HANDLE;
    const auto start = trace_vulkan() ? pal::host_monotonic_ns() : 0;
    const auto state = device_for(device);
    std::shared_lock<std::shared_mutex> use;
    if (state) cache = state->pipelines.get(state->gpu, device, cache, use);
    if (!trace_vulkan()) return create(device, cache, count, infos, nullptr, out);
    const auto result = create(device, cache, count, infos, nullptr, out);
    const auto end = pal::host_monotonic_ns();
    const auto us = (end - start) / 1000;
    std::fprintf(stderr, "[Artlet][Vulkan] %s pipelines=%u cache=%s time_us=%lld status=%d end_ns=%lld\n",
                 std::is_same_v<Info, VkGraphicsPipelineCreateInfo> ? "graphics" : "compute",
                 count, guest ? "guest" : cache ? "host" : "none",
                 static_cast<long long>(us), result, static_cast<long long>(end));
    return result;
}
}  // namespace

VkResult vkCreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t count,
                                   const VkGraphicsPipelineCreateInfo* infos,
                                   const VkAllocationCallbacks*, VkPipeline* out) {
    return create_pipelines(driver().vkCreateGraphicsPipelines, device, cache, count, infos, out);
}

VkResult vkCreateComputePipelines(VkDevice device, VkPipelineCache cache, uint32_t count,
                                  const VkComputePipelineCreateInfo* infos,
                                  const VkAllocationCallbacks*, VkPipeline* out) {
    return create_pipelines(driver().vkCreateComputePipelines, device, cache, count, infos, out);
}

VkResult vkQueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence) {
    const auto start = trace_vulkan() ? pal::host_monotonic_ns() : 0;
    auto q = queue_for(queue);
    if (!q) return VK_ERROR_DEVICE_LOST;
    std::lock_guard lock(q->mutex);
    auto status = driver().vkQueueSubmit(queue, count, submits, fence);
    if (start) trace_gap("queue-submit", start, pal::host_monotonic_ns());
    return status;
}

VkResult
vkQueueBindSparse(VkQueue queue, uint32_t count, const VkBindSparseInfo* binds, VkFence fence) {
    auto q = queue_for(queue);
    if (!q) return VK_ERROR_DEVICE_LOST;
    std::lock_guard lock(q->mutex);
    return driver().vkQueueBindSparse(queue, count, binds, fence);
}

VkResult vkQueueWaitIdle(VkQueue queue) {
    const auto start = trace_vulkan() ? pal::host_monotonic_ns() : 0;
    auto q = queue_for(queue);
    if (!q) return VK_ERROR_DEVICE_LOST;
    VkResult status;
    {
        std::lock_guard lock(q->mutex);
        status = driver().vkQueueWaitIdle(queue);
    }
    if (status == VK_SUCCESS)
        for (const auto& chain : chains_for(q->device)) chain->drain(queue);
    if (start) trace_gap("queue-idle", start, pal::host_monotonic_ns());
    return status;
}

VkResult vkDeviceWaitIdle(VkDevice device) {
    const auto start = trace_vulkan() ? pal::host_monotonic_ns() : 0;
    auto state = device_for(device);
    if (!state) return VK_ERROR_DEVICE_LOST;
    std::unique_lock<std::mutex> lock;
    if (state->signal) lock = std::unique_lock(state->signal->mutex);
    auto status = driver().vkDeviceWaitIdle(device);
    if (lock.owns_lock()) lock.unlock();
    if (status == VK_SUCCESS)
        for (const auto& chain : chains_for(device)) chain->drain();
    if (start) trace_gap("device-idle", start, pal::host_monotonic_ns());
    return status;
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
    {
        std::lock_guard lock(objects().mutex);
        if (objects().stopping) return VK_ERROR_DEVICE_LOST;
        *out = reinterpret_cast<VkSwapchainKHR>(chain.get());
        objects().chains.emplace(*out, chain);
    }
    VkPhysicalDeviceProperties props{};
    driver().vkGetPhysicalDeviceProperties(state->gpu, &props);
    gfx::HostSurfaceRegistry::instance().record_vulkan_device(props.deviceName,
                                                              device_type(props.deviceType));
    std::fprintf(stderr, "[Artlet][Vulkan] %s: %ux%u, %u images, FIFO, surface=%llu\n",
                 props.deviceName, extent.width, extent.height, info->minImageCount,
                 static_cast<unsigned long long>(surface->id));
    if (trace_vulkan()) {
        auto& registry = gfx::HostSurfaceRegistry::instance();
        int32_t width = 0, height = 0, cw = 0, ch = 0;
        registry.get_surface_size(surface->id, &width, &height);
        registry.get_consumer_size(surface->window, &cw, &ch);
        std::fprintf(stderr, "[Artlet][Vulkan] window=%dx%d consumer=%dx%d swapchain=%ux%u "
                     "currentExtent=%ux%u\n", width, height, cw, ch, extent.width, extent.height,
                     caps.currentExtent.width, caps.currentExtent.height);
    }
    return VK_SUCCESS;
}

void vkDestroySwapchainKHR(VkDevice device,
                           VkSwapchainKHR swapchain,
                           const VkAllocationCallbacks*) {
    auto chain = chain_for(swapchain);
    if (!chain || chain->device != device) return;
    chain->disconnect();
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
    using State = Chain::State;
    auto ready = [&] {
        return chain->retired || chain->error != VK_SUCCESS ||
               std::find(chain->slots.begin(), chain->slots.end(), State::Available) !=
                   chain->slots.end();
    };
    if (!ready()) {
        if (!timeout) return VK_NOT_READY;
        const auto start = trace_vulkan() ? pal::host_monotonic_ns() : 0;
        if (timeout == UINT64_MAX)
            chain->available.wait(lock, ready);
        else if (!chain->available.wait_for(
                     lock, std::chrono::nanoseconds(std::min<uint64_t>(timeout, INT64_MAX / 2)),
                     ready))
            return VK_TIMEOUT;
        if (start) trace_gap("image-acquire", start, pal::host_monotonic_ns());
    }
    if (chain->retired) return VK_ERROR_OUT_OF_DATE_KHR;
    if (chain->error != VK_SUCCESS) return chain->error;
    while (chain->slots[chain->next] != State::Available)
        chain->next = (chain->next + 1) % chain->slots.size();
    uint32_t index = chain->next;
    chain->next = (index + 1) % chain->slots.size();
    chain->slots[index] = State::Acquired;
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
        // The first copy waits on the entire batch. Later copies are ordered
        // on the same queue. Consume waits even when a window has resized.
        auto status = chain->present(*q, index, wait_count, info->pWaitSemaphores);
        wait_count = 0;
        if (status == VK_SUCCESS && !pacing) pacing = chain->pacing;
        if (info->pResults) info->pResults[i] = status;
        if (status != VK_SUCCESS && status != VK_ERROR_SURFACE_LOST_KHR &&
            status != VK_ERROR_OUT_OF_DATE_KHR) return status;
        if (status == VK_ERROR_SURFACE_LOST_KHR || result == VK_SUCCESS) result = status;
    }
    if (pacing) {
        const auto start = trace_vulkan() ? pal::host_monotonic_ns() : 0;
        gfx::HostEglLayer::instance().pace_swap(*pacing, 1);
        if (start) trace_gap("swap-pacing", start, pal::host_monotonic_ns());
    }
    return result;
}

}  // namespace artlet::guest::vk
