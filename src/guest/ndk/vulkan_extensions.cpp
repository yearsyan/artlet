#include "guest/ndk/vulkan_extensions.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string_view>

namespace artlet::guest::vk {
namespace {

enum class Source { Wsi, Promoted, Native };
struct ExtensionInfo {
    Extension bit;
    VkExtensionProperties spec;
    Source source;
    uint64_t dependencies = 0;
};

#define SPEC(name) {VK_##name##_EXTENSION_NAME, VK_##name##_SPEC_VERSION}
constexpr ExtensionInfo instances[] = {
    {SurfaceExt, SPEC(KHR_SURFACE), Source::Wsi},
    {AndroidSurface, SPEC(KHR_ANDROID_SURFACE), Source::Wsi, SurfaceExt},
    {Surface2, SPEC(KHR_GET_SURFACE_CAPABILITIES_2), Source::Wsi, SurfaceExt},
    {Properties2, SPEC(KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2), Source::Promoted},
    {GroupCreation, SPEC(KHR_DEVICE_GROUP_CREATION), Source::Promoted},
    {MemoryCaps, SPEC(KHR_EXTERNAL_MEMORY_CAPABILITIES), Source::Promoted, Properties2},
    {FenceCaps, SPEC(KHR_EXTERNAL_FENCE_CAPABILITIES), Source::Promoted, Properties2},
    {SemaphoreCaps, SPEC(KHR_EXTERNAL_SEMAPHORE_CAPABILITIES), Source::Promoted, Properties2},
};
constexpr ExtensionInfo devices[] = {
    {Swapchain, SPEC(KHR_SWAPCHAIN), Source::Wsi, SurfaceExt},
    {Bind2, SPEC(KHR_BIND_MEMORY_2), Source::Promoted},
    {Requirements2, SPEC(KHR_GET_MEMORY_REQUIREMENTS_2), Source::Promoted},
    {Maintenance1, SPEC(KHR_MAINTENANCE_1), Source::Promoted},
    {Maintenance2, SPEC(KHR_MAINTENANCE_2), Source::Promoted},
    {Maintenance3, SPEC(KHR_MAINTENANCE_3), Source::Promoted, Properties2},
    {Ycbcr, SPEC(KHR_SAMPLER_YCBCR_CONVERSION), Source::Promoted,
        Properties2 | Maintenance1 | Bind2 | Requirements2},
    {DescriptorTemplate, SPEC(KHR_DESCRIPTOR_UPDATE_TEMPLATE), Source::Promoted},
    {Group, SPEC(KHR_DEVICE_GROUP), Source::Promoted, GroupCreation},
    {Dedicated, SPEC(KHR_DEDICATED_ALLOCATION), Source::Promoted, Requirements2},
    {DrawParameters, SPEC(KHR_SHADER_DRAW_PARAMETERS), Source::Promoted},
    {Multiview, SPEC(KHR_MULTIVIEW), Source::Promoted, Properties2},
    {Storage16, SPEC(KHR_16BIT_STORAGE), Source::Promoted, Properties2 | StorageClass},
    {StorageClass, SPEC(KHR_STORAGE_BUFFER_STORAGE_CLASS), Source::Promoted},
    {VariablePointers, SPEC(KHR_VARIABLE_POINTERS), Source::Promoted, Properties2 | StorageClass},
    {RelaxedLayout, SPEC(KHR_RELAXED_BLOCK_LAYOUT), Source::Promoted},
    {ExternalMemory, SPEC(KHR_EXTERNAL_MEMORY), Source::Promoted, MemoryCaps},
    {ExternalFence, SPEC(KHR_EXTERNAL_FENCE), Source::Promoted, FenceCaps},
    {ExternalSemaphore, SPEC(KHR_EXTERNAL_SEMAPHORE), Source::Promoted, SemaphoreCaps},
    // No additional entry points or platform handles. These extensions
    // require actual driver support and must also be enabled on the host.
    {ImageFormatList, SPEC(KHR_IMAGE_FORMAT_LIST), Source::Native},
    {MemoryBudget, SPEC(EXT_MEMORY_BUDGET), Source::Native, Properties2},
    {MirrorClamp, SPEC(KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE), Source::Native},
    {Float16Int8, SPEC(KHR_SHADER_FLOAT16_INT8), Source::Native, Properties2},
    {ScalarLayout, SPEC(EXT_SCALAR_BLOCK_LAYOUT), Source::Native, Properties2},
    {ViewportLayer, SPEC(EXT_SHADER_VIEWPORT_INDEX_LAYER), Source::Native},
    {AtomicInt64, SPEC(KHR_SHADER_ATOMIC_INT64), Source::Native, Properties2},
    {AstcHdr, SPEC(EXT_TEXTURE_COMPRESSION_ASTC_HDR), Source::Native, Properties2},
    {AstcDecode, SPEC(EXT_ASTC_DECODE_MODE), Source::Native, Properties2},
    {DriverProperties, SPEC(KHR_DRIVER_PROPERTIES), Source::Native, Properties2},
};
#undef SPEC

constexpr uint64_t native_device_extensions = [] {
    uint64_t mask = 0;
    for (const auto& ext : devices)
        if (ext.source == Source::Native) mask |= ext.bit;
    return mask;
}();

const VkExtensionProperties* find(std::span<const VkExtensionProperties> list, const char* name) {
    for (const auto& property : list)
        if (!std::strcmp(property.extensionName, name)) return &property;
    return nullptr;
}

std::span<const ExtensionInfo> entries(Extensions::Scope scope) {
    if (scope == Extensions::Scope::Instance) return instances;
    return devices;
}

Extensions collect(Extensions::Scope scope, uint32_t version,
                   std::span<const VkExtensionProperties> native = {}) {
    Extensions result;
    result.scope = scope;
    for (const auto& ext : entries(scope)) {
        auto prop = ext.spec;
        if (ext.source == Source::Promoted && version < VK_API_VERSION_1_1) continue;
        if (ext.source == Source::Native) {
            auto* host = find(native, prop.extensionName);
            if (!host) continue;
            prop.specVersion = std::min(prop.specVersion, host->specVersion);
        }
        result.available |= ext.bit;
        result.properties.push_back(prop);
    }
    return result;
}

}  // namespace

bool trace_vulkan() {
    static const bool enabled = [] {
        const auto* value = std::getenv("ARTLET_TRACE_VULKAN");
        return value && !std::strcmp(value, "1");
    }();
    return enabled;
}

uint32_t device_version(VkPhysicalDevice gpu) {
    VkPhysicalDeviceProperties props{};
    driver().vkGetPhysicalDeviceProperties(gpu, &props);
    return props.apiVersion >= VK_API_VERSION_1_1 ? driver().api_version : VK_API_VERSION_1_0;
}

Extensions instance_extensions(uint32_t version) {
    return collect(Extensions::Scope::Instance, version);
}

Extensions device_extensions(VkPhysicalDevice gpu) {
    const auto version = device_version(gpu);
    const auto query = driver().vkEnumerateDeviceExtensionProperties;
    std::vector<VkExtensionProperties> native;
    for (int retry = 0; retry < 3; ++retry) {
        uint32_t count = 0;
        if (query(gpu, nullptr, &count, nullptr) != VK_SUCCESS || !count) break;
        native.resize(count);
        auto result = query(gpu, nullptr, &count, native.data());
        if (result == VK_SUCCESS) {
            native.resize(count);
            break;
        }
        native.clear();
        if (result != VK_INCOMPLETE) break;
    }
    auto result = collect(Extensions::Scope::Device, version, native);
    result.export_images = version >= VK_API_VERSION_1_1;
    for (const auto* name : sharing_extensions)
        result.export_images &= find(native, name) != nullptr;
    return result;
}

VkResult enable_extensions(Extensions& extensions, uint32_t count, const char* const* names,
                           Enabled& enabled) {
    if (count && !names) return VK_ERROR_EXTENSION_NOT_PRESENT;
    const auto table = entries(extensions.scope);
    uint64_t selected = enabled.extensions;
    uint64_t required = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const char* name = names[i];
        auto ext = std::find_if(table.begin(), table.end(), [name](const ExtensionInfo& item) {
            return name && !std::strcmp(item.spec.extensionName, name);
        });
        if (ext == table.end() || !(extensions.available & ext->bit)) {
            if (trace_vulkan()) std::fprintf(stderr, "[Artlet][Vulkan] unavailable extension %s\n",
                                              name ? name : "(null)");
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        }
        if (selected & ext->bit) continue;
        selected |= ext->bit;
        if (ext->source == Source::Wsi || enabled.version < VK_API_VERSION_1_1)
            required |= ext->dependencies;
    }
    if (required & ~selected) return VK_ERROR_EXTENSION_NOT_PRESENT;
    for (const auto& ext : table)
        if (ext.source == Source::Native && (selected & ~enabled.extensions & ext.bit))
            extensions.host_names.push_back(ext.spec.extensionName);
    enabled.extensions = selected;
    return VK_SUCCESS;
}

// The two guest backends and both drivers use the same LP64 structure layout.
// Forward only supported, callback-free feature chains, without editing guest
// storage. A virtual device group always contains one physical device.
VkResult validate_device_chain(const VkDeviceCreateInfo& info, VkPhysicalDevice gpu, Enabled enabled) {
    uint64_t seen = 0;
    for (auto* p = static_cast<const VkBaseInStructure*>(info.pNext); p; p = p->pNext) {
        uint64_t bit;
        switch (p->sType) {
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2:
                if (info.pEnabledFeatures) return VK_ERROR_INITIALIZATION_FAILED;
                bit = Properties2;
                break;
            case VK_STRUCTURE_TYPE_DEVICE_GROUP_DEVICE_CREATE_INFO: {
                auto& group = *reinterpret_cast<const VkDeviceGroupDeviceCreateInfo*>(p);
                if (group.physicalDeviceCount &&
                    (group.physicalDeviceCount != 1 || !group.pPhysicalDevices ||
                     group.pPhysicalDevices[0] != gpu)) return VK_ERROR_FEATURE_NOT_PRESENT;
                bit = Group;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES: bit = Storage16; break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES: bit = Float16Int8; break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES: bit = ScalarLayout; break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES: bit = AtomicInt64; break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TEXTURE_COMPRESSION_ASTC_HDR_FEATURES_EXT: bit = AstcHdr; break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ASTC_DECODE_FEATURES_EXT: bit = AstcDecode; break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES: bit = Multiview; break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VARIABLE_POINTERS_FEATURES: bit = VariablePointers; break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES: bit = Ycbcr; break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES: bit = DrawParameters; break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROTECTED_MEMORY_FEATURES:
                bit = 1ull << 63; // Core 1.1 only.
                break;
            default:
                if (trace_vulkan()) std::fprintf(stderr, "[Artlet][Vulkan] unsupported device sType=%d\n", p->sType);
                return VK_ERROR_FEATURE_NOT_PRESENT;
        }
        if (seen & bit) return VK_ERROR_INITIALIZATION_FAILED;
        // Features outside the guest's 1.1 core require explicit enablement
        // even when the host has promoted them to a newer core version.
        if ((enabled.version < VK_API_VERSION_1_1 || (bit & native_device_extensions)) &&
            !(enabled.extensions & bit))
            return VK_ERROR_FEATURE_NOT_PRESENT;
        seen |= bit;
    }
    return VK_SUCCESS;
}

}  // namespace artlet::guest::vk
