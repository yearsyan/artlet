#include "graphics/vulkan_capabilities.hpp"
#include "guest/ndk/ndk_apis.hpp"
#include "guest/ndk/vulkan_extensions.hpp"
#include "guest/translate/aapcs64.hpp"

#include <bit>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace artlet::guest::vk {
namespace {

std::mutex instances_mutex;
std::unordered_map<VkInstance, Enabled> instances;
std::unordered_map<VkPhysicalDevice, VkInstance> owners;

Enabled instance_enabled(VkInstance instance) {
    std::lock_guard lock(instances_mutex);
    auto it = instances.find(instance);
    return it == instances.end() ? Enabled{} : it->second;
}

Enabled physical_enabled(VkPhysicalDevice gpu) {
    std::lock_guard lock(instances_mutex);
    auto it = owners.find(gpu);
    return it == owners.end() ? Enabled{} : instances.at(it->second);
}

// Query only the structures supported by the guest API. Keep each guest's
// original chain intact, even if a newer host recognizes more structure types.
template<class T>
struct Output {
    T value{};
    T* target = nullptr;
    uint64_t required = 0;

    explicit Output(VkStructureType type, uint64_t extension = 0) : required(extension) {
        value.sType = type;
    }
    void link(VkBaseOutStructure* node, void*& head, const auto& supported) {
        if (target || node->sType != value.sType) return;
        target = reinterpret_cast<T*>(node);
        // A newer host may recognize a promoted feature even when the device
        // does not expose its extension to a 1.1 guest. Return zero in that case.
        if (required && !supported(required)) return;
        value.pNext = head;
        head = &value;
    }
    void copy_back() {
        if (!target) return;
        value.pNext = target->pNext;
        *target = value;
    }
};

template<class Root, class... Nodes>
void query_chain(VkPhysicalDevice gpu, Root* out, void (*query)(VkPhysicalDevice, Root*),
                 Output<Nodes>... nodes) {
    if (!query || !out) return;
    Root result{};
    result.sType = out->sType;
    std::optional<uint64_t> available;
    const auto supported = [&](uint64_t bit) {
        if (!available) available = device_extensions(gpu).available;
        return (*available & bit) != 0;
    };
    for (auto* p = static_cast<VkBaseOutStructure*>(out->pNext); p; p = p->pNext)
        (nodes.link(p, result.pNext, supported), ...);
    query(gpu, &result);
    result.pNext = out->pNext;
    *out = result;
    (nodes.copy_back(), ...);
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
    static R call(Args... args) {
        auto fn = driver().*Member;
        if (fn) return fn(host_arg(args)...);
        if constexpr (std::is_same_v<R, VkResult>) {
            return VK_ERROR_INCOMPATIBLE_DRIVER;
        } else if constexpr (!std::is_void_v<R>) {
            return R{};
        }
    }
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
        uint64_t raw;
        if constexpr (I < 8) raw = args.x[I];
        else raw = args.stack[I - 8];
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
    Swapchain,
    Instance11,
    Device11,
    Surface2,
    Swapchain11,
    Rectangles
};
struct Entry {
    Scope scope;
    VulkanSymbol symbol;
    uint64_t alias = 0;
};

template <auto Fn, typename R, typename... Args>
Entry entry(Scope scope, const char* name, R (*)(Args...), uint64_t alias = 0) {
    return {scope,
            {name, reinterpret_cast<void*>(Fn),
             [](const VulkanArgs& args) {
                 return invoke<Fn>(args, Fn, std::index_sequence_for<Args...>{});
             },
             std::is_same_v<R, PFN_vkVoidFunction>}, alias};
}

#define ARTLET_VK_Core(name) (&Forward<&Driver::name, PFN_##name>::call)
#define ARTLET_VK_Bridge(name) (&name)
#define ARTLET_VK_Local(name) (&name)
#define ARTLET_VK(scope, kind, name)                                                               \
    entry<ARTLET_VK_##kind(name)>(Scope::scope, #name,                                             \
                                  static_cast<PFN_##name>(ARTLET_VK_##kind(name))),
#define ARTLET_VK_PROMOTED(scope, kind, name, ext)                                                \
    ARTLET_VK(scope, kind, name)                                                                   \
    entry<ARTLET_VK_##kind(name)>(Scope::scope, #name "KHR",                                       \
                                  static_cast<PFN_##name##KHR>(ARTLET_VK_##kind(name)), ext),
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

bool has_android_surface(VkInstance instance) {
    return instance_enabled(instance).extensions & AndroidSurface;
}

PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance instance, const char* name) {
    const auto* cmd = lookup(name);
    if (!cmd || !gfx::vulkan_capabilities().api_version) return nullptr;
    const auto state = instance_enabled(instance);
    if (!instance && cmd->scope != Scope::Global) return nullptr;
    if (instance && !state.version) return nullptr;
    const auto has = [&](uint64_t mask) { return (state.extensions & mask) == mask; };
    const bool core11 = state.version >= VK_API_VERSION_1_1;
    switch (cmd->scope) {
        case Scope::Surface: if (!has(SurfaceExt)) return nullptr; break;
        case Scope::Surface2: if (!has(Surface2)) return nullptr; break;
        case Scope::Android: if (!has(AndroidSurface)) return nullptr; break;
        case Scope::Instance11:
            if (cmd->alias ? !has(cmd->alias) : !core11) return nullptr;
            break;
        // Device extension entry points can be queried before creating a
        // device. Their enablement is enforced by vkGetDeviceProcAddr.
        case Scope::Device11:
            if (cmd->alias ? driver().api_version < VK_API_VERSION_1_1 : !core11) return nullptr;
            break;
        case Scope::Rectangles:
        case Scope::Swapchain11:
            if (!has(SurfaceExt) || (!core11 && !has(GroupCreation))) return nullptr;
            break;
        default: break;
    }
    return reinterpret_cast<PFN_vkVoidFunction>(cmd->symbol.native);
}

PFN_vkVoidFunction vkGetDeviceProcAddr(VkDevice device, const char* name) {
    const auto* cmd = lookup(name);
    if (!device || !cmd) return nullptr;
    auto state = device_enabled(device);
    if (!state.version) return nullptr;
    const bool core11 = state.version >= VK_API_VERSION_1_1;
    switch (cmd->scope) {
        case Scope::Device: break;
        case Scope::Device11:
            if (cmd->alias ? !(state.extensions & cmd->alias) : !core11) return nullptr;
            break;
        case Scope::Swapchain11:
            if (!core11 && !(state.extensions & Group)) return nullptr;
            [[fallthrough]];
        case Scope::Swapchain:
            if (!(state.extensions & Swapchain)) return nullptr;
            break;
        default: return nullptr;
    }
    return reinterpret_cast<PFN_vkVoidFunction>(cmd->symbol.native);
}

VkResult vkEnumerateInstanceVersion(uint32_t* version) {
    if (!version) return VK_ERROR_INITIALIZATION_FAILED;
    *version = gfx::vulkan_capabilities().api_version ? driver().api_version : 0;
    return *version ? VK_SUCCESS : VK_ERROR_INCOMPATIBLE_DRIVER;
}

VkResult vkEnumerateInstanceLayerProperties(uint32_t* count, VkLayerProperties*) {
    if (!count) return VK_ERROR_INITIALIZATION_FAILED;
    *count = 0;
    return gfx::vulkan_capabilities().api_version ? VK_SUCCESS : VK_ERROR_INCOMPATIBLE_DRIVER;
}

VkResult
vkEnumerateDeviceLayerProperties(VkPhysicalDevice, uint32_t* count, VkLayerProperties* out) {
    return vkEnumerateInstanceLayerProperties(count, out);
}

VkResult vkEnumerateInstanceExtensionProperties(const char* layer,
                                                uint32_t* count,
                                                VkExtensionProperties* out) {
    if (layer) return VK_ERROR_LAYER_NOT_PRESENT;
    if (!gfx::vulkan_capabilities().api_version) {
        if (count) *count = 0;
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    auto list = instance_extensions(driver().api_version);
    return enumerate(count, out, list.properties.data(), list.properties.size());
}

VkResult vkEnumerateDeviceExtensionProperties(VkPhysicalDevice gpu,
                                              const char* layer,
                                              uint32_t* count,
                                              VkExtensionProperties* out) {
    if (layer) return VK_ERROR_LAYER_NOT_PRESENT;
    auto list = device_extensions(gpu);
    return enumerate(count, out, list.properties.data(), list.properties.size());
}

VkResult
vkCreateInstance(const VkInstanceCreateInfo* info, const VkAllocationCallbacks*, VkInstance* out) {
    if (!info || !out) return VK_ERROR_INITIALIZATION_FAILED;
    *out = VK_NULL_HANDLE;
    if (!gfx::vulkan_capabilities().api_version) return VK_ERROR_INCOMPATIBLE_DRIVER;
    if (info->enabledLayerCount) return VK_ERROR_LAYER_NOT_PRESENT;
    VkApplicationInfo app{};
    if (info->pApplicationInfo) app = *info->pApplicationInfo;
    if (VK_VERSION_MAJOR(app.apiVersion) > 1 ||
        (VK_VERSION_MINOR(app.apiVersion) && driver().api_version < VK_API_VERSION_1_1))
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    Enabled extensions{app.apiVersion >= VK_API_VERSION_1_1 ? VK_API_VERSION_1_1 : VK_API_VERSION_1_0};
    auto list = instance_extensions(driver().api_version);
    auto result = enable_extensions(list, info->enabledExtensionCount,
                                    info->ppEnabledExtensionNames, extensions);
    if (result != VK_SUCCESS) return result;
    if (trace_vulkan())
        std::fprintf(stderr, "[Artlet][Vulkan] create instance request=%u.%u guest=1.%u\n",
                     VK_VERSION_MAJOR(app.apiVersion), VK_VERSION_MINOR(app.apiVersion),
                     VK_VERSION_MINOR(extensions.version));
    auto status = create_host_instance(app, out);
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
        std::erase_if(owners, [instance](const auto& entry) { return entry.second == instance; });
        instances.erase(instance);
    }
    driver().vkDestroyInstance(instance, nullptr);
}

VkResult vkEnumeratePhysicalDevices(VkInstance instance, uint32_t* count, VkPhysicalDevice* out) {
    auto status = driver().vkEnumeratePhysicalDevices(instance, count, out);
    if (out && (status == VK_SUCCESS || status == VK_INCOMPLETE)) {
        std::lock_guard lock(instances_mutex);
        for (uint32_t i = 0; i < *count; ++i) owners[out[i]] = instance;
    }
    return status;
}

VkResult vkEnumeratePhysicalDeviceGroups(VkInstance instance, uint32_t* count,
                                         VkPhysicalDeviceGroupProperties* out) {
    if (!out) return vkEnumeratePhysicalDevices(instance, count, nullptr);
    std::vector<VkPhysicalDevice> gpus(std::max(1u, *count));
    auto status = vkEnumeratePhysicalDevices(instance, count, gpus.data());
    if (status != VK_SUCCESS && status != VK_INCOMPLETE) return status;
    for (uint32_t i = 0; i < *count; ++i) {
        out[i].physicalDeviceCount = 1;
        out[i].physicalDevices[0] = gpus[i];
        out[i].subsetAllocation = VK_FALSE;
    }
    return status;
}

static void cap_properties(VkPhysicalDeviceProperties& props) {
    props.apiVersion = props.apiVersion >= VK_API_VERSION_1_1
            ? driver().api_version : VK_API_VERSION_1_0;
}

void vkGetPhysicalDeviceProperties(VkPhysicalDevice gpu, VkPhysicalDeviceProperties* props) {
    driver().vkGetPhysicalDeviceProperties(gpu, props);
    cap_properties(*props);
}

void vkGetPhysicalDeviceProperties2(VkPhysicalDevice gpu, VkPhysicalDeviceProperties2* props) {
    if (!driver().vkGetPhysicalDeviceProperties2 || !props) return;
    query_chain(gpu, props, driver().vkGetPhysicalDeviceProperties2,
        Output<VkPhysicalDeviceDriverProperties>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, DriverProperties),
        Output<VkPhysicalDeviceIDProperties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES),
        Output<VkPhysicalDeviceSubgroupProperties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES),
        Output<VkPhysicalDeviceMultiviewProperties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_PROPERTIES),
        Output<VkPhysicalDevicePointClippingProperties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_POINT_CLIPPING_PROPERTIES),
        Output<VkPhysicalDeviceProtectedMemoryProperties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROTECTED_MEMORY_PROPERTIES),
        Output<VkPhysicalDeviceMaintenance3Properties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES));
    cap_properties(props->properties);
}

void vkGetPhysicalDeviceFeatures2(VkPhysicalDevice gpu, VkPhysicalDeviceFeatures2* out) {
    query_chain(gpu, out, driver().vkGetPhysicalDeviceFeatures2,
        Output<VkPhysicalDevice16BitStorageFeatures>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES),
        Output<VkPhysicalDeviceShaderFloat16Int8Features>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES, Float16Int8),
        Output<VkPhysicalDeviceScalarBlockLayoutFeatures>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES, ScalarLayout),
        Output<VkPhysicalDeviceShaderAtomicInt64Features>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES, AtomicInt64),
        Output<VkPhysicalDeviceTextureCompressionASTCHDRFeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TEXTURE_COMPRESSION_ASTC_HDR_FEATURES_EXT, AstcHdr),
        Output<VkPhysicalDeviceASTCDecodeFeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ASTC_DECODE_FEATURES_EXT, AstcDecode),
        Output<VkPhysicalDeviceMultiviewFeatures>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES),
        Output<VkPhysicalDeviceProtectedMemoryFeatures>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROTECTED_MEMORY_FEATURES),
        Output<VkPhysicalDeviceVariablePointersFeatures>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VARIABLE_POINTERS_FEATURES),
        Output<VkPhysicalDeviceSamplerYcbcrConversionFeatures>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES),
        Output<VkPhysicalDeviceShaderDrawParametersFeatures>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES));
}

// Native FD, Metal and Android buffer handles are private to the compositor.
// Keep the caller's sType and pNext intact when reporting no import/export.
void vkGetPhysicalDeviceExternalBufferProperties(VkPhysicalDevice,
        const VkPhysicalDeviceExternalBufferInfo*, VkExternalBufferProperties* out) {
    out->externalMemoryProperties = {};
}

void vkGetPhysicalDeviceExternalFenceProperties(VkPhysicalDevice,
        const VkPhysicalDeviceExternalFenceInfo*, VkExternalFenceProperties* out) {
    out->exportFromImportedHandleTypes = out->compatibleHandleTypes = out->externalFenceFeatures = 0;
}

void vkGetPhysicalDeviceExternalSemaphoreProperties(VkPhysicalDevice,
        const VkPhysicalDeviceExternalSemaphoreInfo*, VkExternalSemaphoreProperties* out) {
    out->exportFromImportedHandleTypes = out->compatibleHandleTypes = out->externalSemaphoreFeatures = 0;
}

VkResult vkGetPhysicalDeviceImageFormatProperties2(VkPhysicalDevice gpu,
        const VkPhysicalDeviceImageFormatInfo2* info, VkImageFormatProperties2* out) {
    if (!driver().vkGetPhysicalDeviceImageFormatProperties2) return VK_ERROR_INCOMPATIBLE_DRIVER;
    for (auto* p = static_cast<const VkBaseInStructure*>(info->pNext); p; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO &&
            reinterpret_cast<const VkPhysicalDeviceExternalImageFormatInfo*>(p)->handleType) {
            out->imageFormatProperties = {};
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        }
    }
    return driver().vkGetPhysicalDeviceImageFormatProperties2(gpu, info, out);
}

// The host device may have private FD or Metal interop enabled. Guest
// allocations and exports must stay within the capabilities reported above.
VkResult vkAllocateMemory(VkDevice device, const VkMemoryAllocateInfo* info,
                          const VkAllocationCallbacks*, VkDeviceMemory* out) {
    for (auto* p = static_cast<const VkBaseInStructure*>(info->pNext); p; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO ||
            p->sType == VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO) continue;
        if (p->sType == VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO &&
            !reinterpret_cast<const VkExportMemoryAllocateInfo*>(p)->handleTypes) continue;
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    return driver().vkAllocateMemory(device, info, nullptr, out);
}

template<class T>
static bool no_handles(const void* next, VkStructureType type) {
    const auto* ext = static_cast<const T*>(next);
    return !ext || (ext->sType == type && !ext->pNext && !ext->handleTypes);
}

VkResult vkCreateFence(VkDevice device, const VkFenceCreateInfo* info,
                       const VkAllocationCallbacks*, VkFence* out) {
    if (!no_handles<VkExportFenceCreateInfo>(info->pNext, VK_STRUCTURE_TYPE_EXPORT_FENCE_CREATE_INFO))
        return VK_ERROR_FEATURE_NOT_PRESENT;
    return driver().vkCreateFence(device, info, nullptr, out);
}

VkResult vkCreateSemaphore(VkDevice device, const VkSemaphoreCreateInfo* info,
                           const VkAllocationCallbacks*, VkSemaphore* out) {
    if (!no_handles<VkExportSemaphoreCreateInfo>(info->pNext, VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO))
        return VK_ERROR_FEATURE_NOT_PRESENT;
    return driver().vkCreateSemaphore(device, info, nullptr, out);
}

VkResult vkCreateBuffer(VkDevice device, const VkBufferCreateInfo* info,
                        const VkAllocationCallbacks*, VkBuffer* out) {
    if (!no_handles<VkExternalMemoryBufferCreateInfo>(info->pNext, VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO))
        return VK_ERROR_FEATURE_NOT_PRESENT;
    return driver().vkCreateBuffer(device, info, nullptr, out);
}

VkResult vkCreateImage(VkDevice device, const VkImageCreateInfo* info,
                       const VkAllocationCallbacks*, VkImage* out) {
    // The guest swapchain is not a host swapchain. Alias images would need
    // matching backing storage in both CreateImage and BindImageMemory2.
    for (auto* p = static_cast<const VkBaseInStructure*>(info->pNext); p; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO_KHR &&
            (device_enabled(device).extensions & ImageFormatList)) continue;
        if (p->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO &&
            !reinterpret_cast<const VkExternalMemoryImageCreateInfo*>(p)->handleTypes) continue;
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    return driver().vkCreateImage(device, info, nullptr, out);
}

VkResult vkBindImageMemory2(VkDevice device, uint32_t count, const VkBindImageMemoryInfo* binds) {
    if (!driver().vkBindImageMemory2) return VK_ERROR_INCOMPATIBLE_DRIVER;
    for (uint32_t i = 0; i < count; ++i)
        for (auto* p = static_cast<const VkBaseInStructure*>(binds[i].pNext); p; p = p->pNext)
            if (p->sType == VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_SWAPCHAIN_INFO_KHR)
                return VK_ERROR_FEATURE_NOT_PRESENT;
    return driver().vkBindImageMemory2(device, count, binds);
}

VkResult vkCreateDevice(VkPhysicalDevice gpu,
                        const VkDeviceCreateInfo* info,
                        const VkAllocationCallbacks*,
                        VkDevice* out) {
    if (!info || !out) return VK_ERROR_INITIALIZATION_FAILED;
    *out = VK_NULL_HANDLE;
    auto enabled = physical_enabled(gpu);
    if (!enabled.version) return VK_ERROR_INITIALIZATION_FAILED;
    enabled.version = std::min(enabled.version, device_version(gpu));
    auto ext = device_extensions(gpu);
    auto result = enable_extensions(ext, info->enabledExtensionCount,
                                    info->ppEnabledExtensionNames, enabled);
    if (result != VK_SUCCESS) return result;
    result = validate_device_chain(*info, gpu, enabled);
    if (result != VK_SUCCESS) return result;
    for (uint32_t i = 0; i < info->queueCreateInfoCount; ++i) {
        const auto& queue = info->pQueueCreateInfos[i];
        if (queue.pNext || (queue.flags && enabled.version < VK_API_VERSION_1_1))
            return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    VkDeviceCreateInfo host = *info;
    host.enabledLayerCount = 0;
    host.ppEnabledLayerNames = nullptr;
    const auto requested = ext.host_names.size();
    if (trace_vulkan()) {
        for (auto* name : ext.host_names)
            std::fprintf(stderr, "[Artlet][Vulkan] guest driver extension %s\n", name);
    }
    bool sharing = (enabled.extensions & Swapchain) && ext.export_images;
    if (sharing) {
        for (auto name : sharing_extensions)
            if (std::none_of(ext.host_names.begin(), ext.host_names.end(),
                             [name](const char* n) { return !std::strcmp(n, name); }))
                ext.host_names.push_back(name);
    }
    host.enabledExtensionCount = ext.host_names.size();
    host.ppEnabledExtensionNames = ext.host_names.data();
    auto status = driver().vkCreateDevice(gpu, &host, nullptr, out);
    if (status != VK_SUCCESS && sharing) {
        // A transport failure must never drop a guest-requested extension.
        sharing = false;
        host.enabledExtensionCount = requested;
        status = driver().vkCreateDevice(gpu, &host, nullptr, out);
    }
    if (status == VK_SUCCESS) add_device(gpu, *out, host, enabled, sharing);
    if (trace_vulkan())
        std::fprintf(stderr, "[Artlet][Vulkan] create device guest=1.%u extensions=%u status=%d\n",
                     VK_VERSION_MINOR(enabled.version), info->enabledExtensionCount, status);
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
