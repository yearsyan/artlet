#pragma once

#include <cstdint>
#include <memory>

#include "graphics/debug_overlay.hpp"
#include "graphics/shared_frame.hpp"

struct SDL_Renderer;
struct SDL_Surface;

namespace artlet::gfx {

struct MetalTransitionParams {
    bool show_new_frame = false;  // false during Blurring, true during Revealing
    float blur_alpha = 0.0f;      // 0..1 frosted overlay opacity / intensity
    float sharp_alpha = 0.0f;     // 0..1 pre-resize crisp snapshot fade during Blurring ramp
    float cover_u0 = 0.0f;
    float cover_v0 = 0.0f;
    float cover_u1 = 1.0f;
    float cover_v1 = 1.0f;
};

class MetalPresenter {
public:
    virtual ~MetalPresenter() = default;
    static std::unique_ptr<MetalPresenter> create(SDL_Renderer* renderer);
    virtual bool present(const std::shared_ptr<const MetalFrame>& frame, SDL_Surface** capture) = 0;

    // Captures `frame` directly on the GPU and precomputes a downsampled multi-pass
    // separable Gaussian blur texture with zero CPU readback.
    virtual bool capture_resize_snapshot(const std::shared_ptr<const MetalFrame>& frame,
                                         uint32_t* out_src_w,
                                         uint32_t* out_src_h,
                                         uint32_t* out_blur_w,
                                         uint32_t* out_blur_h) = 0;
    virtual bool has_resize_snapshot() const = 0;
    virtual void clear_resize_snapshot() = 0;

    // Presents the frosted-glass resize transition full-window on the Metal layer.
    virtual bool present_transition(const std::shared_ptr<const MetalFrame>& live_frame,
                                    const MetalTransitionParams& params,
                                    SDL_Surface** capture) = 0;

    // Updates or clears the host-composited top-left debug HUD overlay texture.
    virtual void set_overlay(const DebugOverlayBitmap& overlay) = 0;
};

// Replaces the macOS Dock / Cmd+Tab icon from straight-alpha RGBA pixels on the main thread.
void set_macos_app_icon(uint32_t width, uint32_t height, const uint8_t* rgba);

}  // namespace artlet::gfx
