#pragma once

#include "graphics/gfx_export.hpp"

#include <string_view>

namespace artlet::gfx {

enum class BufferProducer { Vulkan, Gles };

struct GlesWorkarounds {
    bool filter_shadow_lod = false;
    bool readback_on_shadow = false;
    bool finish_offscreen_pass = false;
    bool emulate_external_texture = false;
};

struct ARTLET_GFX_API GraphicsPolicy {
    enum class Angle { Auto, Metal, Vulkan };
    Angle angle = Angle::Auto;
    bool vulkan_sharing = true;
    bool gles_sharing = true;
    bool force_gles_sharing = false;
    bool shadow_filter = true;
    bool dmabuf = true;
    bool egl_present = true;

    static const GraphicsPolicy& instance();
    bool use_angle_vulkan(int required_gles) const;
    GlesWorkarounds workarounds(std::string_view renderer, std::string_view version,
                                std::string_view extensions) const;
    // A null reason permits sharing. Surface-specific checks still apply.
    const char* layer_fallback(bool gpu, bool pack_support, BufferProducer producer) const;
};

}  // namespace artlet::gfx
