#include "guest/ndk/ndk_apis.hpp"
#include "guest/ndk/vulkan_dispatch.hpp"
#include "guest/translate/aapcs64.hpp"

#include <bit>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace artlet::guest::vk {
namespace {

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
#if defined(__linux__)
    result.image_format = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties2>(
        dlsym(lib, "vkGetPhysicalDeviceImageFormatProperties2"));
    result.format = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties2>(
        dlsym(lib, "vkGetPhysicalDeviceFormatProperties2"));
#endif
#define ARTLET_VK_Core(name)                                                                       \
    result.name = reinterpret_cast<PFN_##name>(dlsym(lib, #name));                                 \
    if (!result.name) {                                                                            \
        std::fprintf(stderr, "[Artlet][Vulkan] missing driver entry %s\n", #name);                 \
        dlclose(lib);                                                                              \
        return {};                                                                                 \
    }
#define ARTLET_VK_Bridge(name) ARTLET_VK_Core(name)
#define ARTLET_VK_Local(name)
#define ARTLET_VK(scope, kind, name) ARTLET_VK_##kind(name)
#include "guest/ndk/vulkan_commands.inc"
#undef ARTLET_VK
#undef ARTLET_VK_Core
#undef ARTLET_VK_Bridge
#undef ARTLET_VK_Local
    result.available = true;
    return result;
}

struct Instance {
    bool surface = false;
    bool android = false;
};
std::mutex instances_mutex;
std::unordered_map<VkInstance, Instance> instances;

constexpr VkExtensionProperties instance_extensions[] = {
    {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_SURFACE_SPEC_VERSION},
    {VK_KHR_ANDROID_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_SPEC_VERSION},
};
constexpr VkExtensionProperties device_extensions[] = {
    {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_SWAPCHAIN_SPEC_VERSION},
};

// Private transport extensions. The guest still sees the same Vulkan 1.0 WSI.
#ifdef __APPLE__
constexpr const char* sharing_extensions[] = {VK_EXT_METAL_OBJECTS_EXTENSION_NAME};
#else
constexpr const char* sharing_extensions[] = {
    VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
    VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME};
#endif

bool can_export(VkPhysicalDevice gpu) {
    VkPhysicalDeviceProperties props{};
    driver().vkGetPhysicalDeviceProperties(gpu, &props);
    if (props.apiVersion < VK_API_VERSION_1_1) return false;
    uint32_t count = 0;
    auto enumerate = driver().vkEnumerateDeviceExtensionProperties;
    if (enumerate(gpu, nullptr, &count, nullptr) != VK_SUCCESS) return false;
    std::vector<VkExtensionProperties> available(count);
    if (enumerate(gpu, nullptr, &count, available.data()) != VK_SUCCESS) return false;
    for (auto name : sharing_extensions) {
        if (std::none_of(available.begin(), available.end(), [name](const auto& ext) {
                return !std::strcmp(ext.extensionName, name);
            })) return false;
    }
    return true;
}

// A guest allocation callback is not a host-callable function. Use the
// driver's default allocation policy consistently for creation and teardown.
template <typename T>
T host_arg(T value) {
    return value;
}
const VkAllocationCallbacks* host_arg(const VkAllocationCallbacks*) {
    return nullptr;
}

template <auto Member, typename Fn>
struct Forward;
template <auto Member, typename R, typename... Args>
struct Forward<Member, R (*)(Args...)> {
    static R call(Args... args) { return (driver().*Member)(host_arg(args)...); }
};

// Android LP64 and the two host ABIs share Vulkan data layouts, not calling
// conventions. Decode the signature, including stack arguments of barriers
// and the FP arguments of dynamic state commands.
template <typename T, size_t I>
T argument(const VulkanArgs& args) {
    if constexpr (std::is_same_v<T, float>) {
        static_assert(I >= 1 && I <= 3);
        return std::bit_cast<float>(args.fp[I - 1]);
    } else {
        uint64_t raw = I < 8 ? args.x[I] : args.stack[I - 8];
        if constexpr (std::is_pointer_v<T>) {
            // Opaque Vulkan handles can contain all 64 bits (including
            // validation-layer IDs). Only normalize actual data pointers.
            using Pointee = std::remove_pointer_t<T>;
            if constexpr (std::is_void_v<Pointee> || requires { sizeof(Pointee); })
                raw = translate::strip_a64_tbi(raw);
            return reinterpret_cast<T>(raw);
        } else {
            return static_cast<T>(raw);
        }
    }
}

template <auto Fn, typename R, typename... Args, size_t... I>
uint64_t invoke(const VulkanArgs& args, R (*)(Args...), std::index_sequence<I...>) {
    if constexpr (std::is_void_v<R>) {
        Fn(argument<Args, I>(args)...);
        return 0;
    } else if constexpr (std::is_pointer_v<R>) {
        return reinterpret_cast<uintptr_t>(Fn(argument<Args, I>(args)...));
    } else {
        return static_cast<uint64_t>(Fn(argument<Args, I>(args)...));
    }
}

enum class Scope {
    Global,
    Instance,
    Device,
    Surface,
    Android,
    Swapchain
};
struct Entry {
    Scope scope;
    VulkanSymbol symbol;
};

template <auto Fn, typename R, typename... Args>
Entry entry(Scope scope, const char* name, R (*)(Args...)) {
    return {scope,
            {name, reinterpret_cast<void*>(Fn),
             [](const VulkanArgs& args) {
                 return invoke<Fn>(args, Fn, std::index_sequence_for<Args...>{});
             },
             std::is_same_v<R, PFN_vkVoidFunction>}};
}

#define ARTLET_VK_Core(name) (&Forward<&Driver::name, PFN_##name>::call)
#define ARTLET_VK_Bridge(name) (&name)
#define ARTLET_VK_Local(name) (&name)
#define ARTLET_VK(scope, kind, name)                                                               \
    entry<ARTLET_VK_##kind(name)>(Scope::scope, #name,                                             \
                                  static_cast<PFN_##name>(ARTLET_VK_##kind(name))),
const Entry commands[] = {
#include "guest/ndk/vulkan_commands.inc"
};
#undef ARTLET_VK
#undef ARTLET_VK_Core
#undef ARTLET_VK_Bridge
#undef ARTLET_VK_Local

const Entry* lookup(const char* name) {
    if (!name) return nullptr;
    static const auto table = [] {
        std::unordered_map<std::string_view, const Entry*> map;
        for (const auto& cmd : commands)
            map.emplace(cmd.symbol.name, &cmd);
        return map;
    }();
    auto it = table.find(name);
    return it == table.end() ? nullptr : it->second;
}

}  // namespace

const Driver& driver() {
    static const Driver value = load_driver();
    return value;
}

bool has_android_surface(VkInstance instance) {
    std::lock_guard lock(instances_mutex);
    auto it = instances.find(instance);
    return it != instances.end() && it->second.android;
}

PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance instance, const char* name) {
    auto* cmd = lookup(name);
    if (!cmd) return nullptr;
    if (!instance && cmd->scope != Scope::Global) return nullptr;
    if (instance) {
        std::lock_guard lock(instances_mutex);
        auto it = instances.find(instance);
        if (it == instances.end() || (cmd->scope == Scope::Surface && !it->second.surface) ||
            (cmd->scope == Scope::Android && !it->second.android))
            return nullptr;
    }
    return reinterpret_cast<PFN_vkVoidFunction>(cmd->symbol.native);
}

PFN_vkVoidFunction vkGetDeviceProcAddr(VkDevice device, const char* name) {
    auto* cmd = lookup(name);
    if (!device || !cmd) return nullptr;
    if (cmd->scope != Scope::Device && !(cmd->scope == Scope::Swapchain && has_swapchain(device)))
        return nullptr;
    return reinterpret_cast<PFN_vkVoidFunction>(cmd->symbol.native);
}

VkResult vkEnumerateInstanceVersion(uint32_t* version) {
    *version = VK_API_VERSION_1_0;
    return VK_SUCCESS;
}

VkResult vkEnumerateInstanceLayerProperties(uint32_t* count, VkLayerProperties*) {
    *count = 0;
    return VK_SUCCESS;
}

VkResult
vkEnumerateDeviceLayerProperties(VkPhysicalDevice, uint32_t* count, VkLayerProperties* out) {
    return vkEnumerateInstanceLayerProperties(count, out);
}

VkResult vkEnumerateInstanceExtensionProperties(const char* layer,
                                                uint32_t* count,
                                                VkExtensionProperties* out) {
    if (layer) return VK_ERROR_LAYER_NOT_PRESENT;
    if (!driver().available) return VK_ERROR_INCOMPATIBLE_DRIVER;
    return enumerate(count, out, instance_extensions, std::size(instance_extensions));
}

VkResult vkEnumerateDeviceExtensionProperties(VkPhysicalDevice,
                                              const char* layer,
                                              uint32_t* count,
                                              VkExtensionProperties* out) {
    if (layer) return VK_ERROR_LAYER_NOT_PRESENT;
    return enumerate(count, out, device_extensions, std::size(device_extensions));
}

VkResult
vkCreateInstance(const VkInstanceCreateInfo* info, const VkAllocationCallbacks*, VkInstance* out) {
    if (!info || !out) return VK_ERROR_INITIALIZATION_FAILED;
    if (!driver().available) return VK_ERROR_INCOMPATIBLE_DRIVER;
    if (info->enabledLayerCount) return VK_ERROR_LAYER_NOT_PRESENT;
    Instance extensions;
    for (uint32_t i = 0; i < info->enabledExtensionCount; ++i) {
        const std::string_view name(info->ppEnabledExtensionNames[i]);
        if (name == VK_KHR_SURFACE_EXTENSION_NAME)
            extensions.surface = true;
        else if (name == VK_KHR_ANDROID_SURFACE_EXTENSION_NAME)
            extensions.android = true;
        else
            return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    if (extensions.android && !extensions.surface) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkApplicationInfo app{};
    if (info->pApplicationInfo) app = *info->pApplicationInfo;
    if (VK_VERSION_MAJOR(app.apiVersion) > 1 || VK_VERSION_MINOR(app.apiVersion) > 0)
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pNext = nullptr;
    app.apiVersion = VK_API_VERSION_1_0;
    auto version = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
        driver().vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion"));
    uint32_t supported = 0;
    if (version && version(&supported) == VK_SUCCESS && supported >= VK_API_VERSION_1_1)
        app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo host{};
    host.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    host.pApplicationInfo = &app;
    auto status = driver().vkCreateInstance(&host, nullptr, out);
    if (status == VK_SUCCESS) {
        std::lock_guard lock(instances_mutex);
        instances.emplace(*out, extensions);
    }
    return status;
}

void vkDestroyInstance(VkInstance instance, const VkAllocationCallbacks*) {
    if (!instance) return;
    {
        std::lock_guard lock(instances_mutex);
        instances.erase(instance);
    }
    driver().vkDestroyInstance(instance, nullptr);
}

void vkGetPhysicalDeviceProperties(VkPhysicalDevice gpu, VkPhysicalDeviceProperties* props) {
    driver().vkGetPhysicalDeviceProperties(gpu, props);
    props->apiVersion = VK_API_VERSION_1_0;
}

VkResult vkCreateDevice(VkPhysicalDevice gpu,
                        const VkDeviceCreateInfo* info,
                        const VkAllocationCallbacks*,
                        VkDevice* out) {
    if (!info || !out) return VK_ERROR_INITIALIZATION_FAILED;
    for (uint32_t i = 0; i < info->enabledExtensionCount; ++i) {
        if (std::strcmp(info->ppEnabledExtensionNames[i], VK_KHR_SWAPCHAIN_EXTENSION_NAME))
            return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    // Window-system integration is implemented by Artlet, not the host ICD.
    VkDeviceCreateInfo host = *info;
    host.enabledExtensionCount = 0;
    host.ppEnabledExtensionNames = nullptr;
    host.enabledLayerCount = 0;
    host.ppEnabledLayerNames = nullptr;
    host.pNext = nullptr;
    if (info->enabledExtensionCount && can_export(gpu)) {
        host.enabledExtensionCount = std::size(sharing_extensions);
        host.ppEnabledExtensionNames = sharing_extensions;
    }
    auto status = driver().vkCreateDevice(gpu, &host, nullptr, out);
    if (status != VK_SUCCESS && host.enabledExtensionCount) {
        host.enabledExtensionCount = 0;
        host.ppEnabledExtensionNames = nullptr;
        status = driver().vkCreateDevice(gpu, &host, nullptr, out);
    }
    if (status == VK_SUCCESS) add_device(gpu, *out, host, info->enabledExtensionCount != 0);
    return status;
}

void vkDestroyDevice(VkDevice device, const VkAllocationCallbacks*) {
    if (!device) return;
    remove_device(device);
    driver().vkDestroyDevice(device, nullptr);
}

}  // namespace artlet::guest::vk

namespace artlet::guest {
void register_ndk_vulkan_symbols(const std::function<void(const VulkanSymbol&)>& add) {
    for (const auto& command : vk::commands)
        add(command.symbol);
}
}  // namespace artlet::guest
