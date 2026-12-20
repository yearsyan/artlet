#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace artlet::gfx {

enum class ResizeTransitionPhase {
    Idle,       // Normal crisp steady-state presentation (zero transition overhead)
    Blurring,   // User is dragging window or waiting for Android relayout at target size
    Revealing,  // Relayout frame arrived (or timeout elapsed); smoothly dissolving frost
};

struct ResizeTransitionConfig {
    bool enabled = true;
    int64_t blur_in_ms = 90;         // Ease-out ramp from crisp snapshot -> frosted glass
    int64_t reveal_ms = 160;         // Ease-out dissolve from frosted glass -> crisp new UI
    int64_t settle_timeout_ms = 900; // Fallback reveal if app ignores resize / takes too long
    uint32_t size_tolerance_px = 4;  // Match tolerance for even-rounded / clamped activity frames
};

struct FrostVeilColor {
    uint8_t r = 248;
    uint8_t g = 250;
    uint8_t b = 252;
    float max_alpha = 0.14f;  // Scaled by blur_alpha (0..1)
};

struct CoverRectF {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
};

struct CoverUvRect {
    float u0 = 0.0f;
    float v0 = 0.0f;
    float u1 = 1.0f;
    float v1 = 1.0f;
};

struct ResizeTransitionSample {
    ResizeTransitionPhase phase = ResizeTransitionPhase::Idle;
    bool active = false;
    bool show_new_frame = true;      // False during Blurring (keep frozen backdrop), true in Revealing/Idle
    bool needs_animation_tick = false;
    float blur_alpha = 0.0f;         // 0..1 frosted overlay opacity / intensity
    float sharp_snapshot_alpha = 0.0f; // 0..1 fading pre-resize crisp snapshot during Blurring ramp
    int64_t next_timeout_ms = 0;     // >0 while waiting on settle timeout in fully-blurred state
};

struct BlurredSnapshot {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t source_width = 0;
    uint32_t source_height = 0;
    float avg_luma = 0.5f;  // Perceived luminance 0.0 (dark) .. 1.0 (light)
    std::vector<uint8_t> rgba;  // Tightly packed width * height * 4 (RGBA8888, alpha=255)

    bool valid() const {
        return width > 0 && height > 0 &&
               rgba.size() == static_cast<std::size_t>(width) * height * 4u;
    }
};

// Computes an aspect-fill (cover) source rectangle inside [0, src_w] x [0, src_h]
// for displaying without letterboxing or stretching inside a dst_w x dst_h viewport.
// `zoom` >= 1.0 applies a subtle center crop (e.g. 1.04) so blur edge clamping stays offscreen.
CoverRectF compute_cover_src_rect(uint32_t src_w, uint32_t src_h,
                                  uint32_t dst_w, uint32_t dst_h,
                                  float zoom = 1.04f);

// Normalized UV equivalent of compute_cover_src_rect for GPU shader sampling.
CoverUvRect compute_cover_uv_rect(uint32_t src_w, uint32_t src_h,
                                  uint32_t dst_w, uint32_t dst_h,
                                  float zoom = 1.04f);

// Computes aspect-preserving centered letterbox destination rectangle inside dst_w x dst_h.
CoverRectF compute_fit_dst_rect(uint32_t src_w, uint32_t src_h,
                                uint32_t dst_w, uint32_t dst_h);

// Selects a tasteful light/dark frosted-glass tint adapted to page luminance (0=dark, 1=light).
FrostVeilColor compute_frost_veil(float avg_luma);

// Downsamples an RGBA8888 framebuffer (area-averaged box filter) to max_dim (default 192px)
// and applies a fast O(1)-per-pixel 3-pass separable box blur (equivalent to true Gaussian).
// Typical runtime: <0.2ms on a 720x1280 or 1080x1920 framebuffer.
bool generate_blurred_snapshot_rgba(const uint8_t* src_rgba,
                                    uint32_t src_w,
                                    uint32_t src_h,
                                    uint32_t src_stride_bytes,
                                    BlurredSnapshot* out,
                                    uint32_t max_dim = 192);

// Resolves whether interactive resize blur should be enabled given window mode & environment.
// Respects ARTLET_RESIZE_BLUR=0 / 1 override; disabled by default in fixed mode, dummy driver,
// or automated SDL test driver unless explicitly forced via ARTLET_RESIZE_BLUR=1.
bool resolve_resize_blur_enabled(bool freeform_mode, bool is_dummy_driver, bool is_test_driver);

// Deterministic state machine governing iOS/Android-style frosted-glass resize transitions.
class ResizeTransitionController {
public:
    explicit ResizeTransitionController(ResizeTransitionConfig cfg = {});

    void set_config(ResizeTransitionConfig cfg);
    const ResizeTransitionConfig& config() const { return cfg_; }

    ResizeTransitionPhase phase() const { return phase_; }
    bool is_active() const { return phase_ != ResizeTransitionPhase::Idle; }
    uint32_t target_width() const { return target_w_; }
    uint32_t target_height() const { return target_h_; }

    // Called on interactive window resize events. Returns true when the caller should capture
    // a fresh frozen snapshot of the currently presented frame before entering Blurring.
    bool on_window_resize(int64_t now_ns,
                          uint32_t target_w,
                          uint32_t target_h,
                          uint32_t current_fb_w,
                          uint32_t current_fb_h,
                          bool has_presented_frame);

    // Called when the debounced ResizeDisplay command is actually dispatched to Android.
    void on_resize_dispatched(int64_t now_ns, uint32_t target_w, uint32_t target_h);

    // Called whenever Android commits a new framebuffer. Transitions Blurring -> Revealing
    // once a frame matching the latest dispatched target size arrives with no newer pending drag.
    void on_frame_committed(int64_t now_ns,
                            uint32_t frame_w,
                            uint32_t frame_h,
                            bool has_pending_resize);

    // Immediately aborts any active transition (e.g. window minimized or programmatic ctl resize).
    void reset();

    // Advances timers/timeouts and returns current rendering parameters for `now_ns`.
    ResizeTransitionSample sample(int64_t now_ns, bool has_pending_resize);

private:
    static float ease_out_cubic(float t);
    float evaluate_current_blur_alpha(int64_t now_ns) const;
    void begin_reveal(int64_t now_ns);

    ResizeTransitionConfig cfg_{};
    ResizeTransitionPhase phase_ = ResizeTransitionPhase::Idle;
    uint32_t target_w_ = 0;
    uint32_t target_h_ = 0;
    int64_t phase_start_ns_ = 0;
    int64_t last_event_ns_ = 0;
    int64_t dispatch_ns_ = 0;
    float start_blur_ = 0.0f;
    float reveal_start_alpha_ = 1.0f;
};

}  // namespace artlet::gfx
