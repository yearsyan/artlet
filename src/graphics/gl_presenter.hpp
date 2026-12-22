#pragma once

#include <cstdint>
#include <memory>

#include "graphics/debug_overlay.hpp"
#include "graphics/shared_frame.hpp"

struct SDL_Renderer;
struct SDL_Window;

namespace artlet::gfx {

struct GlTransitionParams {
    bool show_new_frame = false;
    float blur_alpha = 0.0f;
    float sharp_alpha = 0.0f;
};

// Linux zero-copy GPU presenter mirroring macOS MetalPresenter:
// imports HWUI DMA-BUF frames via EGL_EXT_image_dma_buf_import + GL_OES_EGL_image
// directly into SDL3's EGL/GLES renderer with zero CPU readback, and runs GPU-native
// multi-pass separable Gaussian blur + frosted-glass transitions during Freeform resize.
class GlPresenter {
public:
    virtual ~GlPresenter() = default;
    static std::unique_ptr<GlPresenter> create(SDL_Window* window, SDL_Renderer* renderer);

    virtual bool present(const std::shared_ptr<const DmaBufFrame>& frame) = 0;

    virtual bool capture_resize_snapshot(const std::shared_ptr<const DmaBufFrame>& frame,
                                         uint32_t* out_src_w,
                                         uint32_t* out_src_h,
                                         uint32_t* out_blur_w,
                                         uint32_t* out_blur_h) = 0;
    virtual bool has_resize_snapshot() const = 0;
    virtual void clear_resize_snapshot() = 0;

    virtual bool present_transition(const std::shared_ptr<const DmaBufFrame>& live_frame,
                                    const GlTransitionParams& params) = 0;

    // Updates or clears the host-composited top-left debug HUD overlay texture.
    virtual void set_overlay(const DebugOverlayBitmap& overlay) = 0;
};

}  // namespace artlet::gfx
