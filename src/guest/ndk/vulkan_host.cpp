#include "guest/ndk/vulkan_dispatch.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <string_view>
#include <vector>

namespace artlet::guest::vk {
namespace {

#if defined(__APPLE__) && defined(VK_EXT_layer_settings)
bool supports_layer_settings() {
    const auto enumerate = driver().vkEnumerateInstanceExtensionProperties;
    uint32_t count = 0;
    if (enumerate(nullptr, &count, nullptr) != VK_SUCCESS || !count) return false;
    std::vector<VkExtensionProperties> extensions(count);
    if (enumerate(nullptr, &count, extensions.data()) != VK_SUCCESS) return false;
    return std::any_of(extensions.begin(), extensions.begin() + count, [](const auto& ext) {
        return std::string_view(ext.extensionName) == VK_EXT_LAYER_SETTINGS_EXTENSION_NAME;
    });
}
#endif

Driver load_driver() {
#if defined(__APPLE__)
    // Use the Metal ICD directly. It needs neither an SDK install nor changes
    // to the process-wide ICD selection used by ANGLE.
    constexpr const char* paths[] = {"@loader_path/libMoltenVK.dylib",
                                     "/opt/homebrew/lib/libMoltenVK.dylib", "libMoltenVK.dylib"};
#else
    constexpr const char* paths[] = {"libvulkan.so.1"};
#endif
    void* lib = nullptr;
    for (auto path : paths) {
        lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (lib) break;
    }
    if (!lib) return {};
    Driver result;
    // Do not make a 1.0 driver unusable when an optional 1.1 export is absent.
    bool complete11 = true;
#define ARTLET_VK_Core(name)                                                                       \
    result.name = reinterpret_cast<PFN_##name>(dlsym(lib, #name));                                 \
    if (!result.name) {                                                                            \
        std::fprintf(stderr, "[Artlet][Vulkan] missing driver entry %s\n", #name);                 \
        dlclose(lib);                                                                              \
        return Driver{.error = "driver_entry_unavailable"};                                         \
    }
#define ARTLET_VK_Bridge(name) ARTLET_VK_Core(name)
#define ARTLET_VK_Local(name)
#define ARTLET_VK_Core11(name)                                                                    \
    result.name = reinterpret_cast<PFN_##name>(dlsym(lib, #name));                                 \
    complete11 &= result.name != nullptr;
#define ARTLET_VK_Bridge11(name) ARTLET_VK_Core11(name)
#define ARTLET_VK_Local11(name)
#define ARTLET_VK(scope, kind, name)                                                              \
    if constexpr (std::string_view(#scope).ends_with("11")) {                                     \
        ARTLET_VK_##kind##11(name)                                                                 \
    } else {                                                                                       \
        ARTLET_VK_##kind(name)                                                                     \
    }
#include "guest/ndk/vulkan_commands.inc"
#undef ARTLET_VK
#undef ARTLET_VK_Core
#undef ARTLET_VK_Bridge
#undef ARTLET_VK_Local
#undef ARTLET_VK_Core11
#undef ARTLET_VK_Bridge11
#undef ARTLET_VK_Local11
    auto version = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
        result.vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion"));
    uint32_t supported = 0;
    if (complete11 && version && version(&supported) == VK_SUCCESS && supported >= VK_API_VERSION_1_1)
        result.api_version = VK_API_VERSION_1_1;
    result.error = nullptr;
    return result;
}

}  // namespace

const Driver& driver() {
    static const Driver value = load_driver();
    return value;
}

VkResult create_host_instance(VkApplicationInfo app, VkInstance* out) {
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pNext = nullptr;
    app.apiVersion = driver().api_version;
    VkInstanceCreateInfo host{};
    host.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    host.pApplicationInfo = &app;
#if defined(__APPLE__) && defined(VK_EXT_layer_settings)
    // Only configure our own ICD instance. ANGLE may use MoltenVK too.
    // Keep explicit driver settings and the original path for older ICDs.
    static const bool configurable = supports_layer_settings();
    constexpr const char* extension = VK_EXT_LAYER_SETTINGS_EXTENSION_NAME;
    constexpr VkBool32 concurrent = VK_TRUE;
    constexpr uint32_t lz4 = 3;  // Compress retained MSL for cache export.
    VkLayerSettingEXT settings[2]{};
    VkLayerSettingsCreateInfoEXT options{};
    options.sType = VK_STRUCTURE_TYPE_LAYER_SETTINGS_CREATE_INFO_EXT;
    options.pSettings = settings;
    if (configurable) {
        constexpr auto compile = "MVK_CONFIG_SHOULD_MAXIMIZE_CONCURRENT_COMPILATION";
        constexpr auto compress = "MVK_CONFIG_SHADER_COMPRESSION_ALGORITHM";
        if (!std::getenv(compile))
            settings[options.settingCount++] = {
                "MoltenVK", compile, VK_LAYER_SETTING_TYPE_BOOL32_EXT, 1, &concurrent};
        if (!std::getenv(compress))
            settings[options.settingCount++] = {
                "MoltenVK", compress, VK_LAYER_SETTING_TYPE_UINT32_EXT, 1, &lz4};
        if (options.settingCount) {
            host.enabledExtensionCount = 1;
            host.ppEnabledExtensionNames = &extension;
            host.pNext = &options;
            if (const auto* trace = std::getenv("ARTLET_TRACE_VULKAN"); trace && std::string_view(trace) == "1")
                for (uint32_t i = 0; i < options.settingCount; ++i)
                    std::fprintf(stderr, "[Artlet][Vulkan] %s=%u\n", settings[i].pSettingName,
                                 *static_cast<const uint32_t*>(settings[i].pValues));
        }
    }
#endif
    return driver().vkCreateInstance(&host, nullptr, out);
}

const char* device_type(VkPhysicalDeviceType type) {
    switch (type) {
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "integrated";
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return "discrete";
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return "virtual";
        case VK_PHYSICAL_DEVICE_TYPE_CPU: return "cpu";
        default: return "other";
    }
}

namespace {
bool supports_graphics(const Driver& vk, VkPhysicalDevice gpu) {
    uint32_t count = 0;
    auto families = vk.vkGetPhysicalDeviceQueueFamilyProperties;
    families(gpu, &count, nullptr);
    if (!count) return false;
    std::vector<VkQueueFamilyProperties> queues(count);
    families(gpu, &count, queues.data());
    return std::any_of(queues.begin(), queues.begin() + count, [](const auto& q) {
        return q.queueCount && (q.queueFlags & VK_QUEUE_GRAPHICS_BIT);
    });
}

// PackageManager.FEATURE_VULKAN_HARDWARE_LEVEL requires all the features
// for a given level on the same hardware device.
int hardware_level(const VkPhysicalDeviceFeatures& f) {
    if (!f.textureCompressionETC2) return -1;
    return f.fullDrawIndexUint32 && f.imageCubeArray && f.independentBlend && f.geometryShader &&
           f.tessellationShader && f.sampleRateShading && f.textureCompressionASTC_LDR &&
           f.fragmentStoresAndAtomics && f.shaderImageGatherExtended &&
           f.shaderUniformBufferArrayDynamicIndexing && f.shaderSampledImageArrayDynamicIndexing;
}

}  // namespace

gfx::VulkanCapabilities inspect_devices(const Driver& vk, VkInstance instance) {
    gfx::VulkanCapabilities best;
    auto enumerate = vk.vkEnumeratePhysicalDevices;
    std::vector<VkPhysicalDevice> devices;
    VkResult status = VK_INCOMPLETE;
    for (int attempt = 0; attempt < 3 && status == VK_INCOMPLETE; ++attempt) {
        uint32_t count = 0;
        status = enumerate(instance, &count, nullptr);
        if (status != VK_SUCCESS || !count) {
            devices.clear();
            break;
        }
        devices.resize(count);
        status = enumerate(instance, &count, devices.data());
        devices.resize(count);
    }
    if (status != VK_SUCCESS) {
        best.reason = "device_enumeration_failed";
        return best;
    }
    best.reason = devices.empty() ? "no_physical_device" : "no_graphics_queue";
    int best_rank = -1;
    for (auto gpu : devices) {
        if (!supports_graphics(vk, gpu)) continue;
        VkPhysicalDeviceProperties props{};
        vk.vkGetPhysicalDeviceProperties(gpu, &props);
        const auto type = props.deviceType;
        const bool hardware = type == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ||
                              type == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ||
                              type == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU;
        VkPhysicalDeviceFeatures features{};
        vk.vkGetPhysicalDeviceFeatures(gpu, &features);
        const int level = hardware ? hardware_level(features) : -1;
        // Prefer hardware even when it lacks ETC2. A qualifying device
        // takes priority over any device that can only run the native API.
        const int rank = hardware ? 2 + level : 0;
        if (rank <= best_rank) continue;
        best_rank = rank;
        best.device = props.deviceName;
        best.type = device_type(type);
        best.api_version = std::min(vk.api_version, props.apiVersion >= VK_API_VERSION_1_1
                                                        ? VK_API_VERSION_1_1 : VK_API_VERSION_1_0);
        best.hardware_level = level;
        best.reason = hardware ? (level < 0 ? "missing_etc2" : "")
                               : (type == VK_PHYSICAL_DEVICE_TYPE_CPU ? "software_device"
                                                                     : "unknown_device_type");
    }
    return best;
}

}  // namespace artlet::guest::vk

namespace artlet::gfx {
namespace {
std::atomic<const VulkanCapabilities*> probed{nullptr};

VulkanCapabilities probe() {
    const auto& vk = guest::vk::driver();
    VulkanCapabilities result;
    if (vk.error) {
        result.reason = vk.error;
        return result;
    }
    VkInstance instance{};
    if (guest::vk::create_host_instance({}, &instance) != VK_SUCCESS) {
        result.reason = "instance_creation_failed";
        return result;
    }
    result = guest::vk::inspect_devices(vk, instance);
    vk.vkDestroyInstance(instance, nullptr);
    return result;
}

}  // namespace

const VulkanCapabilities& vulkan_capabilities() {
    if (auto* ready = probed_vulkan_capabilities()) return *ready;
    static const auto value = probe();
    probed.store(&value, std::memory_order_release);
    return value;
}

const VulkanCapabilities* probed_vulkan_capabilities() {
    return probed.load(std::memory_order_acquire);
}

}  // namespace artlet::gfx
