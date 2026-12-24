#include "guest/ndk/vulkan_pipeline_cache.hpp"
#include "guest/ndk/vulkan_extensions.hpp"
#include "platform/app_paths.hpp"
#include "platform/private_files.hpp"

#include <cstdio>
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
    VkPipelineCacheHeaderVersionOne vk{};
    std::memcpy(&vk, bytes.get(), sizeof(vk));
    if (vk.headerSize != sizeof(vk) || vk.headerVersion != VK_PIPELINE_CACHE_HEADER_VERSION_ONE ||
        vk.vendorID != gpu.vendorID || vk.deviceID != gpu.deviceID ||
        std::memcmp(vk.pipelineCacheUUID, gpu.pipelineCacheUUID, VK_UUID_SIZE)) return {};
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

void PipelineCache::track(VkPipelineCache cache) {
    std::lock_guard lock(mutex_);
    if (!transient_) transient_ = cache;
}

void PipelineCache::forget(VkPipelineCache cache) {
    std::lock_guard lock(mutex_);
    if (transient_ != cache) return;
    transient_ = VK_NULL_HANDLE;
    populated_ = false;
}

void PipelineCache::release(VkDevice device, VkPipelineCache cache) {
    std::lock_guard lock(mutex_);
    if (transient_ != cache) return;
    if (populated_) save_cache(device, cache, version_, transient_file);
    transient_ = VK_NULL_HANDLE;
    populated_ = false;
}

VkPipelineCache PipelineCache::get(VkPhysicalDevice gpu, VkDevice device, VkPipelineCache guest) {
    std::lock_guard lock(mutex_);
    if (guest && (guest != transient_ || populated_)) return guest;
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
    std::lock_guard lock(mutex_);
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
