#include "guest/ndk/vulkan_extensions.hpp"

#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace vk = artlet::guest::vk;

namespace {
#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); \
    std::abort(); \
} } while (0)

void check_policy() {
    auto old = vk::instance_extensions(VK_API_VERSION_1_0);
    auto modern = vk::instance_extensions(VK_API_VERSION_1_1);
    CHECK(!(old.available & vk::Properties2));
    CHECK(modern.available & vk::Properties2);
    const char* android[] = {VK_KHR_ANDROID_SURFACE_EXTENSION_NAME, VK_KHR_SURFACE_EXTENSION_NAME};
    vk::Enabled state{VK_API_VERSION_1_0};
    CHECK(vk::enable_extensions(old, 1, android, state) == VK_ERROR_EXTENSION_NOT_PRESENT);
    CHECK(!state.extensions);
    CHECK(vk::enable_extensions(old, 2, android, state) == VK_SUCCESS);
    CHECK(state.extensions == (vk::AndroidSurface | vk::SurfaceExt));
    CHECK(old.host_names.empty());
    const char* props = VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME;
    CHECK(vk::enable_extensions(old, 1, &props, state) == VK_ERROR_EXTENSION_NOT_PRESENT);
    CHECK(vk::enable_extensions(modern, 1, &props, state) == VK_SUCCESS);
    CHECK(modern.host_names.empty());
    const char* metal = "VK_EXT_metal_surface";
    CHECK(vk::enable_extensions(modern, 1, &metal, state) == VK_ERROR_EXTENSION_NOT_PRESENT);

    VkPhysicalDeviceMultiviewFeatures mv{};
    mv.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES;
    VkPhysicalDeviceFeatures2 features{};
    features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    features.pNext = &mv;
    VkDeviceCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    info.pNext = &features;
    CHECK(vk::validate_device_chain(info, nullptr, state) == VK_ERROR_FEATURE_NOT_PRESENT);

    VkImportMemoryFdInfoKHR fd{};
    fd.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
    VkMemoryAllocateInfo allocation{};
    allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocation.pNext = &fd;
    VkDeviceMemory memory{};
    CHECK(vk::vkAllocateMemory(nullptr, &allocation, nullptr, &memory) == VK_ERROR_FEATURE_NOT_PRESENT);
    VkImageSwapchainCreateInfoKHR alias{};
    alias.sType = VK_STRUCTURE_TYPE_IMAGE_SWAPCHAIN_CREATE_INFO_KHR;
    VkImageCreateInfo image{};
    image.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    image.pNext = &alias;
    VkImage invalid{};
    CHECK(vk::vkCreateImage(nullptr, &image, nullptr, &invalid) == VK_ERROR_FEATURE_NOT_PRESENT);
    state.extensions |= vk::Multiview;
    CHECK(vk::validate_device_chain(info, nullptr, state) == VK_SUCCESS);
    state = {VK_API_VERSION_1_1};
    CHECK(vk::validate_device_chain(info, nullptr, state) == VK_SUCCESS);
    CHECK(info.pNext == &features && features.pNext == &mv);
    mv.pNext = &mv;
    CHECK(vk::validate_device_chain(info, nullptr, state) == VK_ERROR_INITIALIZATION_FAILED);
    mv.pNext = nullptr;
    info.pEnabledFeatures = &features.features;
    CHECK(vk::validate_device_chain(info, nullptr, state) == VK_ERROR_INITIALIZATION_FAILED);
    info.pEnabledFeatures = nullptr;
    VkBaseInStructure unsupported{};
    unsupported.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    mv.pNext = &unsupported;
    CHECK(vk::validate_device_chain(info, nullptr, state) == VK_ERROR_FEATURE_NOT_PRESENT);
}

void check_buffer(VkDevice device, VkPhysicalDevice gpu) {
    auto proc = [device](const char* name) {
        auto fn = vk::vkGetDeviceProcAddr(device, name);
        CHECK(fn);
        return fn;
    };
    VkBufferCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    info.size = 1024;
    info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer buffer{};
    CHECK(reinterpret_cast<PFN_vkCreateBuffer>(proc("vkCreateBuffer"))(
            device, &info, nullptr, &buffer) == VK_SUCCESS);
    VkBufferMemoryRequirementsInfo2 query{};
    query.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2;
    query.buffer = buffer;
    VkMemoryDedicatedRequirements dedicated{};
    dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS;
    VkMemoryRequirements2 req{};
    req.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
    req.pNext = &dedicated;
    reinterpret_cast<PFN_vkGetBufferMemoryRequirements2>(proc("vkGetBufferMemoryRequirements2"))(
            device, &query, &req);
    CHECK(req.memoryRequirements.size >= info.size && req.memoryRequirements.memoryTypeBits);
    CHECK(req.pNext == &dedicated);
    VkPhysicalDeviceMemoryProperties props{};
    vk::driver().vkGetPhysicalDeviceMemoryProperties(gpu, &props);
    VkMemoryDedicatedAllocateInfo only{};
    only.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    only.buffer = buffer;
    VkMemoryAllocateInfo alloc{};
    alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    if (dedicated.requiresDedicatedAllocation) alloc.pNext = &only;
    alloc.allocationSize = req.memoryRequirements.size;
    alloc.memoryTypeIndex = std::countr_zero(req.memoryRequirements.memoryTypeBits);
    CHECK(alloc.memoryTypeIndex < props.memoryTypeCount);
    VkDeviceMemory memory{};
    CHECK(reinterpret_cast<PFN_vkAllocateMemory>(proc("vkAllocateMemory"))(
            device, &alloc, nullptr, &memory) == VK_SUCCESS);
    VkBindBufferMemoryInfo bind{};
    bind.sType = VK_STRUCTURE_TYPE_BIND_BUFFER_MEMORY_INFO;
    bind.buffer = buffer;
    bind.memory = memory;
    CHECK(reinterpret_cast<PFN_vkBindBufferMemory2KHR>(proc("vkBindBufferMemory2KHR"))(
            device, 1, &bind) == VK_SUCCESS);
    reinterpret_cast<PFN_vkDestroyBuffer>(proc("vkDestroyBuffer"))(device, buffer, nullptr);
    reinterpret_cast<PFN_vkFreeMemory>(proc("vkFreeMemory"))(device, memory, nullptr);
}

void check_device(VkPhysicalDevice gpu, uint32_t family) {
    auto available = vk::device_extensions(gpu);
    const char* dedicated[] = {VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME,
                               VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME};
    vk::Enabled enabled{VK_API_VERSION_1_0};
    CHECK(vk::enable_extensions(available, 1, dedicated, enabled) == VK_ERROR_EXTENSION_NOT_PRESENT);
    CHECK(!enabled.extensions && available.host_names.empty());
    CHECK(vk::enable_extensions(available, 2, dedicated, enabled) == VK_SUCCESS);
    CHECK(available.host_names.empty());
    if (available.available & vk::ImageFormatList) {
        const char* native[] = {VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME,
                                VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME};
        CHECK(vk::enable_extensions(available, 2, native, enabled) == VK_SUCCESS);
        CHECK(available.host_names.size() == 1 && !std::strcmp(available.host_names[0], native[0]));
    }
    for (auto& p : available.properties) {
        CHECK(std::strcmp(p.extensionName, "VK_KHR_external_memory_fd"));
        CHECK(std::strcmp(p.extensionName, "VK_EXT_metal_objects"));
        CHECK(std::strcmp(p.extensionName, "VK_ANDROID_external_memory_android_hardware_buffer"));
    }
    const float priority = 1.f;
    VkDeviceQueueCreateInfo queue{};
    queue.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queue.queueFamilyIndex = family;
    queue.queueCount = 1;
    queue.pQueuePriorities = &priority;
    VkPhysicalDeviceMultiviewFeatures mv{};
    mv.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES;
    VkPhysicalDeviceFeatures2 features{};
    features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    features.pNext = &mv;
    VkDeviceCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    info.pNext = &features;
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &queue;
    const char* ext = "VK_EXT_metal_objects";
    info.enabledExtensionCount = 1;
    info.ppEnabledExtensionNames = &ext;
    VkDevice device{};
    CHECK(vk::vkCreateDevice(gpu, &info, nullptr, &device) == VK_ERROR_EXTENSION_NOT_PRESENT);
    CHECK(!device);
    ext = VK_KHR_BIND_MEMORY_2_EXTENSION_NAME;
    CHECK(vk::vkCreateDevice(gpu, &info, nullptr, &device) == VK_SUCCESS);
    CHECK(features.pNext == &mv && info.pNext == &features);
    CHECK(vk::vkGetDeviceProcAddr(device, "vkBindBufferMemory2"));
    CHECK(!vk::vkGetDeviceProcAddr(device, "vkGetBufferMemoryRequirements2KHR"));
    CHECK(!vk::vkGetDeviceProcAddr(device, "vkAcquireNextImage2KHR"));
    CHECK(!vk::vkGetDeviceProcAddr(device, "vkGetPhysicalDeviceProperties2"));
    auto get = reinterpret_cast<PFN_vkGetDeviceQueue2>(vk::vkGetDeviceProcAddr(device, "vkGetDeviceQueue2"));
    CHECK(get);
    VkDeviceQueueInfo2 q{};
    q.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2;
    q.queueFamilyIndex = queue.queueFamilyIndex;
    VkQueue result{};
    get(device, &q, &result);
    CHECK(result);
    check_buffer(device, gpu);
    vk::vkDestroyDevice(device, nullptr);
}

void check_loader() {
    uint32_t version = 0;
    auto status = vk::vkEnumerateInstanceVersion(&version);
    if (status == VK_ERROR_INCOMPATIBLE_DRIVER || (status == VK_SUCCESS && version == VK_API_VERSION_1_0)) {
        std::puts("Vulkan 1.1 driver unavailable, ran policy checks only");
        return;
    }
    CHECK(status == VK_SUCCESS && version == VK_API_VERSION_1_1);
    CHECK(!vk::vkGetInstanceProcAddr(nullptr, "vkGetPhysicalDeviceFeatures2"));
    uint32_t count = 1;
    VkExtensionProperties first{};
    CHECK(vk::vkEnumerateInstanceExtensionProperties(nullptr, &count, &first) == VK_INCOMPLETE);
    CHECK(count == 1 && first.specVersion);
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_0;
    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &app;
    const char* name = VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME;
    ci.enabledExtensionCount = 1;
    ci.ppEnabledExtensionNames = &name;
    VkInstance old{}, instance{};
    CHECK(vk::vkCreateInstance(&ci, nullptr, &old) == VK_SUCCESS);
    app.apiVersion = VK_API_VERSION_1_1;
    ci.enabledExtensionCount = 0;
    CHECK(vk::vkCreateInstance(&ci, nullptr, &instance) == VK_SUCCESS);
    CHECK(!vk::vkGetInstanceProcAddr(old, "vkGetPhysicalDeviceProperties2"));
    auto props_khr = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2KHR>(
            vk::vkGetInstanceProcAddr(old, "vkGetPhysicalDeviceProperties2KHR"));
    CHECK(props_khr);
    uint32_t one = 1;
    VkPhysicalDevice gpu10{};
    auto enumerated = vk::vkEnumeratePhysicalDevices(old, &one, &gpu10);
    CHECK((enumerated == VK_SUCCESS || enumerated == VK_INCOMPLETE) && one == 1);
    VkPhysicalDeviceProperties2 props10{};
    props10.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    props_khr(gpu10, &props10);
    CHECK(props10.properties.apiVersion >= VK_API_VERSION_1_0 &&
          props10.properties.apiVersion <= version);
    CHECK(vk::vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties2"));
    CHECK(!vk::vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties2KHR"));
    CHECK(!vk::vkGetInstanceProcAddr(instance, "vkCreateAndroidSurfaceKHR"));
    vk::vkDestroyInstance(old, nullptr);

    CHECK(vk::vkEnumeratePhysicalDeviceGroups(instance, &count, nullptr) == VK_SUCCESS);
    std::vector<VkPhysicalDeviceGroupProperties> groups(count);
    for (auto& group : groups) group.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GROUP_PROPERTIES;
    CHECK(vk::vkEnumeratePhysicalDeviceGroups(instance, &count, groups.data()) == VK_SUCCESS);
    bool ran = false;
    for (const auto& group : groups) {
        CHECK(group.physicalDeviceCount == 1 && !group.subsetAllocation);
        auto gpu = group.physicalDevices[0];
        VkPhysicalDeviceProperties original{};
        vk::vkGetPhysicalDeviceProperties(gpu, &original);
        if (original.apiVersion < VK_API_VERSION_1_1) continue;
        VkPhysicalDeviceIDProperties id{};
        id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
        VkPhysicalDeviceProperties2 props{};
        props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        props.pNext = &id;
        vk::vkGetPhysicalDeviceProperties2(gpu, &props);
        CHECK(props.properties.apiVersion == version && props.pNext == &id);
        auto features2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
                vk::vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceFeatures2"));
        CHECK(features2);
        VkPhysicalDeviceMultiviewFeatures mv{};
        mv.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES;
        VkPhysicalDeviceVulkan12Features newer{};
        newer.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        newer.pNext = &mv;
        newer.timelineSemaphore = 42;
        mv.multiview = 42;
        VkPhysicalDeviceFeatures2 features{};
        features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        features.pNext = &newer;
        features2(gpu, &features);
        CHECK(features.pNext == &newer && newer.pNext == &mv);
        CHECK(newer.timelineSemaphore == 42 && mv.multiview <= VK_TRUE);
        uint32_t n = 0;
        auto families = vk::driver().vkGetPhysicalDeviceQueueFamilyProperties;
        families(gpu, &n, nullptr);
        std::vector<VkQueueFamilyProperties> queues(n);
        families(gpu, &n, queues.data());
        auto it = std::find_if(queues.begin(), queues.end(), [](const auto& q) {
                return q.queueCount && (q.queueFlags & VK_QUEUE_GRAPHICS_BIT);
            });
        if (it == queues.end()) continue;
        check_device(gpu, static_cast<uint32_t>(it - queues.begin()));
        ran = true;
        break;
    }
    CHECK(ran || artlet::gfx::vulkan_capabilities().api_version < VK_API_VERSION_1_1);
    vk::vkDestroyInstance(instance, nullptr);
}
}  // namespace

int main() {
    check_policy();
    check_loader();
}
