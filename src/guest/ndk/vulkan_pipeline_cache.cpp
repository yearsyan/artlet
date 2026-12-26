#include "guest/ndk/vulkan_pipeline_cache.hpp"
#include "guest/ndk/vulkan_extensions.hpp"
#include "platform/app_paths.hpp"
#include "platform/pal.hpp"
#include "platform/private_files.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <zlib.h>

namespace artlet::guest::vk {
namespace {

constexpr size_t max_bytes = 32u << 20;
constexpr char implicit_file[] = "vulkan-v1.bin";
constexpr char transient_file[] = "vulkan-transient-v1.bin";
struct Header {
    uint32_t driver;
    uint32_t checksum;
};
using Bytes = std::unique_ptr<uint8_t[]>;

// Preserve failures across pipeline creation. Returning a successful export
// of the partially populated destination could overwrite the guest's archive.
VkResult import_result(const std::shared_future<VkResult>& task) {
    try {
        const VkResult result = task.get();
        if (result == VK_SUCCESS || result == VK_ERROR_OUT_OF_HOST_MEMORY ||
            result == VK_ERROR_OUT_OF_DEVICE_MEMORY) return result;
    } catch (const std::bad_alloc&) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    } catch (...) {
        // Do not propagate a worker exception across the Vulkan ABI.
    }
    return VK_ERROR_UNKNOWN;
}

bool compatible(const void* data, const VkPhysicalDeviceProperties& gpu) {
    VkPipelineCacheHeaderVersionOne vk{};
    std::memcpy(&vk, data, sizeof(vk));
    return vk.headerSize == sizeof(vk) && vk.headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
           vk.vendorID == gpu.vendorID && vk.deviceID == gpu.deviceID &&
           !std::memcmp(vk.pipelineCacheUUID, gpu.pipelineCacheUUID, VK_UUID_SIZE);
}

Bytes read_cache(const char* filename, const VkPhysicalDeviceProperties& gpu, size_t& size) {
    const int dir = vfs::paths::open_pipeline_cache_dir(false);
    if (dir < 0) return {};
    int fd = ::openat(dir, filename, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    ::close(dir);
    if (fd < 0) return {};
    struct stat st{};
    Header header{};
    const bool valid = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
                       (st.st_mode & 077) == 0 &&
                       st.st_size >= off_t(sizeof(Header) + sizeof(VkPipelineCacheHeaderVersionOne)) &&
                       st.st_size <= off_t(sizeof(Header) + max_bytes) &&
                       ::read(fd, &header, sizeof(header)) == sizeof(header) && header.driver == gpu.driverVersion;
    const size_t n = valid ? size_t(st.st_size) - sizeof(header) : 0;
    Bytes bytes(n ? new (std::nothrow) uint8_t[n] : nullptr);
    const bool complete = bytes && ::read(fd, bytes.get(), n) == ssize_t(n);
    ::close(fd);
    if (!complete || crc32(0, bytes.get(), uInt(n)) != header.checksum) return {};
    if (!compatible(bytes.get(), gpu)) return {};
    size = n;
    return bytes;
}

void save_cache(VkDevice device, VkPipelineCache cache, uint32_t version, const char* filename) {
    size_t n = 0;
    auto get = driver().vkGetPipelineCacheData;
    if (get(device, cache, &n, nullptr) != VK_SUCCESS ||
        n <= sizeof(VkPipelineCacheHeaderVersionOne) || n > max_bytes) return;
    Bytes bytes(new (std::nothrow) uint8_t[sizeof(Header) + n]);
    if (!bytes) return;
    auto* data = bytes.get() + sizeof(Header);
    if (get(device, cache, &n, data) != VK_SUCCESS) return;
    const Header header{version, uint32_t(crc32(0, data, uInt(n)))};
    std::memcpy(bytes.get(), &header, sizeof(header));
    int dir = vfs::paths::open_pipeline_cache_dir(true);
    if (dir < 0) return;
    const bool ok = platform::write_atomic_0600(dir, filename, ".vk-", bytes.get(),
                                                sizeof(header) + n, false);
    ::close(dir);
    if (trace_vulkan())
        std::fprintf(stderr, "[Artlet][Vulkan] %s saved=%zu\n", filename, ok ? n : 0);
}

}  // namespace

bool PipelineCache::start_import(VkPhysicalDevice gpu, VkDevice device,
                                 const VkPipelineCacheCreateInfo& info, VkPipelineCache* out) {
    // MoltenVK compiles each cached MSL library while reading the archive.
    // Limit the extra copy to one per device and never retain guest pointers.
    const char* option = std::getenv("ARTLET_VULKAN_ASYNC_CACHE");
    const bool snapshot = option && !std::strcmp(option, "snapshot");
    if (!option || (!snapshot && std::strcmp(option, "1")) ||
        info.sType != VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO ||
        info.flags || info.pNext || !info.pInitialData ||
        info.initialDataSize <= max_bytes || info.initialDataSize > (512u << 20)) return false;
    VkPhysicalDeviceProperties props{};
    driver().vkGetPhysicalDeviceProperties(gpu, &props);
    if (!compatible(info.pInitialData, props)) return false;

    std::lock_guard lock(mutex_);
    if (stopping_ || importing_) return false;
    Bytes bytes(new (std::nothrow) uint8_t[info.initialDataSize]);
    if (!bytes) return false;
    std::memcpy(bytes.get(), info.pInitialData, info.initialDataSize);
    VkPipelineCacheCreateInfo empty{};
    empty.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    VkPipelineCache dst{};
    if (driver().vkCreatePipelineCache(device, &empty, nullptr, &dst) != VK_SUCCESS) return false;
    try {
        std::shared_ptr<const uint8_t[]> input(std::move(bytes));
        import_ = std::async(std::launch::async,
            [this, device, dst, size = info.initialDataSize, data = input]() mutable {
                const auto start = pal::host_monotonic_ns();
                VkPipelineCacheCreateInfo initial{};
                initial.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
                initial.initialDataSize = size;
                initial.pInitialData = data.get();
                VkPipelineCache src{};
                auto status = driver().vkCreatePipelineCache(device, &initial, nullptr, &src);
                data.reset();
                const auto ready = pal::host_monotonic_ns();
                if (status == VK_SUCCESS) {
                    // Only the merge needs exclusive access to the live cache.
                    // Other threads can create real pipelines throughout import.
                    {
                        std::unique_lock merge(access_);
                        status = driver().vkMergePipelineCaches(device, dst, 1, &src);
                    }
                    driver().vkDestroyPipelineCache(device, src, nullptr);
                }
                if (trace_vulkan() || status != VK_SUCCESS)
                    std::fprintf(stderr, "[Artlet][Vulkan] async cache initial=%zu import_us=%lld "
                                 "merge_cleanup_us=%lld status=%d\n", size,
                                 static_cast<long long>((ready - start) / 1000),
                                 static_cast<long long>((pal::host_monotonic_ns() - ready) / 1000), status);
                return status;
            }).share();
        if (snapshot) snapshot_ = {std::move(input), info.initialDataSize, false};
    } catch (const std::exception&) {
        driver().vkDestroyPipelineCache(device, dst, nullptr);
        return false;
    }
    importing_ = dst;
    *out = dst;
    return true;
}

// During a cold import the only complete serialized cache available is the
// original input. Never concatenate opaque blobs or return a truncated prefix.
// Pin that version across repeated calls, including a size query followed by
// an export on the other side of the worker's merge.
bool PipelineCache::read_snapshot(VkPipelineCache cache, size_t* size, void* data, VkResult& result) {
    Snapshot view;
    {
        std::lock_guard lock(mutex_);
        if (cache != importing_ || !snapshot_.bytes || !size) return false;
        if (import_.wait_for(std::chrono::seconds(0)) == std::future_status::ready &&
            (!snapshot_.visible || import_result(import_) != VK_SUCCESS))
            return false;
        snapshot_.visible = true;
        view = snapshot_;
    }
    // Match MoltenVK's all-or-nothing serialization for undersized buffers.
    if (data && *size < view.size) {
        *size = 0;
        result = VK_INCOMPLETE;
    } else {
        if (data) std::memcpy(data, view.bytes.get(), view.size);
        *size = view.size;
        result = VK_SUCCESS;
    }
    return true;
}

void PipelineCache::clear_import_locked() {
    importing_ = VK_NULL_HANDLE;
    import_ = {};
    snapshot_ = {};
}

VkResult PipelineCache::wait_import(std::unique_lock<std::mutex>& lock, VkPipelineCache cache) {
    if (!importing_ || cache != importing_) return VK_SUCCESS;
    // Keep the future alive without blocking unrelated guest operations.
    auto pending = import_;
    lock.unlock();
    const auto status = import_result(pending);
    lock.lock();
    return status;
}

void PipelineCache::track(VkPipelineCache cache) {
    std::lock_guard lock(mutex_);
    if (!stopping_ && !transient_) transient_ = cache;
}

VkResult PipelineCache::forget(VkPipelineCache cache, bool merge_source) {
    std::unique_lock lock(mutex_);
    const auto status = wait_import(lock, cache);
    if (importing_ == cache) {
        // A merge reads its sources. Only the destination can change versions.
        if (status != VK_SUCCESS) snapshot_ = {};
        else if (!(merge_source && snapshot_.visible)) clear_import_locked();
    }
    if (transient_ == cache) {
        transient_ = VK_NULL_HANDLE;
        populated_ = false;
    }
    return status;
}

VkResult PipelineCache::merge(VkDevice device, VkPipelineCache dst, uint32_t count,
                              const VkPipelineCache* src) {
    for (uint32_t i = 0; i < count; ++i) {
        const auto status = forget(src[i], true);
        if (status != VK_SUCCESS) return status;
    }
    const auto status = forget(dst);
    if (status != VK_SUCCESS) return status;
    // MoltenVK iterates the source shader maps without locking them. Wait
    // for the importer first, then exclude creation through the driver call.
    std::unique_lock lock(access_);
    return driver().vkMergePipelineCaches(device, dst, count, src);
}

void PipelineCache::release(VkDevice device, VkPipelineCache cache) {
    if (!cache) return;
    std::unique_lock lock(mutex_);
    wait_import(lock, cache);
    if (importing_ == cache) clear_import_locked();
    if (transient_ != cache) return;
    if (populated_) save_cache(device, cache, version_, transient_file);
    transient_ = VK_NULL_HANDLE;
    populated_ = false;
}

VkPipelineCache PipelineCache::get(VkPhysicalDevice gpu, VkDevice device, VkPipelineCache guest,
                                   std::shared_lock<std::shared_mutex>& use) {
    std::lock_guard lock(mutex_);
    // Hold through the driver call so merge and shutdown see a stable cache.
    use = std::shared_lock(access_);
    if (guest && guest == importing_ &&
        import_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        // Only a successful import can replace a pinned snapshot.
        if (import_result(import_) == VK_SUCCESS) clear_import_locked();
        else snapshot_ = {};
    }
    if (stopping_ || (guest && (guest != transient_ || populated_))) return guest;
    if (!guest) {
        dirty_ = true;
        if (initialized_) return owned_;
        initialized_ = true;
    }
    VkPhysicalDeviceProperties props{};
    driver().vkGetPhysicalDeviceProperties(gpu, &props);
    version_ = props.driverVersion;
    VkPipelineCacheCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    const char* file = guest ? transient_file : implicit_file;
    auto data = read_cache(file, props, info.initialDataSize);
    info.pInitialData = data.get();
    VkPipelineCache cache{};
    const auto create = driver().vkCreatePipelineCache;
    VkResult status = VK_SUCCESS;
    if (guest) {
        // Leave empty caches empty until first use. All other operations
        // pass through the same lock before accessing a tracked handle.
        populated_ = true;
        if (data && (status = create(device, &info, nullptr, &cache)) == VK_SUCCESS) {
            status = driver().vkMergePipelineCaches(device, guest, 1, &cache);
            driver().vkDestroyPipelineCache(device, cache, nullptr);
        }
    } else {
        status = create(device, &info, nullptr, &cache);
        if (status != VK_SUCCESS && data) {
            info.initialDataSize = 0;
            info.pInitialData = nullptr;
            status = create(device, &info, nullptr, &cache);
        }
        if (status == VK_SUCCESS) owned_ = cache;
    }
    if (trace_vulkan())
        std::fprintf(stderr, "[Artlet][Vulkan] %s initial=%zu status=%d\n",
                     file, info.initialDataSize, status);
    return guest ? guest : owned_;
}

void PipelineCache::flush(VkDevice device, bool destroy) {
    std::unique_lock lock(mutex_);
    stopping_ = true;
    wait_import(lock, importing_);
    if (destroy) clear_import_locked();
    // The worker takes only access_. Always wait for it before taking this lock.
    std::unique_lock idle(access_);
    if (populated_) save_cache(device, transient_, version_, transient_file);
    transient_ = VK_NULL_HANDLE;
    populated_ = false;
    if (!owned_) return;
    if (dirty_) save_cache(device, owned_, version_, implicit_file);
    dirty_ = false;
    if (destroy) {
        driver().vkDestroyPipelineCache(device, owned_, nullptr);
        owned_ = VK_NULL_HANDLE;
    }
}

}  // namespace artlet::guest::vk
