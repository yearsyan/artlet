#pragma once

#include "graphics/gfx_export.hpp"

#include <cstdint>
#include <string>

namespace artlet::gfx {

// The best graphics-capable device for Android feature reporting. The guest
// remains free to select a different device when creating its swapchain.
struct VulkanCapabilities {
    uint32_t api_version = 0;
    int hardware_level = -1;
    std::string device;
    const char* type = "";
    const char* reason = "";
};

// Only a Vulkan query or an explicit diagnostic should initialize the driver.
ARTLET_GFX_API const VulkanCapabilities& vulkan_capabilities();
ARTLET_GFX_API const VulkanCapabilities* probed_vulkan_capabilities();

}  // namespace artlet::gfx
