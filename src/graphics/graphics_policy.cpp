#include "graphics/graphics_policy.hpp"

#include <cstdlib>

namespace artlet::gfx {
namespace {

std::string_view option(const char* key) {
    const char* value = std::getenv(key);
    return value ? value : "";
}

}  // namespace

const GraphicsPolicy& GraphicsPolicy::instance() {
    static const auto policy = [] {
        GraphicsPolicy p;
        const auto angle = option("ARTLET_ANGLE_BACKEND");
        if (angle == "metal") p.angle = Angle::Metal;
        if (angle == "vulkan") p.angle = Angle::Vulkan;
        const auto gles = option("ARTLET_GLES_SHARING");
        p.gles_sharing = gles != "0";
        p.force_gles_sharing = gles == "1";
        p.vulkan_sharing = option("ARTLET_VULKAN_SHARING") != "0";
        p.shadow_filter = option("ARTLET_D3D12_SHADOW_FILTER") != "0";
        p.dmabuf = option("ARTLET_DISABLE_DMABUF") != "1";
        p.egl_present = option("ARTLET_EGL_PRESENT") != "0";
        return p;
    }();
    return policy;
}

bool GraphicsPolicy::use_angle_vulkan(int required_gles) const {
    return angle == Angle::Vulkan || (angle == Angle::Auto && required_gles >= 0x30001);
}

GlesWorkarounds GraphicsPolicy::workarounds(std::string_view renderer, std::string_view version,
                                            std::string_view extensions) const {
    GlesWorkarounds rules;
    if (renderer.starts_with("D3D12 (") && version.find("Mesa ") != version.npos) {
        // Mesa 23.2 may lose geometry in multi-pass shadow scenes with shared
        // presentation. Apply the readback only after a matching shader is seen.
        rules.filter_shadow_lod = shadow_filter;
        rules.readback_on_shadow = gles_sharing && !force_gles_sharing &&
                                   version.find("Mesa 23.2.") != version.npos;
    }
    if (renderer.starts_with("ANGLE")) {
        rules.finish_offscreen_pass = renderer.find("Metal") != renderer.npos &&
                                      renderer.find("Vulkan") == renderer.npos;
        constexpr std::string_view external = "GL_OES_EGL_image_external";
        if (!extensions.empty()) {
            rules.emulate_external_texture = true;
            while (!extensions.empty()) {
                const auto space = extensions.find(' ');
                if (extensions.substr(0, space) == external) {
                    rules.emulate_external_texture = false;
                    break;
                }
                if (space == extensions.npos) break;
                extensions.remove_prefix(space + 1);
            }
        }
    }
    return rules;
}

const char* GraphicsPolicy::layer_fallback(bool gpu, bool pack_support, BufferProducer producer) const {
    if (!gpu) return "cpu_renderer";
    if (!pack_support) return "pack_missing_buffer_draw";
    if (!(producer == BufferProducer::Gles ? gles_sharing : vulkan_sharing)) return "sharing_disabled";
    return nullptr;
}

}  // namespace artlet::gfx
